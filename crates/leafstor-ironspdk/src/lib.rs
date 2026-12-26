// SPDX-License-Identifier: Apache-2.0
//! SPDK AIO backend. Library-specific handles never enter the block core.
mod binding;
use binding::Binding;
pub use binding::RawClaim;
use ironspdk::{DmaBuf, SpdkThread};
use leafstor::{
    block::{Backend, BlockError, Geometry},
    file::Fixture,
    image::Command,
};
use std::{
    cell::{Cell, RefCell},
    error::Error,
    ffi::c_void,
    future::poll_fn,
    ptr::NonNull,
    rc::Rc,
    sync::atomic::{AtomicBool, Ordering},
    task::{Poll, Waker},
};

#[repr(C)]
#[derive(Default)]
struct NativeGeometry {
    bytes: u64,
    logical: u32,
    physical: u32,
    alignment: u32,
    flush: u32,
}

unsafe extern "C" {
    fn leaf_app_run(start: extern "C" fn(*mut c_void), context: *mut c_void) -> i32;
    fn leaf_app_stop(status: i32);
    fn leaf_app_stopping() -> bool;
    fn leaf_aio_create(fd: i32, ready: extern "C" fn(*mut c_void), context: *mut c_void) -> i32;
    fn leaf_device_open(
        event: extern "C" fn(*mut c_void),
        context: *mut c_void,
        out: *mut *mut c_void,
        geometry: *mut NativeGeometry,
    ) -> i32;
    fn leaf_device_close(device: *mut c_void);
    fn leaf_submit(
        device: *mut c_void,
        operation: u32,
        offset: u64,
        length: u64,
        buffer: *mut c_void,
        callback: extern "C" fn(*mut c_void, bool, *mut c_void),
        context: *mut c_void,
    ) -> i32;
}

struct Device {
    raw: NonNull<c_void>,
    healthy: Rc<Cell<bool>>,
    fixture: Rc<Binding>,
    owner: SpdkThread,
    pending: Cell<usize>,
    drain_waker: RefCell<Option<Waker>>,
}

impl Drop for Device {
    fn drop(&mut self) {
        // Every accepted callback owns a strong Device reference. The final
        // reference can disappear only on its owner, after the last callback.
        debug_assert_eq!(self.pending.get(), 0);
        debug_assert!(self.owner.is_current());
        unsafe { leaf_device_close(self.raw.as_ptr()) };
    }
}

extern "C" fn removed(context: *mut c_void) {
    // Context is a stable Rc allocation retained until descriptor close.
    unsafe { &*(context.cast::<Cell<bool>>()) }.set(false);
}

/// One owner-thread descriptor/channel with private DMA and single-writer claim.
pub struct IronSpdkBackend {
    device: Rc<Device>,
    geometry: Geometry,
    dma_alignment: usize,
    #[cfg(test)]
    fail_flush_after: Cell<Option<usize>>,
}

impl IronSpdkBackend {
    fn open(fixture: Rc<Binding>) -> Result<Self, BlockError> {
        if unsafe { ironspdk_sys::ffi::spdk_get_thread() }.is_null() {
            return Err(BlockError::Closed);
        }
        if !fixture.is_current() {
            return Err(BlockError::Identity);
        }
        if !fixture.ready() {
            return Err(BlockError::Unsupported);
        }
        let healthy = Rc::new(Cell::new(true));
        let mut geometry = NativeGeometry::default();
        let mut raw = std::ptr::null_mut();
        let rc = unsafe {
            leaf_device_open(
                removed,
                Rc::as_ptr(&healthy).cast_mut().cast(),
                &mut raw,
                &mut geometry,
            )
        };
        if rc != 0 {
            return Err(if rc == -12 {
                BlockError::NoMemory
            } else {
                BlockError::Busy
            });
        }
        let device = Rc::new(Device {
            raw: NonNull::new(raw).ok_or(BlockError::Io)?,
            healthy,
            fixture,
            owner: SpdkThread::current(),
            pending: Cell::new(0),
            drain_waker: RefCell::new(None),
        });
        if geometry.bytes != device.fixture.bytes()
            || geometry.flush == 0
            || geometry.alignment == 0
            || !geometry.alignment.is_power_of_two()
        {
            return Err(BlockError::Unsupported);
        }
        let leaf_geometry = Geometry {
            member_bytes: geometry.bytes,
            logical_sector_bytes: geometry.logical,
            physical_sector_bytes: geometry.physical,
            buffer_alignment: 1,
            max_transfer_bytes: device.fixture.max_transfer(),
            identity: device.fixture.identity(),
            supports_flush: true,
            exclusively_owned: true,
        };
        Ok(Self {
            device,
            geometry: leaf_geometry,
            dma_alignment: geometry.alignment as usize,
            #[cfg(test)]
            fail_flush_after: Cell::new(None),
        })
    }

