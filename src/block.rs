// SPDX-License-Identifier: Apache-2.0
//! Portable, single-owner volume mapping. Backend addresses are member bytes.

use std::{marker::PhantomData, rc::Rc};

pub const BLOCK_BYTES: u64 = 4096;
pub const MEMBER_RESERVE_BYTES: u64 = 4_194_304;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum BlockError {
    Argument,
    Range,
    Overflow,
    Unsupported,
    Identity,
    Busy,
    NoMemory,
    Io,
    Durability,
    Fenced,
    Closed,
}

impl std::fmt::Display for BlockError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "{self:?}")
    }
}
impl std::error::Error for BlockError {}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Geometry {
    pub member_bytes: u64,
    pub logical_sector_bytes: u32,
    pub physical_sector_bytes: u32,
    pub buffer_alignment: u32,
    pub max_transfer_bytes: u64,
    pub identity: [u8; 16],
    pub supports_flush: bool,
    pub exclusively_owned: bool,
}

impl Default for Geometry {
    fn default() -> Self {
        Self {
            member_bytes: 0,
            logical_sector_bytes: 512,
            physical_sector_bytes: 4096,
            buffer_alignment: 4096,
            max_transfer_bytes: 4096,
            identity: [0; 16],
            supports_flush: false,
            exclusively_owned: false,
        }
    }
}

