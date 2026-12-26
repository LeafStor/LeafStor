// SPDX-License-Identifier: Apache-2.0
#![cfg(unix)]
#[path = "file/recovery.rs"]
mod recovery;

use leafstor::{
    ObjectError,
    block::{Backend, BlockError, Volume, VolumeState},
    executor::block_on,
    file::{FileBackend, Fixture},
    object::Store,
};
use std::{
    fs::{File, OpenOptions},
    io::Write,
    os::unix::fs::{MetadataExt, OpenOptionsExt, PermissionsExt, symlink},
    path::PathBuf,
    rc::Rc,
};

struct TestImage {
    root: PathBuf,
    image: PathBuf,
    manifest: PathBuf,
}
const ID: &str = "01010101010101010101010101010101";
const UUID: &str = "02020202020202020202020202020202";
impl TestImage {
    fn new() -> Self {
        let mut salt = [0; 8];
        getrandom::fill(&mut salt).unwrap();
        let root = std::env::temp_dir().join(format!(
            "leafstor-binding-{}-{}",
            std::process::id(),
            u64::from_le_bytes(salt)
        ));
        std::fs::create_dir(&root).unwrap();
        let image = root.join("member.img");
        let manifest = root.join("fixture.manifest");
        let file = OpenOptions::new()
            .read(true)
            .write(true)
            .create_new(true)
            .mode(0o600)
            .open(&image)
            .unwrap();
        file.set_len(16 * 1024 * 1024).unwrap();
        let stat = file.metadata().unwrap();
        let mut mf = OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(0o600)
            .open(&manifest)
            .unwrap();
        writeln!(
            mf,
            "LEAFSTOR-IMAGE-1 {} {} {} {ID}",
            stat.dev(),
            stat.ino(),
            stat.len()
        )
        .unwrap();
        Self {
            root,
            image,
            manifest,
        }
    }
    fn bind(&self) -> Result<Fixture, Box<dyn std::error::Error>> {
        Fixture::bind(
            self.image.to_str().unwrap(),
            self.manifest.to_str().unwrap(),
            ID,
            None,
        )
    }
    fn object() -> Self {
        let fixture = Self::new();
        let stat = std::fs::metadata(&fixture.image).unwrap();
        std::fs::write(
            &fixture.manifest,
            format!(
                "LEAFSTOR-OBJECT-1 {} {} {} {ID} {UUID}\n",
                stat.dev(),
                stat.ino(),
                stat.len()
            ),
        )
        .unwrap();
        fixture
    }
    fn object_backend(&self) -> FileBackend {
        let file = Fixture::bind(
            self.image.to_str().unwrap(),
            self.manifest.to_str().unwrap(),
            ID,
            Some(UUID),
        )
        .unwrap();
        FileBackend::new(Rc::new(file))
    }
}
impl Drop for TestImage {
    fn drop(&mut self) {
        std::fs::remove_dir_all(&self.root).unwrap();
    }
}
#[test]
fn exclusive_lock_lasts_until_binding_drops() {
    let fixture = TestImage::new();
    let a = fixture.bind().unwrap();
    assert!(fixture.bind().is_err());
    drop(a);
    assert!(fixture.bind().is_ok());
}
#[test]
fn rejects_symlinks_permissions_wrong_identity_and_manifest_kind() {
    let fixture = TestImage::new();
    let alias = fixture.root.join("alias");
    symlink(&fixture.image, &alias).unwrap();
    assert!(
        Fixture::bind(
            alias.to_str().unwrap(),
            fixture.manifest.to_str().unwrap(),
            ID,
            None
        )
        .is_err()
    );
    assert!(
        Fixture::bind(
            fixture.image.to_str().unwrap(),
            fixture.manifest.to_str().unwrap(),
            "02020202020202020202020202020202",
            None
        )
        .is_err()
    );
    assert!(
        Fixture::bind(
            fixture.image.to_str().unwrap(),
            fixture.manifest.to_str().unwrap(),
            ID,
            Some(ID)
        )
        .is_err()
    );
    std::fs::set_permissions(&fixture.image, std::fs::Permissions::from_mode(0o644)).unwrap();
    assert!(fixture.bind().is_err());
}
#[test]
fn path_rebinding_fences_before_write() {
    let fixture = TestImage::new();
    let held = Rc::new(fixture.bind().unwrap());
    let mut backend = FileBackend::new(held.clone());
    std::fs::rename(&fixture.image, fixture.root.join("old")).unwrap();
    File::create(&fixture.image)
        .unwrap()
        .set_len(16 * 1024 * 1024)
        .unwrap();
    assert!(!held.is_current());
    assert_eq!(
        block_on(backend.write(4194304, &[0x5a; 4096])),
        Err(BlockError::Identity)
    );
    assert!(
        std::fs::read(fixture.root.join("old"))
            .unwrap()
            .iter()
            .all(|b| *b == 0)
    );
}

#[test]
fn restoring_the_image_path_does_not_reactivate_a_stale_store() {
    let fixture = TestImage::object();
    let bind = || {
        let volume = Volume::open(fixture.object_backend(), [1; 16]).unwrap();
        Store::new(volume, [2; 16]).unwrap()
    };
    let mut store = bind();
    block_on(store.initialize()).unwrap();
    block_on(store.create_bucket("lab")).unwrap();
    block_on(store.put("lab", b"k", b"original")).unwrap();

    let moved = fixture.root.join("moved");
    std::fs::rename(&fixture.image, &moved).unwrap();
    assert_eq!(block_on(store.get("lab", b"k")), Err(ObjectError::Closed));
    std::fs::rename(&moved, &fixture.image).unwrap();
    assert!(store.volume().backend().is_healthy());
    assert_eq!(store.volume().state(), VolumeState::Fenced);
    assert_eq!(
        block_on(store.put("lab", b"k", b"stale")),
        Err(ObjectError::Closed)
    );
    block_on(store.volume_mut().close()).unwrap();
    drop(store);

    let mut recovered = bind();
    block_on(recovered.open()).unwrap();
    assert_eq!(recovered.generation(), 3);
    assert_eq!(block_on(recovered.get("lab", b"k")).unwrap(), b"original");
}
