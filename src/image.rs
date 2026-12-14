// SPDX-License-Identifier: Apache-2.0
//! Command handling shared by file and ironspdk disposable-image harnesses.
use crate::{
    ObjectError,
    block::{Backend, Volume},
    file::{Error, decode_hex, identity},
    format::{KEY_MAX, VALUE_MAX},
    object::Store,
};
use std::io::Read;

pub struct Command {
    operation: String,
    volume: Option<String>,
    bucket: String,
    key: Vec<u8>,
    body: Vec<u8>,
}
impl Command {
    pub fn parse(args: &[String]) -> Result<Self, Error> {
        let mut c = Self {
            operation: args.first().ok_or("missing operation")?.clone(),
            volume: None,
            bucket: String::new(),
            key: Vec::new(),
            body: Vec::new(),
        };
        if args.len() == 1 && matches!(c.operation.as_str(), "write" | "verify") {
            return Ok(c);
        }
        let expected = match c.operation.as_str() {
            "init" => 2,
            "create" => 3,
            "get" => 4,
            "put" => 5,
            _ => return Err("unknown operation".into()),
        };
        if args.len() != expected {
            return Err("invalid argument count".into());
        }
        identity(&args[1])?;
        c.volume = Some(args[1].clone());
        if args.len() > 2 {
            c.bucket = args[2].clone();
        }
        if args.len() > 3 {
            c.key = decode_hex(&args[3])?;
            if c.key.len() > KEY_MAX {
                return Err("key too long".into());
            }
        }
        if c.operation == "put" {
            if args[4].is_empty() || !args[4].bytes().all(|v| v.is_ascii_digit()) {
                return Err("invalid body size".into());
            }
            let length: usize = args[4].parse()?;
            if length > VALUE_MAX {
                return Err("value too large".into());
            }
            std::io::stdin()
                .lock()
                .take(length as u64 + 1)
                .read_to_end(&mut c.body)?;
            if c.body.len() != length {
                return Err("PUT input length mismatch".into());
            }
        }
        Ok(c)
    }
    pub fn volume_hex(&self) -> Option<&str> {
        self.volume.as_deref()
    }
}
pub fn exit_code(error: &(dyn std::error::Error + 'static)) -> i32 {
    match error.downcast_ref::<ObjectError>() {
        Some(ObjectError::NotFound) => 3,
        Some(ObjectError::Identity) => 4,
        Some(ObjectError::NotEmpty) => 5,
        Some(ObjectError::Corrupt) => 6,
        _ => 1,
    }
}
pub async fn run<B: Backend>(
    backend: B,
    member: [u8; 16],
    command: Command,
) -> Result<Vec<u8>, Error> {
    let mut volume = Volume::open(backend, member)?;
    if matches!(command.operation.as_str(), "write" | "verify") {
        let last = volume.capacity_blocks() - 1;
        for (lba, seed) in [(0, 17usize), (last, 93)] {
            let expected: Vec<_> = (0..4096).map(|i| ((i + seed) % 251) as u8).collect();
            if command.operation == "write" {
                volume.write(lba, 1, &expected).await?;
            } else {
                let mut buf = vec![0; 4096];
                volume.read(lba, 1, &mut buf).await?;
                if buf != expected {
                    return Err("block pattern mismatch".into());
                }
            }
        }
        if command.operation == "write" {
            volume.flush().await?;
        }
        let mut outside = vec![0; 4096];
        if volume.read(last + 1, 1, &mut outside).await.is_ok() {
            return Err("out-of-range read accepted".into());
        }
        volume.close().await?;
        return Ok(Vec::new());
    }
    let uuid = identity(command.volume.as_deref().ok_or("missing volume UUID")?)?;
    let mut store = Store::new(volume, uuid)?;
    let mut output = Vec::new();
    let mut bytes = 0;
    // Always close/drain the backend, including object errors.
    let result: Result<(), ObjectError> = async {
        if command.operation == "init" {
            store.initialize().await?;
        } else {
            store.open().await?;
            match command.operation.as_str() {
                "create" => store.create_bucket(&command.bucket).await?,
                "put" => {
                    store
                        .put(&command.bucket, &command.key, &command.body)
                        .await?;
                    bytes = command.body.len();
                }
                "get" => {
                    output = store.get(&command.bucket, &command.key).await?;
                    bytes = output.len();
                }
                _ => return Err(ObjectError::Invalid),
            }
        }
        Ok(())
    }
    .await;
    let generation = store.generation();
    let read_only = store.read_only();
    let close = store.into_volume().close().await;
    result?;
    close?;
    eprintln!(
        "LeafStor object generation={generation} bytes={bytes} read_only={}",
        u8::from(read_only)
    );
    Ok(output)
}
