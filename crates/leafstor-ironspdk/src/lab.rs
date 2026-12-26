// SPDX-License-Identifier: Apache-2.0
//! Opt-in acceptance/benchmark worker. Raw access is by an inherited descriptor;
//! the supervisor owns device selection, authorization and exclusive lifetime.
use leafstor::{
    block::{Backend, BlockError, Geometry, MEMBER_RESERVE_BYTES, Volume},
    file::{Error, Fixture, identity},
    format::crc32c,
    object::Store,
};
use leafstor_ironspdk::{IronSpdkBackend, RawClaim, RunResult};
use serde_json::{Value, json};
use std::{
    fs::{self, File, OpenOptions},
    io::{Read, Write},
    os::{
        fd::AsRawFd,
        unix::fs::{MetadataExt, OpenOptionsExt},
    },
    path::Path,
    time::{Instant, SystemTime, UNIX_EPOCH},
};

#[derive(Clone, Copy, Default)]
struct Counts {
    reads: u64,
    writes: u64,
    read_bytes: u64,
    write_bytes: u64,
    flushes: u64,
}
impl Counts {
    fn difference(self, old: Self) -> Value {
        json!({"reads":self.reads-old.reads,"writes":self.writes-old.writes,"read_bytes":self.read_bytes-old.read_bytes,"write_bytes":self.write_bytes-old.write_bytes,"flushes":self.flushes-old.flushes})
    }
}
struct Lab {
    inner: IronSpdkBackend,
    cut: String,
    counts: Counts,
}
impl Lab {
    fn checkpoint(&self, point: &str) {
        if self.cut == point {
            eprintln!("cut={point} flushes={}", self.counts.flushes);
            rustix::process::kill_process(rustix::process::getpid(), rustix::process::Signal::KILL)
                .unwrap();
            unreachable!();
        }
    }
}
impl Backend for Lab {
    fn geometry(&self) -> Geometry {
        self.inner.geometry()
    }
    fn is_healthy(&self) -> bool {
        self.inner.is_healthy()
    }
    async fn read(&mut self, off: u64, out: &mut [u8]) -> Result<usize, BlockError> {
        let n = self.inner.read(off, out).await?;
        self.counts.reads += 1;
        self.counts.read_bytes += n as u64;
        Ok(n)
    }
    async fn write(&mut self, off: u64, data: &[u8]) -> Result<usize, BlockError> {
        let n = self.inner.write(off, data).await?;
        self.counts.writes += 1;
        self.counts.write_bytes += n as u64;
        if n == data.len() {
            self.checkpoint(if off < MEMBER_RESERVE_BYTES + 8192 {
                "slot"
            } else {
                "private"
            });
        }
        Ok(n)
    }
    async fn flush(&mut self, off: u64, len: u64) -> Result<(), BlockError> {
        self.inner.flush(off, len).await?;
        self.counts.flushes += 1;
        match self.counts.flushes {
            2 => self.checkpoint("prepared"),
            3 => self.checkpoint("durable"),
            _ => {}
        }
        Ok(())
    }
    async fn drain(&mut self) -> Result<(), BlockError> {
        self.inner.drain().await
    }
}

fn cpu_ns() -> u64 {
    let t = rustix::time::clock_gettime(rustix::time::ClockId::ProcessCPUTime);
    (t.tv_sec as u64) * 1_000_000_000 + t.tv_nsec as u64
}
fn rss_kib() -> u64 {
    fs::read_to_string("/proc/self/status")
        .unwrap_or_default()
        .lines()
        .find_map(|s| {
            s.strip_prefix("VmHWM:")
                .and_then(|s| s.split_whitespace().next()?.parse().ok())
        })
        .unwrap_or(0)
}
fn payload(size: usize, seed: u64) -> Vec<u8> {
    // Deterministic synthetic bytes; not a cryptographic generator.
    let mut x = seed.wrapping_add(0x9e3779b97f4a7c15);
    let mut out = vec![0; size];
    for chunk in out.chunks_mut(8) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        chunk.copy_from_slice(&x.to_le_bytes()[..chunk.len()]);
    }
    out
}
fn key(i: usize) -> Vec<u8> {
    format!("objects/{i:08x}").into_bytes()
}
fn bodies(size: usize, n: usize, seed: u64) -> Vec<Vec<Vec<u8>>> {
    (0..3)
        .map(|v| {
            (0..n)
                .map(|i| payload(size, seed.wrapping_add((v * n + i) as u64)))
                .collect()
        })
        .collect()
}
fn settings(args: &[String]) -> Result<(usize, usize, u64), Error> {
    if args.len() != 3 {
        return Err("expected SIZE COUNT SEED".into());
    }
    let size = args[0].parse()?;
    let n = args[1].parse()?;
    let seed = args[2].parse()?;
    if ![0, 4096, 65536, 1048576].contains(&size)
        || !(1usize..=128).contains(&n)
        || !n.is_power_of_two()
    {
        return Err("invalid bounded workload".into());
    }
    Ok((size, n, seed))
}
fn phase(name: &str, size: usize, lat: Vec<u64>, cpu: u64, wall: u64, counts: Value) -> Value {
    let total: u64 = lat.iter().sum();
    json!({"phase":name,"object_bytes":size,"operations":lat.len(),"latency_ns":lat,
           "service_ns":total,"wall_ns":wall,"cpu_ns":cpu,"backend_io":counts})
}