    fn submit(
        &mut self,
        operation: u32,
        offset: u64,
        length: u64,
        input: Option<&[u8]>,
    ) -> Result<Rc<Request>, BlockError> {
        if !self.is_healthy() {
            return Err(BlockError::Identity);
        }
        if !self.device.owner.is_current() {
            return Err(BlockError::Closed);
        }
        if self.device.pending.get() != 0 {
            return Err(BlockError::Busy);
        }
        if length == 0
            || !offset.is_multiple_of(4096)
            || !length.is_multiple_of(4096)
            || offset
                .checked_add(length)
                .filter(|end| *end <= self.geometry.member_bytes)
                .is_none()
            || (operation != 2 && length > self.geometry.max_transfer_bytes)
        {
            return Err(BlockError::Argument);
        }
        let mut dma = if operation == 2 {
            None
        } else {
            Some(
                DmaBuf::new_aligned_zeroed(
                    usize::try_from(length).map_err(|_| BlockError::Overflow)?,
                    self.dma_alignment,
                )
                .map_err(|_| BlockError::NoMemory)?,
            )
        };
        if let Some(input) = input {
            let target = dma.as_mut().ok_or(BlockError::Argument)?;
            if target.len() != input.len() {
                return Err(BlockError::Argument);
            }
            target.as_mut_slice().copy_from_slice(input);
        }
        let data = dma.as_mut().map_or(std::ptr::null_mut(), |buf| {
            buf.as_mut_slice().as_mut_ptr().cast()
        });
        let request = Rc::new(Request {
            device: self.device.clone(),
            dma: RefCell::new(dma),
            result: Cell::new(None),
            waker: RefCell::new(None),
            #[cfg(test)]
            fail_completion: if operation == 2 {
                match self.fail_flush_after.get() {
                    Some(1) => {
                        self.fail_flush_after.set(None);
                        true
                    }
                    Some(n) => {
                        self.fail_flush_after.set(Some(n - 1));
                        false
                    }
                    None => false,
                }
            } else {
                false
            },
        });
        // The raw strong reference is owned by SPDK until its one callback.
        // Caller cancellation drops only its own reference, never DMA/context.
        let context = Rc::into_raw(request.clone()).cast_mut().cast();
        self.device.pending.set(1);
        let rc = unsafe {
            leaf_submit(
                self.device.raw.as_ptr(),
                operation,
                offset,
                length,
                data,
                completed,
                context,
            )
        };
        if rc != 0 {
            // SPDK submission failure guarantees no callback and no I/O.
            unsafe { drop(Rc::from_raw(context.cast::<Request>())) };
            self.device.pending.set(0);
            return Err(if rc == -12 {
                BlockError::NoMemory
            } else if operation == 2 {
                BlockError::Durability
            } else {
                BlockError::Io
            });
        }
        Ok(request)
    }
}

struct Request {
    device: Rc<Device>,
    dma: RefCell<Option<DmaBuf>>,
    result: Cell<Option<bool>>,
    waker: RefCell<Option<Waker>>,
    #[cfg(test)]
    fail_completion: bool,
}

extern "C" fn completed(io: *mut c_void, success: bool, context: *mut c_void) {
    // Only this callback reconstructs the raw reference for an accepted I/O.
    // No borrowed caller memory is accessed and no user callback is invoked.
    let request = unsafe { Rc::from_raw(context.cast::<Request>()) };
    unsafe { ironspdk_sys::ffi::spdk_bdev_free_io(io.cast()) };
    #[cfg(test)]
    let success = success && !request.fail_completion;
    request.result.set(Some(success));
    request.device.pending.set(0);
    let waiter = request.waker.borrow_mut().take();
    let drain = request.device.drain_waker.borrow_mut().take();
    if let Some(waiter) = waiter {
        waiter.wake();
    }
    if let Some(waiter) = drain {
        waiter.wake();
    }
}

