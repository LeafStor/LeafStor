// SPDX-License-Identifier: Apache-2.0
use leafstor::{ObjectError as E, format::*};
const UUID: [u8; 16] = [5, 7, 11, 13, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0];
fn owner() -> Bucket {
    Bucket {
        id: 1,
        root: 100,
        name: "lab".into(),
    }
}
// Independent bit-at-a-time checksum, including structurally invalid records.
fn reference_crc(b: &[u8]) -> u32 {
    let mut crc = u32::MAX;
    for byte in b {
        crc ^= u32::from(*byte);
        for _ in 0..8 {
            crc = (crc >> 1) ^ if crc & 1 != 0 { 0x82f63b78 } else { 0 };
        }
    }
    !crc
}
fn seal(b: &mut [u8], off: usize) -> u32 {
    b[off..off + 4].fill(0);
    let crc = reference_crc(b);
    b[off..off + 4].copy_from_slice(&crc.to_le_bytes());
    crc
}
#[test]
fn crc_matches_reference_across_alignment_and_transfer_boundaries() {
    let data: Vec<u8> = (0..VALUE_MAX + 8).map(|i| (i % 251) as u8).collect();
    for start in 0..8 {
        for len in (0..=32).chain([
            255,
            256,
            257,
            767,
            768,
            769,
            4095,
            4096,
            4097,
            8193,
            PAGE_BYTES - 1,
            PAGE_BYTES,
            PAGE_BYTES + 1,
            24575,
            24576,
            24577,
            65536,
        ]) {
            let bytes = &data[start..start + len];
            assert_eq!(
                crc32c(bytes),
                reference_crc(bytes),
                "start={start} len={len}"
            );
        }
    }
    let max_body = &data[3..3 + VALUE_MAX];
    assert_eq!(crc32c(max_body), reference_crc(max_body));
}

#[test]
fn unaligned_metadata_matches_independently_sealed_v1_records() {
    let mut slot = Slot {
        generation: 2,
        catalog_lba: 4,
        catalog_crc: 0,
    };
    let catalog = Catalog {
        buckets: vec![owner()],
    };
    let mut page = catalog_encode(&UUID, &slot, &catalog).unwrap();
    let original = page.clone();
    slot.catalog_crc = seal(&mut page, 40);
    assert_eq!(page, original);
    let mut block = slot_encode(&UUID, 256, &slot).unwrap();
    let original = block.clone();
    seal(&mut block, 68);
    assert_eq!(block, original);
    for start in 0..8 {
        let mut image = vec![0xa5; start];
        image.extend_from_slice(&block);
        image.extend_from_slice(&page);
        let (stored_slot, stored_page) = image[start..].split_at(block.len());
        let recovered = slot_decode(stored_slot, &UUID, 256).unwrap();
        assert_eq!(recovered, slot);
        assert_eq!(
            catalog_decode(stored_page, &UUID, 256, &recovered).unwrap(),
            catalog
        );
    }
}

