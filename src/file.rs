// SPDX-License-Identifier: Apache-2.0
//! Buffered disposable-image backend. The fixture's lock lives with the backend.
use crate::block::{Backend, BlockError as E, Geometry};
use rustix::fs::{Mode, OFlags, open};
use std::{
    fs::File,
    io::Read,
    os::{
        fd::AsRawFd,
        unix::fs::{FileExt, MetadataExt},
    },
    path::PathBuf,
    rc::Rc,
};
pub type Error = Box<dyn std::error::Error>;

pub fn decode_hex(text: &str) -> Result<Vec<u8>, Error> {
    if text.is_empty() || !text.len().is_multiple_of(2) {
        return Err("invalid hex length".into());
    }
    text.as_bytes()
        .as_chunks::<2>()
        .0
        .iter()
        .map(|pair| {
            let nibble = |c| match c {
                b'0'..=b'9' => Ok(c - b'0'),
                b'a'..=b'f' => Ok(c - b'a' + 10),
                _ => Err("hex must be lowercase ASCII"),
            };
            Ok((nibble(pair[0])? << 4) | nibble(pair[1])?)
        })
        .collect()
}
pub fn identity(text: &str) -> Result<[u8; 16], Error> {
    decode_hex(text)?
        .try_into()
        .map_err(|_| "identity must have 16 bytes".into())
}
fn checked_file(path: &str, writable: bool) -> Result<File, Error> {
    let flags = if writable {
        OFlags::RDWR
    } else {
        OFlags::RDONLY
    };
    let file = File::from(open(
        path,
        flags | OFlags::NOFOLLOW | OFlags::NONBLOCK | OFlags::CLOEXEC,
        Mode::empty(),
    )?);
    let m = file.metadata()?;
    if !m.is_file()
        || m.uid() != rustix::process::geteuid().as_raw()
        || m.nlink() != 1
        || m.mode() & 0o77 != 0
    {
        return Err("fixture must be a private, owned regular file with one link".into());
    }
    Ok(file)
}

pub struct Fixture {
    pub file: File,
    pub path: PathBuf,
    pub identity: [u8; 16],
    pub member_bytes: u64,
    device: u64,
    inode: u64,
}
impl Fixture {
    pub fn bind(
        image: &str,
        manifest: &str,
        expected: &str,
        volume: Option<&str>,
    ) -> Result<Self, Error> {
        let member_id = identity(expected)?;
        let mf = checked_file(manifest, false)?;
        if mf.metadata()?.len() > 256 {
            return Err("manifest too large".into());
        }
        let mut content = String::new();
        mf.take(257).read_to_string(&mut content)?;
        if content.len() > 256 {
            return Err("manifest changed".into());
        }
        let words: Vec<_> = content.split_whitespace().collect();
        let wanted = if volume.is_some() {
            "LEAFSTOR-OBJECT-1"
        } else {
            "LEAFSTOR-IMAGE-1"
        };
        if words.len() != if volume.is_some() { 6 } else { 5 }
            || words[0] != wanted
            || words[4] != expected
        {
            return Err("fixture manifest mismatch".into());
        }
        if let Some(v) = volume {
            identity(v)?;
            if words[5] != v {
                return Err("volume manifest mismatch".into());
            }
        }
        let decimal = |s: &str| -> Result<u64, Error> {
            if s.is_empty() || !s.bytes().all(|c| c.is_ascii_digit()) {
                return Err("invalid decimal".into());
            }
            Ok(s.parse()?)
        };
        let device = decimal(words[1])?;
        let inode = decimal(words[2])?;
        let member_bytes = decimal(words[3])?;
        if member_bytes != 16 * 1024 * 1024 {
            return Err("image harness requires a disposable 16 MiB member".into());
        }
        let file = checked_file(image, true)?;
        file.try_lock()?;
        let fixture = Self {
            file,
            path: PathBuf::from(image),
            identity: member_id,
            member_bytes,
            device,
            inode,
        };
        if !fixture.is_current() {
            return Err("fixture identity changed".into());
        }
        Ok(fixture)
    }
    pub fn is_current(&self) -> bool {
        let check = |m: std::fs::Metadata| {
            m.is_file()
                && m.dev() == self.device
                && m.ino() == self.inode
                && m.len() == self.member_bytes
                && m.nlink() == 1
                && m.uid() == rustix::process::geteuid().as_raw()
                && m.mode() & 0o77 == 0
        };
        self.file.metadata().is_ok_and(&check)
            && std::fs::symlink_metadata(&self.path).is_ok_and(check)
    }
    pub fn io_path(&self) -> String {
        format!("/proc/self/fd/{}", self.file.as_raw_fd())
    }
}

pub struct FileBackend {
    fixture: Rc<Fixture>,
}
impl FileBackend {
    pub fn new(fixture: Rc<Fixture>) -> Self {
        Self { fixture }
    }
}
impl Backend for FileBackend {
    fn geometry(&self) -> Geometry {
        Geometry {
            member_bytes: self.fixture.member_bytes,
            logical_sector_bytes: 512,
            physical_sector_bytes: 4096,
            buffer_alignment: 1,
            max_transfer_bytes: 1024 * 1024,
            identity: self.fixture.identity,
            supports_flush: true,
            exclusively_owned: self.fixture.is_current(),
        }
    }
    fn is_healthy(&self) -> bool {
        self.fixture.is_current()
    }
    async fn read(&mut self, offset: u64, buf: &mut [u8]) -> Result<usize, E> {
        if !self.is_healthy() {
            return Err(E::Identity);
        }
        self.fixture.file.read_at(buf, offset).map_err(|_| E::Io)
    }
    async fn write(&mut self, offset: u64, buf: &[u8]) -> Result<usize, E> {
        if !self.is_healthy() {
            return Err(E::Identity);
        }
        self.fixture.file.write_at(buf, offset).map_err(|_| E::Io)
    }
    async fn flush(&mut self, _offset: u64, _length: u64) -> Result<(), E> {
        if !self.is_healthy() {
            return Err(E::Identity);
        }
        self.fixture.file.sync_all().map_err(|_| E::Durability)
    }
}
