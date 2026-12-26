// SPDX-License-Identifier: Apache-2.0
//! Fail actual Store barriers on a disposable image. Reopen with the normal
//! image binary so the verifier cannot see the injector's cached state.
use super::{ID, TestImage, UUID};
use leafstor::{
    ObjectError,
    block::{
        BLOCK_BYTES, Backend, BlockError, Geometry, MEMBER_RESERVE_BYTES, Volume, VolumeState,
    },
    executor::block_on,
    file::FileBackend,
    object::Store,
};
use std::{fs, process::Command};

const KEY: &[u8] = b"logs/2026/a.bin";
const SLOT_B: u64 = MEMBER_RESERVE_BYTES + BLOCK_BYTES;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Failure {
    PrivateFlush,
    SlotFlush(usize),
}

struct Injector {
    file: FileBackend,
    failure: Failure,
    barriers: usize,
    slot: Option<Vec<u8>>,
}

impl Backend for Injector {
    fn geometry(&self) -> Geometry {
        self.file.geometry()
    }
    fn is_healthy(&self) -> bool {
        self.file.is_healthy()
    }
    async fn read(&mut self, offset: u64, dst: &mut [u8]) -> Result<usize, BlockError> {
        assert!(self.slot.is_none());
        self.file.read(offset, dst).await
    }
    async fn write(&mut self, offset: u64, src: &[u8]) -> Result<usize, BlockError> {
        if offset >= MEMBER_RESERVE_BYTES + 4 * BLOCK_BYTES {
            assert_eq!(self.barriers, 1, "missing reopen stabilization");
            return self.file.write(offset, src).await;
        }
        assert_eq!(self.barriers, 2);
        assert_eq!(offset, SLOT_B);
        assert_eq!(src.len(), BLOCK_BYTES as usize);
        assert!(self.slot.replace(src.to_vec()).is_none());
        Ok(src.len())
    }
    async fn flush(&mut self, offset: u64, length: u64) -> Result<(), BlockError> {
        self.barriers += 1;
        match (self.barriers, self.failure) {
            (1, _) | (2, Failure::SlotFlush(_)) => return self.file.flush(offset, length).await,
            (2, Failure::PrivateFlush) => assert!(self.slot.is_none()),
            (3, Failure::SlotFlush(prefix)) => {
                let slot = self.slot.take().unwrap();
                if prefix > 0 {
                    assert_eq!(self.file.write(SLOT_B, &slot[..prefix]).await?, prefix);
                }
            }
            _ => panic!("unexpected barrier"),
        }
        // Persist the selected outcome, then lose the completion. A real
        // fsync failure here would invalidate the fixture and fail the test.
        self.file.flush(offset, length).await.unwrap();
        Err(BlockError::Durability)
    }
}

#[test]
fn fresh_process_checks_both_failed_flushes_and_torn_publication() {
    use Failure::*;
    let old: Vec<_> = (0..4097).map(|i| (i % 251) as u8).collect();
    let new: Vec<_> = (0..8193).map(|i| 255 - (i % 251) as u8).collect();
    for (failure, generation, degraded) in [
        (PrivateFlush, 3, false),
        (SlotFlush(0), 3, false),
        (SlotFlush(48), 3, true),
        (SlotFlush(4096), 4, false),
    ] {
        let fixture = TestImage::object();
        let volume = Volume::open(fixture.object_backend(), [1; 16]).unwrap();
        let mut store = Store::new(volume, [2; 16]).unwrap();
        block_on(store.initialize()).unwrap();
        block_on(store.create_bucket("lab")).unwrap();
        block_on(store.put("lab", KEY, &old)).unwrap();
        block_on(store.into_volume().close()).unwrap();

        let injector = Injector {
            file: fixture.object_backend(),
            failure,
            barriers: 0,
            slot: None,
        };
        let volume = Volume::open(injector, [1; 16]).unwrap();
        let mut store = Store::new(volume, [2; 16]).unwrap();
        block_on(store.open()).unwrap();
        let (error, barriers) = match failure {
            PrivateFlush => (ObjectError::Io, 2),
            SlotFlush(_) => (ObjectError::Unknown, 3),
        };
        assert_eq!(block_on(store.put("lab", KEY, &new)), Err(error));
        assert_eq!(store.generation(), 3);
        assert_eq!(store.volume().state(), VolumeState::Fenced);
        assert_eq!(store.volume().backend().barriers, barriers);
        block_on(store.into_volume().close()).unwrap();

        let before = fs::read(&fixture.image).unwrap();
        let expected = if generation == 3 { &old } else { &new };
        let line = format!(
            "LeafStor object generation={generation} bytes={} read_only={}",
            expected.len(),
            u8::from(degraded)
        );
        for _ in 0..2 {
            let result = Command::new(env!("CARGO_BIN_EXE_leafstor-image"))
                .arg(&fixture.image)
                .arg(&fixture.manifest)
                .args([ID, "get", UUID, "lab", "6c6f67732f323032362f612e62696e"])
                .output()
                .unwrap();
            let err = String::from_utf8_lossy(&result.stderr);
            assert!(
                result.status.success() && err.lines().any(|l| l == line),
                "{failure:?}: {err}"
            );
            assert!(&result.stdout == expected, "value mismatch at {failure:?}");
            assert!(
                fs::read(&fixture.image).unwrap() == before,
                "GET changed image"
            );
        }
    }
}