async fn wait(request: &Request) -> Result<(), BlockError> {
    poll_fn(|cx| match request.result.get() {
        Some(true) => Poll::Ready(Ok(())),
        Some(false) => Poll::Ready(Err(BlockError::Io)),
        None => {
            *request.waker.borrow_mut() = Some(cx.waker().clone());
            Poll::Pending
        }
    })
    .await
}

impl Backend for IronSpdkBackend {
    fn geometry(&self) -> Geometry {
        self.geometry
    }
    fn is_healthy(&self) -> bool {
        self.device.healthy.get()
            && self.device.fixture.is_current()
            && !unsafe { leaf_app_stopping() }
    }
    async fn read(&mut self, offset: u64, buf: &mut [u8]) -> Result<usize, BlockError> {
        let request = self.submit(0, offset, buf.len() as u64, None)?;
        wait(&request).await?;
        if !self.is_healthy() {
            return Err(BlockError::Identity);
        }
        let dma = request.dma.borrow();
        buf.copy_from_slice(dma.as_ref().ok_or(BlockError::Io)?.as_slice());
        Ok(buf.len())
    }
    async fn write(&mut self, offset: u64, buf: &[u8]) -> Result<usize, BlockError> {
        let request = self.submit(1, offset, buf.len() as u64, Some(buf))?;
        wait(&request).await?;
        if !self.is_healthy() {
            return Err(BlockError::Identity);
        }
        Ok(buf.len())
    }
    async fn flush(&mut self, offset: u64, length: u64) -> Result<(), BlockError> {
        let request = self.submit(2, offset, length, None)?;
        wait(&request).await.map_err(|_| BlockError::Durability)?;
        if !self.is_healthy() {
            return Err(BlockError::Durability);
        }
        Ok(())
    }
    async fn drain(&mut self) -> Result<(), BlockError> {
        poll_fn(|cx| {
            if self.device.pending.get() == 0 {
                Poll::Ready(())
            } else {
                *self.device.drain_waker.borrow_mut() = Some(cx.waker().clone());
                Poll::Pending
            }
        })
        .await;
        Ok(())
    }
}

pub type RunResult = Result<Vec<u8>, Box<dyn Error>>;
static APPLICATION_STARTED: AtomicBool = AtomicBool::new(false);
type JobFuture = std::pin::Pin<Box<dyn std::future::Future<Output = RunResult>>>;
type Job = Box<dyn FnOnce(IronSpdkBackend) -> JobFuture>;
struct Startup {
    fixture: Rc<Binding>,
    job: Job,
    result: Rc<RefCell<Option<RunResult>>>,
    started: Rc<Cell<bool>>,
}

extern "C" fn start(context: *mut c_void) {
    let startup = unsafe { &*(context.cast::<Startup>()) };
    startup.started.set(true);
    let rc = unsafe { leaf_aio_create(startup.fixture.fd(), ready, context) };
    if rc != 0 {
        let startup = unsafe { Box::from_raw(context.cast::<Startup>()) };
        *startup.result.borrow_mut() = Some(Err(format!("AIO create/examine failed: {rc}").into()));
        unsafe { leaf_app_stop(1) };
    }
}

extern "C" fn ready(context: *mut c_void) {
    let startup = unsafe { Box::from_raw(context.cast::<Startup>()) };
    SpdkThread::spawn_local(async move {
        let result = match IronSpdkBackend::open(startup.fixture.clone()) {
            Ok(backend) => (startup.job)(backend).await,
            Err(error) => Err(Box::new(error) as Box<dyn Error>),
        };
        // image::run returns only after its volume has drained. All adapter
        // handles and DMA have been released before stopping the event loop.
        let status = if result.is_ok() { 0 } else { 1 };
        *startup.result.borrow_mut() = Some(result);
        unsafe { leaf_app_stop(status) };
    });
}