async fn object_job(inner: IronSpdkBackend, uuid: [u8; 16], args: Vec<String>) -> RunResult {
    let op = args.first().ok_or("missing lab operation")?.as_str();
    let cut = if matches!(op, "first" | "replace") {
        args.get(1).map(String::as_str).unwrap_or("none")
    } else {
        "none"
    };
    if !["none", "private", "prepared", "slot", "durable", "ack"].contains(&cut) {
        return Err("invalid cut".into());
    }
    let expected = inner.geometry().identity;
    let mut store = Store::new(
        Volume::open(
            Lab {
                inner,
                cut: cut.into(),
                counts: Counts::default(),
            },
            expected,
        )?,
        uuid,
    )?;
    let result:RunResult=async {
        if op=="init" { store.initialize().await?; return Ok(Vec::new()); }
        if op=="bench" {
            let (size,n,seed)=settings(&args[1..])?;
            store.initialize().await?; store.create_bucket("lab").await?;
            let data=bodies(size,n,seed); let keys:Vec<_>=(0..n).map(key).collect(); let mut phases=Vec::new();
            for (name,versions) in [("create",0..1),("overwrite",1..3)] {
                let before=store.volume().backend().counts; let cpu=cpu_ns(); let start=Instant::now(); let mut lat=Vec::new();
                for v in versions { for i in 0..n {
                    let t=Instant::now(); store.put("lab",&keys[i],&data[v][i]).await?; lat.push(t.elapsed().as_nanos() as u64);
                }}
                phases.push(phase(name,size,lat,cpu_ns()-cpu,start.elapsed().as_nanos() as u64,store.volume().backend().counts.difference(before)));
            }
            let before=store.volume().backend().counts; let cpu=cpu_ns(); let start=Instant::now(); let mut lat=Vec::new();
            for j in 0..n*4 { let i=(j*73)%n; let t=Instant::now(); let got=store.get("lab",&keys[i]).await?;
                lat.push(t.elapsed().as_nanos() as u64); if got!=data[2][i] {return Err("benchmark GET mismatch".into());}
            }
            phases.push(phase("get-direct",size,lat,cpu_ns()-cpu,start.elapsed().as_nanos() as u64,store.volume().backend().counts.difference(before)));
            return Ok(serde_json::to_vec(&json!({"candidate":"leafstor-spdk-aio","size":size,"count":n,"seed":seed,"phases":phases,"peak_rss_kib":rss_kib()}))?);
        }
        let start=Instant::now(); store.open().await?; let reopen_ns=start.elapsed().as_nanos() as u64;
        if op=="bench-verify" {
            let (size,n,seed)=settings(&args[1..])?;
            for i in 0..n { if store.get("lab",&key(i)).await? != payload(size,seed.wrapping_add((2*n+i) as u64)) { return Err("fresh-process object mismatch".into()); } }
            return Ok(serde_json::to_vec(&json!({"verified":n,"reopen_ns":reopen_ns}))?);
        }
        let k=b"logs/2026/a.bin";
        match op {
            "create"=>store.create_bucket("lab").await?,
            "first"|"replace"=>{
                let body:Vec<_>=if op=="first" {(0..4097).map(|i|(i%251) as u8).collect()} else {(0..8193).map(|i|255-(i%251) as u8).collect()};
                store.put("lab",k,&body).await?; store.volume().backend().checkpoint("ack");
            }
            "empty"=>store.put("lab",b"empty",&[]).await?,
            "large"=>store.put("lab",b"large",&payload(1048576,99)).await?,
            "get"=>return Ok(store.get("lab",k).await?),
            "get-empty"=>return Ok(store.get("lab",b"empty").await?),
            "get-large"=>return Ok(store.get("lab",b"large").await?),
            "miss"=>return Ok(store.get("lab",b"absent").await?),
            _=>return Err("unknown lab operation".into()),
        }
        Ok(Vec::new())
    }.await;
    eprintln!(
        "generation={} flushes={} read_only={}",
        store.generation(),
        store.volume().backend().counts.flushes,
        store.read_only()
    );
    let closed = store.into_volume().close().await;
    let bytes = result?;
    closed?;
    Ok(bytes)
}

