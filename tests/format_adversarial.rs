// SPDX-License-Identifier: Apache-2.0
use leafstor::{ObjectError, format::*};

const UUID: [u8; 16] = [0x29; 16];
const CAPACITY: u64 = 2048;

fn fixture() -> (Slot, Bucket, Vec<u8>, Vec<u8>, Vec<u8>) {
    let bucket = Bucket {
        id: 1,
        root: 100,
        name: "lab".into(),
    };
    let leaf = Leaf {
        entries: vec![
            Entry {
                key: b"photo/2026/a.jpg".to_vec(),
                size: 4097,
                lba: 104,
                mtime_ns: i64::MIN,
                tag: [3; 16],
                crc: 123,
            },
            Entry {
                key: b"photo/2026/b.jpg".to_vec(),
                size: 17,
                lba: 108,
                mtime_ns: i64::MAX,
                tag: [4; 16],
                crc: 456,
            },
        ],
    };
    let mut slot = Slot {
        generation: 3,
        catalog_lba: 96,
        catalog_crc: 0,
    };
    let catalog = catalog_encode(
        &UUID,
        &slot,
        &Catalog {
            buckets: vec![bucket.clone()],
        },
    )
    .unwrap();
    slot.catalog_crc = page_crc(&catalog);
    let anchor = slot_encode(&UUID, CAPACITY, &slot).unwrap();
    (
        slot,
        bucket.clone(),
        anchor,
        catalog,
        leaf_encode(&UUID, 3, &bucket, &leaf).unwrap(),
    )
}
fn reseal(bytes: &mut [u8], checksum: usize) {
    bytes[checksum..checksum + 4].fill(0);
    let crc = crc32c(bytes);
    bytes[checksum..checksum + 4].copy_from_slice(&crc.to_le_bytes());
}
fn put16(bytes: &mut [u8], offset: usize, value: u16) {
    bytes[offset..offset + 2].copy_from_slice(&value.to_le_bytes());
}

#[test]
fn every_truncated_record_length_is_rejected_without_panicking() {
    let (slot, bucket, anchor, catalog, leaf) = fixture();
    for length in 0..anchor.len() {
        assert_eq!(
            slot_decode(&anchor[..length], &UUID, CAPACITY),
            Err(ObjectError::Corrupt)
        );
    }
    for length in 0..PAGE_BYTES {
        assert_eq!(
            catalog_decode(&catalog[..length], &UUID, CAPACITY, &slot),
            Err(ObjectError::Corrupt)
        );
        assert_eq!(
            leaf_decode(&leaf[..length], &UUID, CAPACITY, 3, &bucket),
            Err(ObjectError::Corrupt)
        );
    }
    let mut oversized = anchor.clone();
    oversized.push(0);
    assert_eq!(
        slot_decode(&oversized, &UUID, CAPACITY),
        Err(ObjectError::Corrupt)
    );
    let mut oversized = leaf.clone();
    oversized.push(0);
    assert_eq!(
        leaf_decode(&oversized, &UUID, CAPACITY, 3, &bucket),
        Err(ObjectError::Corrupt)
    );
}

#[test]
fn checksummed_adversarial_counts_offsets_and_lengths_are_bounded() {
    let (slot, bucket, _, catalog, leaf) = fixture();
    // CRC-valid malicious headers must reach structural validation safely.
    for (offset, values) in [
        (32, &[129, 255, 16384, u16::MAX][..]),
        (34, &[1, 1024, u16::MAX][..]),
        (36, &[0, 127, 16384, u16::MAX][..]),
        (38, &[0, 127, 16383, u16::MAX][..]),
    ] {
        for value in values {
            let mut bytes = catalog.clone();
            put16(&mut bytes, offset, *value);
            reseal(&mut bytes, 40);
            let mut matching_slot = slot.clone();
            matching_slot.catalog_crc = page_crc(&bytes);
            assert!(catalog_decode(&bytes, &UUID, CAPACITY, &matching_slot).is_err());
        }
    }
    for (offset, values) in [
        (32, &[240, 16384, u16::MAX][..]),
        (34, &[1025, 16384, u16::MAX][..]),
        (36, &[0, 127, 16384, u16::MAX][..]),
        (38, &[0, 127, 16384, u16::MAX][..]),
    ] {
        for value in values {
            let mut bytes = leaf.clone();
            put16(&mut bytes, offset, *value);
            reseal(&mut bytes, 40);
            assert!(leaf_decode(&bytes, &UUID, CAPACITY, 3, &bucket).is_err());
        }
    }
    let prefix = u16::from_le_bytes(leaf[34..36].try_into().unwrap()) as usize;
    let directory = 128 + prefix;
    for (offset, value) in [
        (directory, 0),
        (directory, 16384),
        (directory, u16::MAX),
        (directory + 2, 0),
        (directory + 2, 63),
        (directory + 2, u16::MAX),
    ] {
        let mut bytes = leaf.clone();
        put16(&mut bytes, offset, value);
        reseal(&mut bytes, 40);
        assert!(leaf_decode(&bytes, &UUID, CAPACITY, 3, &bucket).is_err());
    }
    // Equal offsets with valid checksums must not permit two keys to own one cell.
    let mut overlap = leaf.clone();
    let first_offset = overlap[directory..directory + 2].to_vec();
    overlap[directory + 4..directory + 6].copy_from_slice(&first_offset);
    reseal(&mut overlap, 40);
    assert_eq!(
        leaf_decode(&overlap, &UUID, CAPACITY, 3, &bucket),
        Err(ObjectError::Corrupt)
    );
}

#[test]
fn deterministic_corruption_sweep_never_panics_or_accepts_changed_crc() {
    let (slot, bucket, anchor, catalog, leaf) = fixture();
    for bytes in [&anchor, &catalog, &leaf] {
        // One-bit errors across all header fields and a broad sample of stored cells.
        for offset in (0..bytes.len()).step_by(97).chain(0..128.min(bytes.len())) {
            let mut damaged = bytes.clone();
            damaged[offset] ^= 0x80;
            if damaged.len() == 4096 {
                assert!(slot_decode(&damaged, &UUID, CAPACITY).is_err());
            } else if damaged[6] == 1 {
                assert!(catalog_decode(&damaged, &UUID, CAPACITY, &slot).is_err());
            } else {
                assert!(leaf_decode(&damaged, &UUID, CAPACITY, 3, &bucket).is_err());
            }
        }
    }
    // Mutate complete fields and recompute CRC to exercise checks beyond integrity.
    for offset in (0..128).chain((128..PAGE_BYTES).step_by(127)) {
        let mut bytes = leaf.clone();
        bytes[offset] = 0xff;
        reseal(&mut bytes, 40);
        let result = std::panic::catch_unwind(|| leaf_decode(&bytes, &UUID, CAPACITY, 3, &bucket));
        assert!(result.is_ok(), "decoder panicked at field byte {offset}");
    }
    let decoded = leaf_decode(&leaf, &UUID, CAPACITY, 3, &bucket).unwrap();
    assert_eq!(decoded.entries[0].mtime_ns, i64::MIN);
    assert_eq!(decoded.entries[1].mtime_ns, i64::MAX);
}
