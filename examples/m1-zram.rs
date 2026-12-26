// SPDX-License-Identifier: Apache-2.0
//! Linux M1 acceptance worker. The supervisor passes one exclusively opened
//! zram block descriptor as stdin. There is no device path argument.
#[cfg(target_os = "linux")]
mod linux {
    use leafstor::{
        block::{BLOCK_BYTES, Backend, BlockError, Geometry, MEMBER_RESERVE_BYTES, Volume},
        executor::block_on,
        file::{Error, identity},
        object::Store,
    };
    use rustix::process::{Signal, getpid, kill_process};
    use std::{
        fs::{self, File},
        io::{self, Write},
        os::unix::fs::{FileExt, FileTypeExt, MetadataExt},
        path::{Path, PathBuf},
    };

    const SIZE: u64 = 16 << 20;
    const KEY: &[u8] = b"logs/2026/a.bin";

    struct Zram {
        file: File,
        sys: PathBuf,
        sequence: u64,
        geometry: Geometry,
        cut: String,
        flushes: usize,
    }

    impl Zram {
        fn bind(expected: [u8; 16], cut: String) -> Result<Self, Error> {
            let file = File::from(rustix::io::dup(io::stdin())?);
            let stat = file.metadata()?;
            if !stat.file_type().is_block_device() {
                return Err("expected an inherited zram block descriptor".into());
            }
            let major = rustix::fs::major(stat.rdev());
            let minor = rustix::fs::minor(stat.rdev());
            let sys = fs::canonicalize(format!("/sys/dev/block/{major}:{minor}"))?;
            if sys != Path::new(&format!("/sys/devices/virtual/block/zram{minor}")) {
                return Err("refusing non-zram member".into());
            }
            let number = |field: &str| -> Result<u64, Error> {
                Ok(fs::read_to_string(sys.join(field))?.trim().parse()?)
            };
            let sequence = number("diskseq")?;
            let mut member = [0; 16];
            member[..4].copy_from_slice(&major.to_le_bytes());
            member[4..8].copy_from_slice(&minor.to_le_bytes());
            member[8..].copy_from_slice(&sequence.to_le_bytes());
            if member != expected
                || sequence == 0
                || number("disksize")? != SIZE
                || number("ro")? != 0
                || fs::read_dir(sys.join("holders"))?.next().is_some()
            {
                return Err("unexpected zram binding".into());
            }
            let geometry = Geometry {
                member_bytes: SIZE,
                logical_sector_bytes: number("queue/logical_block_size")?.try_into()?,
                physical_sector_bytes: number("queue/physical_block_size")?.try_into()?,
                buffer_alignment: 1,
                max_transfer_bytes: BLOCK_BYTES,
                identity: member,
                supports_flush: true,
                exclusively_owned: true, // The supervisor holds O_EXCL through child exit.
            };
            file.try_lock()?;
            Ok(Self {
                file,
                sys,
                sequence,
                geometry,
                cut,
                flushes: 0,
            })
        }

        fn checkpoint(&self, point: &str) {
            if self.cut == point {
                eprintln!("cut={point} flushes={}", self.flushes);
                kill_process(getpid(), Signal::KILL).unwrap();
                unreachable!();
            }
        }
    }

    impl Backend for Zram {
        fn geometry(&self) -> Geometry {
            self.geometry
        }
        fn is_healthy(&self) -> bool {
            let matches = |field: &str, n: u64| {
                fs::read_to_string(self.sys.join(field))
                    .is_ok_and(|s| s.trim().parse::<u64>() == Ok(n))
            };
            matches("diskseq", self.sequence) && matches("disksize", SIZE)
        }
        async fn read(&mut self, offset: u64, buf: &mut [u8]) -> Result<usize, BlockError> {
            self.file.read_at(buf, offset).map_err(|_| BlockError::Io)
        }
        async fn write(&mut self, offset: u64, buf: &[u8]) -> Result<usize, BlockError> {
            let n = self
                .file
                .write_at(buf, offset)
                .map_err(|_| BlockError::Io)?;
            if n == buf.len() {
                if offset < MEMBER_RESERVE_BYTES + 2 * BLOCK_BYTES {
                    self.checkpoint("slot");
                } else {
                    self.checkpoint("private");
                }
            }
            Ok(n)
        }
        async fn flush(&mut self, _: u64, _: u64) -> Result<(), BlockError> {
            self.file.sync_all().map_err(|_| BlockError::Durability)?;
            self.flushes += 1;
            // Reopened PUTs stabilize cached roots before the two commit barriers.
            match self.flushes {
                2 => self.checkpoint("prepared"),
                3 => self.checkpoint("durable"),
                _ => {}
            }
            Ok(())
        }
    }

    pub fn run() -> Result<(), Error> {
        let args: Vec<String> = std::env::args().skip(1).collect();
        let [member, uuid, operation, cut] = args.as_slice() else {
            return Err("use scripts/m1-zram.py".into());
        };
        if cut != "none"
            && (!matches!(operation.as_str(), "first" | "replace")
                || !matches!(
                    cut.as_str(),
                    "private" | "prepared" | "slot" | "durable" | "ack"
                ))
        {
            return Err("invalid interruption".into());
        }
        let expected = identity(member)?;
        let backend = Zram::bind(expected, cut.clone())?;
        let volume = Volume::open(backend, expected)?;
        let mut store = Store::new(volume, identity(uuid)?)?;
        let result = block_on(async {
            if operation == "init" {
                store.initialize().await?;
            } else {
                store.open().await?;
                match operation.as_str() {
                    "create" => store.create_bucket("lab").await?,
                    "first" | "replace" => {
                        let body: Vec<u8> = if operation == "first" {
                            (0..4097).map(|i| (i % 251) as u8).collect()
                        } else {
                            (0..8193).map(|i| 255 - (i % 251) as u8).collect()
                        };
                        store.put("lab", KEY, &body).await?;
                        store.volume().backend().checkpoint("ack");
                    }
                    "empty" => store.put("lab", b"empty", &[]).await?,
                    "large" => {
                        let body: Vec<_> = (0..1_048_576).map(|i| i as u8).collect();
                        store.put("lab", b"large", &body).await?;
                    }
                    "get" => return store.get("lab", KEY).await,
                    "get-empty" => return store.get("lab", b"empty").await,
                    "get-large" => return store.get("lab", b"large").await,
                    "miss" => return store.get("lab", b"logs/2026/b.bin").await,
                    _ => return Err(leafstor::ObjectError::Invalid),
                }
            }
            Ok(Vec::new())
        });
        eprintln!(
            "generation={} flushes={} read_only={}",
            store.generation(),
            store.volume().backend().flushes,
            store.read_only()
        );
        block_on(store.into_volume().close())?;
        io::stdout().lock().write_all(&result?)?;
        Ok(())
    }
}

#[cfg(target_os = "linux")]
fn main() {
    if let Err(e) = linux::run() {
        eprintln!("{e}");
        std::process::exit(leafstor::image::exit_code(e.as_ref()));
    }
}

#[cfg(not(target_os = "linux"))]
fn main() {
    eprintln!("The zram acceptance worker requires Linux.");
    std::process::exit(2);
}