// Baseline: reversible hex keys, checksum/size/mtime/tag in a 64-byte header,
// stored at its actual length. PUT is atomic durable replacement.
fn filename(i: usize) -> String {
    key(i).iter().map(|b| format!("{b:02x}")).collect()
}
fn record(body: &[u8]) -> Result<Vec<u8>, Error> {
    let mut b = vec![0; 64 + body.len()];
    b[..8].copy_from_slice(b"LSBENCH1");
    b[8..16].copy_from_slice(&(body.len() as u64).to_le_bytes());
    let now = i64::try_from(SystemTime::now().duration_since(UNIX_EPOCH)?.as_nanos())?;
    b[16..24].copy_from_slice(&now.to_le_bytes());
    getrandom::fill(&mut b[24..40]).map_err(|e| format!("random tag: {e}"))?;
    b[40..44].copy_from_slice(&crc32c(body).to_le_bytes());
    b[64..64 + body.len()].copy_from_slice(body);
    Ok(b)
}
fn decode(b: &[u8]) -> Result<Vec<u8>, Error> {
    if b.len() < 64 || &b[..8] != b"LSBENCH1" {
        return Err("bad baseline header".into());
    }
    let n = usize::try_from(u64::from_le_bytes(b[8..16].try_into()?))?;
    if n > 1048576
        || 64 + n != b.len()
        || b[44..64].iter().any(|v| *v != 0)
        || crc32c(&b[64..64 + n]) != u32::from_le_bytes(b[40..44].try_into()?)
    {
        return Err("baseline integrity failure".into());
    }
    Ok(b[64..64 + n].to_vec())
}
fn fs_put(dir: &Path, df: &File, name: &str, body: &[u8]) -> Result<(), Error> {
    let temp = dir.join("pending");
    let dest = dir.join(name);
    let mut f = OpenOptions::new()
        .write(true)
        .create_new(true)
        .mode(0o600)
        .open(&temp)?;
    f.write_all(&record(body)?)?;
    f.sync_all()?;
    drop(f);
    fs::rename(temp, dest)?;
    df.sync_all()?;
    Ok(())
}
struct Aligned {
    ptr: std::ptr::NonNull<u8>,
    layout: std::alloc::Layout,
}
impl Aligned {
    fn new(n: usize) -> Result<Self, Error> {
        let layout = std::alloc::Layout::from_size_align(n, 4096)?;
        // Owned, zero-initialized DMA-independent O_DIRECT bounce buffer.
        let ptr = std::ptr::NonNull::new(unsafe { std::alloc::alloc_zeroed(layout) })
            .ok_or("aligned allocation failed")?;
        Ok(Self { ptr, layout })
    }
    fn bytes(&mut self) -> &mut [u8] {
        unsafe { std::slice::from_raw_parts_mut(self.ptr.as_ptr(), self.layout.size()) }
    }
}
impl Drop for Aligned {
    fn drop(&mut self) {
        unsafe { std::alloc::dealloc(self.ptr.as_ptr(), self.layout) }
    }
}
fn fs_get(dir: &Path, name: &str, direct: bool) -> Result<Vec<u8>, Error> {
    let path = dir.join(name);
    if !direct {
        return decode(&fs::read(path)?);
    }
    let mut f = OpenOptions::new()
        .read(true)
        .custom_flags(rustix::fs::OFlags::DIRECT.bits() as i32)
        .open(path)?;
    let len = usize::try_from(f.metadata()?.len())?;
    if !(64..=1048576 + 64).contains(&len) {
        return Err("invalid baseline file size".into());
    }
    let mut b = Aligned::new(len.div_ceil(4096) * 4096)?;
    let got = f.read(b.bytes())?;
    if got != len {
        return Err("short direct baseline read".into());
    }
    decode(&b.bytes()[..len])
}
fn baseline(dir: &Path, op: &str, args: &[String]) -> RunResult {
    let m = fs::symlink_metadata(dir)?;
    if !m.is_dir() || m.uid() != rustix::process::geteuid().as_raw() || m.mode() & 0o77 != 0 {
        return Err("baseline needs private owned directory".into());
    }
    let df = File::open(dir)?;
    df.try_lock()?;
    let (size, n, seed) = settings(args)?;
    let names: Vec<_> = (0..n).map(filename).collect();
    if op == "verify" {
        for (i, name) in names.iter().enumerate() {
            if fs_get(dir, name, true)? != payload(size, seed.wrapping_add((2 * n + i) as u64)) {
                return Err("fresh-process baseline mismatch".into());
            }
        }
        return Ok(serde_json::to_vec(&json!({"verified":n}))?);
    }
    if op != "bench" || fs::read_dir(dir)?.next().is_some() {
        return Err("baseline bench needs empty directory".into());
    }
    let data = bodies(size, n, seed);
    let mut phases = Vec::new();
    for (name, versions) in [("create", 0..1), ("overwrite", 1..3)] {
        let cpu = cpu_ns();
        let start = Instant::now();
        let mut lat = Vec::new();
        for v in versions {
            for (i, body) in data[v].iter().enumerate() {
                let t = Instant::now();
                fs_put(dir, &df, &names[i], body)?;
                lat.push(t.elapsed().as_nanos() as u64);
            }
        }
        phases.push(phase(
            name,
            size,
            lat,
            cpu_ns() - cpu,
            start.elapsed().as_nanos() as u64,
            Value::Null,
        ));
    }
    // Reads following durable writes are explicitly a warm page-cache case.
    for (name, direct) in [("get-warm", false), ("get-direct", true)] {
        let cpu = cpu_ns();
        let start = Instant::now();
        let mut lat = Vec::new();
        for j in 0..n * 4 {
            let i = (j * 73) % n;
            let t = Instant::now();
            let got = fs_get(dir, &names[i], direct)?;
            lat.push(t.elapsed().as_nanos() as u64);
            if got != data[2][i] {
                return Err("baseline benchmark GET mismatch".into());
            }
        }
        phases.push(phase(
            name,
            size,
            lat,
            cpu_ns() - cpu,
            start.elapsed().as_nanos() as u64,
            Value::Null,
        ));
    }
    Ok(serde_json::to_vec(
        &json!({"candidate":"filesystem-atomic-fsync","size":size,"count":n,"seed":seed,"phases":phases,"peak_rss_kib":rss_kib()}),
    )?)
}