/// I/O transport contract, independent of a particular library or executor.
///
/// The adapter validates its binding and owns any DMA-aligned copies. Ordinary
/// Rust slices need not be DMA aligned. A completed write is only a transfer;
/// successful flush covers earlier completed writes on this binding, including
/// visible cached writes from a previous process. Flush addresses a member-byte
/// range but may conservatively flush the entire member.
///
/// Once submitted, native I/O owns its buffers, channel and callback context
/// independently of this future. Dropping a caller must not free those resources
/// or cancel an accepted write implicitly. `drain` waits for accepted work to
/// finish. Busy/NoMemory are reserved for rejections that issued no I/O; all
/// uncertain or partially completed outcomes are Io/Durability/Fenced instead.
pub trait Backend {
    fn geometry(&self) -> Geometry;
    fn is_healthy(&self) -> bool {
        true
    }
    async fn read(&mut self, member_offset: u64, buf: &mut [u8]) -> Result<usize, BlockError>;
    async fn write(&mut self, member_offset: u64, buf: &[u8]) -> Result<usize, BlockError>;
    async fn flush(&mut self, member_offset: u64, length: u64) -> Result<(), BlockError>;
    async fn drain(&mut self) -> Result<(), BlockError> {
        Ok(())
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum VolumeState {
    Open,
    Fenced,
    Closed,
}

pub struct Volume<B: Backend> {
    backend: B,
    geometry: Geometry,
    capacity: u64,
    state: VolumeState,
    fence_reason: Option<BlockError>,
    // A backend's scheduling affinity cannot be erased by a generic volume.
    owner: PhantomData<Rc<()>>,
}

impl<B: Backend> Volume<B> {
    pub fn open(backend: B, expected_identity: [u8; 16]) -> Result<Self, BlockError> {
        let geometry = backend.geometry();
        if geometry.identity != expected_identity {
            return Err(BlockError::Identity);
        }
        if !geometry.exclusively_owned {
            return Err(BlockError::Busy);
        }
        if !backend.is_healthy() {
            return Err(BlockError::Fenced);
        }
        if !geometry.supports_flush
            || !geometry.logical_sector_bytes.is_power_of_two()
            || !geometry.physical_sector_bytes.is_power_of_two()
            || u64::from(geometry.logical_sector_bytes) > BLOCK_BYTES
            || u64::from(geometry.physical_sector_bytes) > BLOCK_BYTES
            || !geometry.buffer_alignment.is_power_of_two()
            || u64::from(geometry.buffer_alignment) > BLOCK_BYTES
            || geometry.max_transfer_bytes == 0
            || !geometry.max_transfer_bytes.is_multiple_of(BLOCK_BYTES)
            || usize::try_from(geometry.max_transfer_bytes).is_err()
        {
            return Err(BlockError::Unsupported);
        }
        let member_blocks = geometry.member_bytes / BLOCK_BYTES;
        let reserve_blocks = MEMBER_RESERVE_BYTES / BLOCK_BYTES;
        if member_blocks < reserve_blocks + 8 {
            return Err(BlockError::Range);
        }
        let capacity = (member_blocks - reserve_blocks) / 4 * 4;
        Ok(Self {
            backend,
            geometry,
            capacity,
            state: VolumeState::Open,
            fence_reason: None,
            owner: PhantomData,
        })
    }

    pub fn capacity_blocks(&self) -> u64 {
        self.capacity
    }
    pub fn geometry(&self) -> &Geometry {
        &self.geometry
    }
    pub fn state(&self) -> VolumeState {
        self.state
    }
    /// Point-in-time query. Operations must use admission to latch a lost binding.
    pub fn is_open(&self) -> bool {
        self.state == VolumeState::Open && self.binding_valid()
    }
    pub fn fence_reason(&self) -> Option<BlockError> {
        self.fence_reason
    }
    pub fn backend(&self) -> &B {
        &self.backend
    }
    pub fn backend_mut(&mut self) -> &mut B {
        &mut self.backend
    }
    /// Consuming a volume does not flush. The backend still owns pending I/O.
    /// Use `close().await` first to drain before releasing external resources.
    pub fn into_backend(self) -> B {
        self.backend
    }
    pub fn fence(&mut self, reason: BlockError) {
        if self.state != VolumeState::Closed {
            self.state = VolumeState::Fenced;
            self.fence_reason = Some(reason);
        }
    }

    fn binding_valid(&self) -> bool {
        self.backend.is_healthy() && self.backend.geometry() == self.geometry
    }

    /// Fence a stale handle even if the caller rejects the request before any I/O.
    pub(crate) fn admission(&mut self) -> Result<(), BlockError> {
        match self.state {
            VolumeState::Closed => return Err(BlockError::Closed),
            VolumeState::Fenced => return Err(BlockError::Fenced),
            VolumeState::Open => {}
        }
        if !self.binding_valid() {
            self.fence(BlockError::Identity);
            return Err(BlockError::Fenced);
        }
        Ok(())
    }

    fn checked_range(&mut self, lba: u64, count: u64, bytes: usize) -> Result<u64, BlockError> {
        self.admission()?;
        if count == 0 {
            return Err(BlockError::Argument);
        }
        if lba >= self.capacity || count > self.capacity - lba {
            return Err(BlockError::Range);
        }
        let length = count.checked_mul(BLOCK_BYTES).ok_or(BlockError::Overflow)?;
        let offset = lba
            .checked_mul(BLOCK_BYTES)
            .and_then(|v| v.checked_add(MEMBER_RESERVE_BYTES))
            .ok_or(BlockError::Overflow)?;
        if length > self.geometry.member_bytes - offset {
            return Err(BlockError::Range);
        }
        if usize::try_from(length).map_err(|_| BlockError::Overflow)? != bytes {
            return Err(BlockError::Argument);
        }
        Ok(offset)
    }

    fn ready(&mut self) {
        self.state = VolumeState::Open;
        self.fence_reason = None;
    }

    fn transfer_failure(&mut self, error: BlockError, completed: usize) -> BlockError {
        if completed == 0 && matches!(error, BlockError::Busy | BlockError::NoMemory) {
            // The Backend contract guarantees these are no-I/O rejections.
            self.ready();
            return error;
        }
        self.fence(BlockError::Io);
        BlockError::Io
    }

    pub async fn read(&mut self, lba: u64, count: u64, buf: &mut [u8]) -> Result<(), BlockError> {
        let offset = self.checked_range(lba, count, buf.len())?;
        let max =
            usize::try_from(self.geometry.max_transfer_bytes).map_err(|_| BlockError::Overflow)?;
        // If the future is dropped at an await, admission remains fenced.
        self.fence(BlockError::Fenced);
        let mut completed = 0;
        for chunk in buf.chunks_mut(max) {
            let result = self.backend.read(offset + completed as u64, chunk).await;
            if !self.binding_valid() {
                self.fence(BlockError::Identity);
                return Err(BlockError::Fenced);
            }
            match result {
                Ok(bytes) if bytes == chunk.len() => completed += bytes,
                Ok(_) => return Err(self.transfer_failure(BlockError::Io, completed)),
                Err(error) => return Err(self.transfer_failure(error, completed)),
            }
        }
        self.ready();
        Ok(())
    }

    pub async fn write(&mut self, lba: u64, count: u64, buf: &[u8]) -> Result<(), BlockError> {
        let offset = self.checked_range(lba, count, buf.len())?;
        let max =
            usize::try_from(self.geometry.max_transfer_bytes).map_err(|_| BlockError::Overflow)?;
        self.fence(BlockError::Fenced);
        let mut completed = 0;
        for chunk in buf.chunks(max) {
            let result = self.backend.write(offset + completed as u64, chunk).await;
            if !self.binding_valid() {
                self.fence(BlockError::Identity);
                return Err(BlockError::Fenced);
            }
            match result {
                Ok(bytes) if bytes == chunk.len() => completed += bytes,
                Ok(_) => return Err(self.transfer_failure(BlockError::Io, completed)),
                Err(error) => return Err(self.transfer_failure(error, completed)),
            }
        }
        self.ready();
        Ok(())
    }

    pub async fn flush(&mut self) -> Result<(), BlockError> {
        self.admission()?;
        self.fence(BlockError::Fenced);
        let result = self
            .backend
            .flush(MEMBER_RESERVE_BYTES, self.capacity * BLOCK_BYTES)
            .await;
        if !self.binding_valid() {
            self.fence(BlockError::Durability);
            return Err(BlockError::Durability);
        }
        match result {
            Ok(()) => {
                self.ready();
                Ok(())
            }
            Err(error @ (BlockError::Busy | BlockError::NoMemory)) => {
                self.ready();
                Err(error)
            }
            Err(_) => {
                self.fence(BlockError::Durability);
                Err(BlockError::Durability)
            }
        }
    }

    /// Stop admission, drain accepted work and close without an implicit flush.
    pub async fn close(&mut self) -> Result<(), BlockError> {
        if self.state == VolumeState::Closed {
            return Ok(());
        }
        self.fence(BlockError::Closed);
        self.backend.drain().await?;
        self.state = VolumeState::Closed;
        Ok(())
    }
}