fn u16at(b: &[u8], n: usize) -> usize {
    u16::from_le_bytes(b[n..n + 2].try_into().unwrap()) as usize
}
#[test]
fn slots_match_independent_bytes_and_reject_invalid_fields() {
    assert_eq!(crc32c(&[]), 0);
    assert_eq!(crc32c(b"123456789"), 0xe3069283);
    let slot = Slot {
        generation: 0x123456789abcdef0,
        catalog_lba: 4,
        catalog_crc: 0x12345678,
    };
    let mut expected = vec![0; 4096];
    expected[..11].copy_from_slice(b"LEAFSTOR\x01\x00\x50");
    expected[16..32].copy_from_slice(&UUID);
    expected[33] = 1;
    expected[40..48].copy_from_slice(&[0xf0, 0xde, 0xbc, 0x9a, 0x78, 0x56, 0x34, 0x12]);
    expected[48] = 4;
    expected[56..60].copy_from_slice(&[0x78, 0x56, 0x34, 0x12]);
    expected[61] = 16;
    expected[65] = 64;
    seal(&mut expected, 68);
    assert_eq!(slot_encode(&UUID, 256, &slot).unwrap(), expected);
    assert_eq!(slot_decode(&expected, &UUID, 256), Ok(slot));
    for n in [0, 8, 10, 12, 48, 60, 64, 72, 4095] {
        let mut bad = expected.clone();
        bad[n] ^= 1;
        seal(&mut bad, 68);
        assert_eq!(slot_decode(&bad, &UUID, 256), Err(E::Unsupported), "{n}");
    }
    let mut bad = expected.clone();
    bad[16] ^= 1;
    assert_eq!(slot_decode(&bad, &UUID, 256), Err(E::Corrupt));
    seal(&mut bad, 68);
    assert_eq!(slot_decode(&bad, &UUID, 256), Err(E::Identity));
    for len in [0, 1, 67, 4095, 4097] {
        assert_eq!(slot_decode(&vec![0; len], &UUID, 256), Err(E::Corrupt));
    }
}
#[test]
fn catalog_limits_and_corruption() {
    for name in ["a", "7-a-b-3"] {
        assert!(bucket_valid(name));
    }
    for name in ["", "a.b", "A", "-a", "a-"] {
        assert!(!bucket_valid(name));
    }
    let mut c = Catalog {
        buckets: (0..128)
            .map(|i| Bucket {
                id: 128 - i,
                root: 8 + 4 * i,
                name: format!("bucket-{i:03}"),
            })
            .collect(),
    };
    let mut s = Slot {
        generation: 129,
        catalog_lba: 4,
        catalog_crc: 0,
    };
    let b = catalog_encode(&UUID, &s, &c).unwrap();
    s.catalog_crc = page_crc(&b);
    assert_eq!(catalog_decode(&b, &UUID, 520, &s), Ok(c.clone()));
    assert_eq!(catalog_decode(&b, &UUID, 516, &s), Err(E::Corrupt));
    assert_eq!(&b[145..155], b"bucket-000");
    for n in [32, 34, 36, 44, 48, 127, 128, 136, 144, 145, 155, 223, 16383] {
        let mut bad = b.clone();
        bad[n] ^= 0x80;
        s.catalog_crc = seal(&mut bad, 40);
        assert_eq!(catalog_decode(&bad, &UUID, 520, &s), Err(E::Corrupt), "{n}");
    }
    c.buckets[1].id = 128;
    assert_eq!(catalog_encode(&UUID, &s, &c), Err(E::Invalid));
    c.buckets.push(Bucket::default());
    assert_eq!(catalog_encode(&UUID, &s, &c), Err(E::Full));
}
#[test]
fn worked_leaf_offsets_prefix_and_signed_times() {
    let mut leaf = Leaf {
        entries: vec![
            Entry {
                key: b"photo/2026/a.jpg".to_vec(),
                size: 4096,
                lba: 8192,
                mtime_ns: i64::MIN,
                ..Default::default()
            },
            Entry {
                key: b"photo/2026/b.jpg".to_vec(),
                size: 4096,
                lba: 32768,
                mtime_ns: i64::MAX,
                crc: 0xdeadbeef,
                tag: [192; 16],
            },
        ],
    };
    let b = leaf_encode(&UUID, 3, &owner(), &leaf).unwrap();
    assert_eq!(
        (u16at(&b, 34), u16at(&b, 36), u16at(&b, 38)),
        (11, 147, 16246)
    );
    assert_eq!((u16at(&b, 139), u16at(&b, 143)), (16315, 16246));
    assert_eq!(&b[16310..16315], b"b.jpg");
    assert_eq!(&b[16379..], b"a.jpg");
    assert_eq!(leaf_decode(&b, &UUID, 65536, 4, &owner()), Ok(leaf.clone()));
    leaf.entries.insert(
        0,
        Entry {
            key: b"photo/2025/z.jpg".to_vec(),
            ..Default::default()
        },
    );
    let b = leaf_encode(&UUID, 4, &owner(), &leaf).unwrap();
    assert_eq!(u16at(&b, 34), 9);
    assert_eq!(leaf_decode(&b, &UUID, 65536, 4, &owner()), Ok(leaf.clone()));
    leaf.entries.remove(0);
    let b = leaf_encode(&UUID, 5, &owner(), &leaf).unwrap();
    assert_eq!(u16at(&b, 34), 11);
}
#[test]
fn leaf_rejects_corrupt_ranges_fields_and_modes() {
    let leaf = Leaf {
        entries: vec![
            Entry {
                key: b"a".to_vec(),
                ..Default::default()
            },
            Entry {
                key: b"ab".to_vec(),
                size: 4097,
                lba: 200,
                ..Default::default()
            },
        ],
    };
    let b = leaf_encode(&UUID, 3, &owner(), &leaf).unwrap();
    assert_eq!(leaf_decode(&b, &UUID, 204, 3, &owner()), Ok(leaf));
    for n in [
        8, 16, 24, 33, 34, 37, 38, 129, 130, 131, 136, 137, 16255, 16258, 16263, 16302, 16303,
        16311, 16360, 16372,
    ] {
        let mut bad = b.clone();
        bad[n] ^= 0x80;
        assert_eq!(leaf_decode(&bad, &UUID, 204, 3, &owner()), Err(E::Corrupt));
        seal(&mut bad, 40);
        assert_eq!(
            leaf_decode(&bad, &UUID, 204, 3, &owner()),
            Err(E::Corrupt),
            "{n}"
        );
    }
    for n in [4, 6, 7, 16257] {
        let mut bad = b.clone();
        bad[n] = 2;
        seal(&mut bad, 40);
        assert_eq!(
            leaf_decode(&bad, &UUID, 204, 3, &owner()),
            Err(E::Unsupported)
        );
    }
    let mut bad = b.clone();
    bad[133] += 1;
    seal(&mut bad, 40);
    assert_eq!(leaf_decode(&bad, &UUID, 204, 3, &owner()), Err(E::Corrupt));
    for len in [0, 40, 16383, 16385] {
        assert_eq!(
            leaf_decode(&vec![0; len], &UUID, 204, 3, &owner()),
            Err(E::Corrupt)
        );
    }
}
#[test]
fn exact_key_bytes_and_compression_capacity() {
    assert!(key_valid(&[0]));
    assert!(key_valid(&vec![0; 1024]));
    assert!(!key_valid(&[]));
    assert!(!key_valid(&vec![0; 1025]));
    for invalid in [
        &b"\xc0\x80"[..],
        &b"\xed\xa0\x80"[..],
        &b"\xf4\x90\x80\x80"[..],
        &b"\xe4\xb8"[..],
    ] {
        assert!(!key_valid(invalid));
    }
    let leaf = Leaf {
        entries: vec![Entry {
            key: vec![0; 1024],
            ..Default::default()
        }],
    };
    let b = leaf_encode(&UUID, 3, &owner(), &leaf).unwrap();
    assert_eq!(u16at(&b, 34), 1024);
    assert_eq!(leaf_decode(&b, &UUID, 204, 3, &owner()), Ok(leaf));
    let leaf = Leaf {
        entries: vec![
            Entry {
                key: "一".as_bytes().to_vec(),
                ..Default::default()
            },
            Entry {
                key: "丁".as_bytes().to_vec(),
                ..Default::default()
            },
        ],
    };
    let b = leaf_encode(&UUID, 3, &owner(), &leaf).unwrap();
    assert_eq!(u16at(&b, 34), 2);
    assert_eq!(leaf_decode(&b, &UUID, 204, 3, &owner()), Ok(leaf));
    let mut leaf = Leaf {
        entries: (0..20u8)
            .map(|i| {
                let mut key = vec![b'x'; 1024];
                key[1023] = i;
                Entry {
                    key,
                    ..Default::default()
                }
            })
            .collect(),
    };
    assert!(leaf_encode(&UUID, 3, &owner(), &leaf).is_ok());
    leaf.entries[0].key = b"a".to_vec();
    assert_eq!(leaf_encode(&UUID, 3, &owner(), &leaf), Err(E::Full));
}
