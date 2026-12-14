// SPDX-License-Identifier: Apache-2.0
#![cfg(unix)]
use leafstor::{
    block::{Backend, BlockError},
    executor::block_on,
    file::{FileBackend, Fixture},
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