fn run(args: Vec<String>) -> RunResult {
    match args.first().map(String::as_str) {
        Some("raw") if args.len()>=5=>{
            let claim=RawClaim::inherited(identity(&args[1])?,args[2].parse()?)?;
            let uuid=identity(&args[3])?;let job=args[4..].to_vec();
            leafstor_ironspdk::run_raw(claim,move |backend|object_job(backend,uuid,job))
        }
        Some("image") if args.len()>=6=>{
            let fixture=Fixture::bind(&args[1],&args[2],&args[3],Some(&args[4]))?;
            let uuid=identity(&args[4])?;let job=args[5..].to_vec();
            leafstor_ironspdk::run_image_job(fixture,move |backend|object_job(backend,uuid,job))
        }
        Some("fs") if args.len()>=4=>baseline(Path::new(&args[1]),&args[2],&args[3..]),
        _=>Err("use scripts/ssd-lab.py; raw MEMBER BYTES UUID OP or image IMAGE MANIFEST MEMBER UUID OP or fs DIRECTORY OP".into()),
    }
}
fn main() {
    // Isolate C framework diagnostics exactly as the existing image executable.
    let saved = rustix::io::dup(std::io::stdout()).expect("save stdout");
    unsafe extern "C" {
        fn dup2(old: i32, new: i32) -> i32;
    }
    if unsafe { dup2(std::io::stderr().as_raw_fd(), 1) } < 0 {
        std::process::exit(1);
    }
    match run(std::env::args().skip(1).collect()) {
        Ok(bytes) => {
            if let Err(e) = File::from(saved).write_all(&bytes) {
                eprintln!("{e}");
                std::process::exit(1);
            }
        }
        Err(e) => {
            eprintln!("{e}");
            std::process::exit(leafstor::image::exit_code(e.as_ref()));
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn baseline_record_detects_corruption_and_reserved_bytes() {
        for n in [0, 1, 4096, 65536, 1048576] {
            let body = payload(n, 1);
            let b = record(&body).unwrap();
            assert_eq!(decode(&b).unwrap(), body);
            let mut bad = b.clone();
            bad[40] ^= 1;
            assert!(decode(&bad).is_err());
            let mut bad = b;
            bad[44] = 1;
            assert!(decode(&bad).is_err());
        }
    }
    #[test]
    fn aligned_direct_buffers_and_names_are_bounded() {
        let mut b = Aligned::new(8192).unwrap();
        assert_eq!(b.bytes().as_ptr() as usize % 4096, 0);
        assert!(b.bytes().iter().all(|v| *v == 0));
        assert_ne!(filename(0), filename(1));
        assert!(settings(&["1048577".into(), "128".into(), "1".into()]).is_err());
    }
}
