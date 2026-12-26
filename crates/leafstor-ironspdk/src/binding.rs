// SPDX-License-Identifier: Apache-2.0
//! An image fixture or a supervisor-owned Linux block descriptor. No discovery,
//! formatting, partitioning or writable path open belongs in this adapter.
use leafstor::file::{Error, Fixture};
use rustix::ioctl::{Getter, ioctl};
use std::{
    fs::File,
    io,
    os::{
        fd::AsRawFd,
        unix::fs::{FileTypeExt, MetadataExt},
    },
};

/// Descriptor inherited from the reviewed privileged acceptance supervisor.
/// The supervisor must retain its O_EXCL claim through all I/O and drain.
pub struct RawClaim {
    file: File,
    identity: [u8; 16],
    bytes: u64,
    sequence: u64,
    rdev: u64,
}

fn disk_sequence(file: &File) -> rustix::io::Result<u64> {
    // Linux BLKGETDISKSEQ writes one u64, as specified by linux/fs.h.
    unsafe { ioctl(file, Getter::<0x80081280, u64>::new()) }
}
fn disk_bytes(file: &File) -> rustix::io::Result<u64> {
    // Linux 64-bit BLKGETSIZE64 writes one u64, despite its size_t opcode.
    unsafe { ioctl(file, Getter::<0x80081272, u64>::new()) }
}

impl RawClaim {
    /// Validate the inherited descriptor without writing. This is a test-only
    /// binding contract, not a persistent member-discovery protocol.
    pub fn inherited(expected: [u8; 16], expected_bytes: u64) -> Result<Self, Error> {
        if std::mem::size_of::<usize>() != 8 {
            return Err("raw acceptance requires 64-bit Linux".into());
        }
        let file = File::from(rustix::io::dup(io::stdin())?);
        let m = file.metadata()?;
        if !m.file_type().is_block_device() {
            return Err("expected an inherited exclusive block descriptor".into());
        }
        let sequence = disk_sequence(&file)?;
        let bytes = disk_bytes(&file)?;
        let mut identity = [0; 16];
        identity[..4].copy_from_slice(&rustix::fs::major(m.rdev()).to_le_bytes());
        identity[4..8].copy_from_slice(&rustix::fs::minor(m.rdev()).to_le_bytes());
        identity[8..].copy_from_slice(&sequence.to_le_bytes());
        if identity != expected
            || sequence == 0
            || bytes != expected_bytes
            || !((16u64 << 20)..=(4u64 << 30)).contains(&bytes)
            || !bytes.is_multiple_of(4096)
        {
            return Err("raw descriptor identity/size mismatch".into());
        }
        let flags = rustix::fs::fcntl_getfl(&file)?;
        if flags & rustix::fs::OFlags::ACCMODE != rustix::fs::OFlags::RDWR {
            return Err("raw descriptor must be read/write".into());
        }
        file.try_lock()?;
        Ok(Self {
            file,
            identity,
            bytes,
            sequence,
            rdev: m.rdev(),
        })
    }
    fn is_current(&self) -> bool {
        self.file
            .metadata()
            .is_ok_and(|m| m.file_type().is_block_device() && m.rdev() == self.rdev)
            && disk_sequence(&self.file) == Ok(self.sequence)
            && disk_bytes(&self.file) == Ok(self.bytes)
    }
}

pub(crate) enum Binding {
    Image(Fixture),
    Raw(RawClaim),
}
impl From<Fixture> for Binding {
    fn from(f: Fixture) -> Self {
        Self::Image(f)
    }
}
impl From<RawClaim> for Binding {
    fn from(f: RawClaim) -> Self {
        Self::Raw(f)
    }
}
impl Binding {
    // The pinned AIO module can retry open without O_DIRECT. Hardware results
    // must never silently become a page-cache benchmark. At startup this
    // worker has only its inherited claim and the AIO module's device opens.
    pub fn ready(&self) -> bool {
        let Self::Raw(raw) = self else { return true };
        let Ok(entries) = std::fs::read_dir("/proc/self/fd") else {
            return false;
        };
        entries.flatten().any(|entry| {
            let same = std::fs::metadata(entry.path())
                .is_ok_and(|m| m.file_type().is_block_device() && m.rdev() == raw.rdev);
            same && std::fs::read_to_string(
                std::path::Path::new("/proc/self/fdinfo").join(entry.file_name()),
            )
            .is_ok_and(|text| {
                text.lines().any(|line| {
                    line.strip_prefix("flags:")
                        .and_then(|s| u32::from_str_radix(s.trim(), 8).ok())
                        .is_some_and(|flags| flags & rustix::fs::OFlags::DIRECT.bits() != 0)
                })
            })
        })
    }

    pub fn is_current(&self) -> bool {
        match self {
            Self::Image(f) => f.is_current(),
            Self::Raw(f) => f.is_current(),
        }
    }
    pub fn bytes(&self) -> u64 {
        match self {
            Self::Image(f) => f.member_bytes,
            Self::Raw(f) => f.bytes,
        }
    }
    pub fn identity(&self) -> [u8; 16] {
        match self {
            Self::Image(f) => f.identity,
            Self::Raw(f) => f.identity,
        }
    }
    pub fn fd(&self) -> i32 {
        match self {
            Self::Image(f) => f.file.as_raw_fd(),
            Self::Raw(f) => f.file.as_raw_fd(),
        }
    }
    // The image fault tests intentionally split at 4 KiB. Device experiments
    // permit 1 MiB transfers; Linux/SPDK may split them into device commands.
    pub fn max_transfer(&self) -> u64 {
        match self {
            Self::Image(_) => 4096,
            Self::Raw(_) => 1 << 20,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn block_ioctls_reject_regular_files() {
        let file = File::open("Cargo.toml").unwrap();
        assert!(disk_sequence(&file).is_err());
        assert!(disk_bytes(&file).is_err());
    }
}