/// Run one synthetic image command on ironspdk's owner-thread executor.
/// The application has no PCI enumeration, hugepages or RPC listener.
/// Only one invocation is permitted per process; concurrent or repeated
/// invocations return an error before touching SPDK's global state.
pub fn run(fixture: Fixture, command: Command) -> RunResult {
    let identity = fixture.identity;
    run_job(
        fixture,
        Box::new(move |backend| Box::pin(leafstor::image::run(backend, identity, command))),
    )
}

/// Run a lab job on an inherited block claim. Jobs must drain before returning.
pub fn run_raw<F, Fut>(claim: RawClaim, job: F) -> RunResult
where
    F: FnOnce(IronSpdkBackend) -> Fut + 'static,
    Fut: std::future::Future<Output = RunResult> + 'static,
{
    run_job(claim, Box::new(move |backend| Box::pin(job(backend))))
}

/// Exercise the identical lab job with an existing guarded disposable image.
pub fn run_image_job<F, Fut>(fixture: Fixture, job: F) -> RunResult
where
    F: FnOnce(IronSpdkBackend) -> Fut + 'static,
    Fut: std::future::Future<Output = RunResult> + 'static,
{
    run_job(fixture, Box::new(move |backend| Box::pin(job(backend))))
}

fn run_job(fixture: impl Into<Binding>, job: Job) -> RunResult {
    // SPDK application state and ironspdk's registry are process-global.
    // Reinitialization is intentionally unsupported, including after failure.
    if APPLICATION_STARTED
        .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
        .is_err()
    {
        return Err("only one SPDK application run is allowed per process".into());
    }
    let result = Rc::new(RefCell::new(None));
    let started = Rc::new(Cell::new(false));
    let context = Box::into_raw(Box::new(Startup {
        fixture: Rc::new(fixture.into()),
        job,
        result: result.clone(),
        started: started.clone(),
    }));
    let rc = unsafe { leaf_app_run(start, context.cast()) };
    if !started.get() {
        unsafe { drop(Box::from_raw(context)) };
    }
    let outcome = result.borrow_mut().take();
    outcome
        .unwrap_or_else(|| Err(format!("SPDK application failed before completion: {rc}").into()))
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::{
        fs::{self, OpenOptions},
        future::Future,
        io::{Seek, SeekFrom, Write},
        os::unix::fs::{MetadataExt, OpenOptionsExt, PermissionsExt},
        time::{SystemTime, UNIX_EPOCH},
    };

    #[test]
    #[ignore = "requires the pinned Linux SPDK build; uses a disposable regular file"]
    fn aio_claim_flush_cancel_and_drain() -> Result<(), Box<dyn Error>> {
        let directory = std::env::temp_dir().join(format!(
            "leafstor-ironspdk-contract-{}-{}",
            std::process::id(),
            SystemTime::now().duration_since(UNIX_EPOCH)?.as_nanos()
        ));
        fs::create_dir(&directory)?;
        fs::set_permissions(&directory, fs::Permissions::from_mode(0o700))?;
        let image = directory.join("member.img");
        let manifest = directory.join("fixture.manifest");
        let mut file = OpenOptions::new()
            .read(true)
            .write(true)
            .create_new(true)
            .mode(0o600)
            .open(&image)?;
        file.set_len(16 * 1024 * 1024)?;
        file.seek(SeekFrom::Start(0))?;
        file.write_all(&vec![0xa5; 4 * 1024 * 1024])?;
        file.sync_all()?;
        let meta = file.metadata()?;
        let member = "0123456789abcdef0123456789abcdef";
        let mut mf = OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(0o600)
            .open(&manifest)?;
        writeln!(
            mf,
            "LEAFSTOR-IMAGE-1 {} {} {} {member}",
            meta.dev(),
            meta.ino(),
            meta.len()
        )?;
        mf.sync_all()?;
        drop(mf);
        drop(file);
        let fixture = Fixture::bind(
            image.to_str().ok_or("image path")?,
            manifest.to_str().ok_or("manifest path")?,
            member,
            None,
        )?;
        let result = run_job(
            fixture,
            Box::new(|mut backend| {
                Box::pin(async move {
                    if IronSpdkBackend::open(backend.device.fixture.clone()).is_ok() {
                        return Err("second writer claim was accepted".into());
                    }
                    let pattern = vec![0x3c; 4096];
                    // Poll exactly once, discard the caller future with native I/O
                    // outstanding, and prove that explicit drain preserves its DMA.
                    let mut future = Box::pin(backend.write(4_194_304, &pattern));
                    let pending = poll_fn(|cx| {
                        Poll::Ready(matches!(future.as_mut().poll(cx), Poll::Pending))
                    })
                    .await;
                    drop(future);
                    if !pending {
                        return Err(
                            "AIO operation did not remain pending for cancellation test".into()
                        );
                    }
                    backend.drain().await?;
                    backend.flush(4_194_304, 12 * 1024 * 1024).await?;
                    let mut read = vec![0; 4096];
                    backend.read(4_194_304, &mut read).await?;
                    if read != pattern {
                        return Err("canceled waiter lost completed write".into());
                    }
                    backend.write(4_198_400, &vec![0x7d; 4096]).await?;
                    backend.read(4_198_400, &mut read).await?;
                    if read != vec![0x7d; 4096] {
                        return Err("consecutive requests returned stale completion".into());
                    }
                    backend.flush(4_194_304, 12 * 1024 * 1024).await?;
                    // Clear only the two synthetic blocks we wrote, then test
                    // the actual object engine through injected adapter flush
                    // completion failures. Native flush still runs; this is
                    // an uncertainty injection, not a physical-power-loss test.
                    backend.write(4_194_304, &vec![0; 4096]).await?;
                    backend.write(4_198_400, &vec![0; 4096]).await?;
                    backend.flush(4_194_304, 12 * 1024 * 1024).await?;
                    let identity = backend.geometry.identity;
                    let uuid = [0x51; 16];
                    let volume = leafstor::block::Volume::open(backend, identity)?;
                    let mut store = leafstor::object::Store::new(volume, uuid)?;
                    store.initialize().await?;
                    store.create_bucket("lab").await?;
                    store.put("lab", b"fault", b"old").await?;
                    store.volume().backend().fail_flush_after.set(Some(1));
                    if store.put("lab", b"fault", b"first-flush").await
                        != Err(leafstor::ObjectError::Io)
                    {
                        return Err("first flush failure was not reported as I/O failure".into());
                    }
                    let mut volume = store.into_volume();
                    volume.close().await?;
                    let mut store = leafstor::object::Store::new(
                        leafstor::block::Volume::open(volume.into_backend(), identity)?,
                        uuid,
                    )?;
                    store.open().await?;
                    if store.get("lab", b"fault").await? != b"old" {
                        return Err("failed first flush published a replacement".into());
                    }
                    // OPEN's stabilization flush precedes the two commit
                    // flushes, so the third flush is the final commit barrier.
                    store.volume().backend().fail_flush_after.set(Some(3));
                    if store.put("lab", b"fault", b"final-flush").await
                        != Err(leafstor::ObjectError::Unknown)
                    {
                        return Err("final flush failure did not report unknown outcome".into());
                    }
                    let mut volume = store.into_volume();
                    volume.close().await?;
                    let mut store = leafstor::object::Store::new(
                        leafstor::block::Volume::open(volume.into_backend(), identity)?,
                        uuid,
                    )?;
                    store.open().await?;
                    if store.get("lab", b"fault").await? != b"final-flush" {
                        return Err(
                            "uncertain completed flush did not recover its complete value".into(),
                        );
                    }
                    let mut volume = store.into_volume();
                    volume.close().await?;
                    let mut backend = volume.into_backend();
                    let weak = Rc::downgrade(&backend.device);
                    let request = backend.submit(0, 4_194_304, 4096, None)?;
                    drop(request);
                    drop(backend);
                    // Only the native callback now owns the descriptor, channel and
                    // DMA. Observe its drain without extending Device's lifetime.
                    poll_fn(|cx| match weak.upgrade() {
                        None => Poll::Ready(()),
                        Some(device) => {
                            *device.drain_waker.borrow_mut() = Some(cx.waker().clone());
                            Poll::Pending
                        }
                    })
                    .await;
                    Ok(Vec::new())
                })
            }),
        );
        result?;
        let bytes = fs::read(&image)?;
        assert!(bytes[..4 * 1024 * 1024].iter().all(|byte| *byte == 0xa5));
        fs::remove_file(&image)?;
        fs::remove_file(&manifest)?;
        fs::remove_dir(&directory)?;
        Ok(())
    }
}
