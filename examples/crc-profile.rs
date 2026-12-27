// SPDX-License-Identifier: Apache-2.0
//! Release-mode CPU diagnostics. All data and device state stay in memory.
use leafstor::{
    block::Volume,
    executor::block_on,
    format::{Bucket, Entry, Leaf, PAGE_BYTES, VALUE_MAX, crc32c, leaf_decode, leaf_encode},
    object::Store,
    sim::SimBackend,
};
use std::{hint::black_box, time::Instant};

const UUID: [u8; 16] = [7; 16];
const KEYS: usize = 128;

// Batch short calls so checking the clock does not dominate a fast checksum.
fn measure<T>(operation: &str, bytes: usize, batch: u64, mut run: impl FnMut() -> T) {
    black_box(run());
    let start = Instant::now();
    let mut calls = 0;
    loop {
        for _ in 0..batch {
            black_box(run());
        }
        calls += batch;
        let elapsed = start.elapsed();
        if elapsed.as_millis() >= 100 {
            println!("{operation},{bytes},{calls},{}", elapsed.as_nanos());
            return;
        }
    }
}

fn key(i: usize) -> Vec<u8> {
    format!("objects/{i:08x}").into_bytes()
}

fn codecs(data: &[u8]) {
    for size in [4096, PAGE_BYTES, 65536, VALUE_MAX] {
        let bytes = &data[..size];
        measure("crc32c", size, 1048576 / size as u64, || {
            crc32c(black_box(bytes))
        });
    }
    let bucket = Bucket {
        id: 1,
        root: 8,
        name: "lab".into(),
    };
    let leaf = Leaf {
        entries: (0..KEYS)
            .map(|i| Entry {
                key: key(i),
                ..Entry::default()
            })
            .collect(),
    };
    let page = leaf_encode(&UUID, 1, &bucket, &leaf).unwrap();
    assert_eq!(leaf_decode(&page, &UUID, 256, 1, &bucket).unwrap(), leaf);
    measure("leaf_encode", PAGE_BYTES, 16, || {
        leaf_encode(&UUID, 1, &bucket, black_box(&leaf)).unwrap()
    });
    measure("leaf_decode", PAGE_BYTES, 16, || {
        leaf_decode(black_box(&page), &UUID, 256, 1, &bucket).unwrap()
    });
}

fn reads(data: &[u8], profile: Option<usize>) {
    let backend = SimBackend::new(16 << 20);
    let device = backend.device.clone();
    device.borrow_mut().geometry.max_transfer_bytes = VALUE_MAX as u64;
    let mut store = Store::new(Volume::open(backend, [1; 16]).unwrap(), UUID).unwrap();
    block_on(store.initialize()).unwrap();
    block_on(store.create_bucket("lab")).unwrap();
    for i in 0..KEYS {
        let size = match i {
            0 => 4096,
            1 => VALUE_MAX,
            _ => 0,
        };
        block_on(store.put_with_metadata("lab", &key(i), &data[..size], 1, [1; 16])).unwrap();
    }
    for (i, size) in [4096, VALUE_MAX].into_iter().enumerate() {
        if profile.is_some_and(|wanted| wanted != size) {
            continue;
        }
        let k = key(i);
        device.borrow_mut().reset_trace();
        assert_eq!(block_on(store.get("lab", &k)).unwrap(), data[..size]);
        assert_eq!(device.borrow().trace.len(), 2);
        // Longer runs let a sampling profiler isolate Store::get from setup.
        for _ in 0..if profile.is_some() { 20 } else { 1 } {
            device.borrow_mut().reset_trace();
            measure("sim_get", size, 4, || {
                block_on(store.get("lab", &k)).unwrap()
            });
        }
    }
}

fn main() {
    let profile = match std::env::args().nth(1).as_deref() {
        None => None,
        Some("get-4k") => Some(4096),
        Some("get-1m") => Some(VALUE_MAX),
        _ => panic!("usage: crc-profile [get-4k|get-1m]"),
    };
    let data: Vec<_> = (0..VALUE_MAX).map(|i| (i % 251) as u8).collect();
    println!("operation,bytes,calls,elapsed_ns");
    if profile.is_none() {
        codecs(&data);
    }
    reads(&data, profile);
}
