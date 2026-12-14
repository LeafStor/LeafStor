// SPDX-License-Identifier: Apache-2.0
//! Explicit little-endian codecs for LeafStor volume format version 1.
use crate::ObjectError as E;

pub const PAGE_BYTES: usize = 16384;
pub const BUCKETS_MAX: usize = 128;
pub const ENTRIES_MAX: usize = 239;
pub const KEY_MAX: usize = 1024;
pub const VALUE_MAX: usize = 1048576;
pub const BUCKET_MAX: usize = 63;
const BLOCK: usize = 4096;
const HEADER: usize = 128;

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Slot {
    pub generation: u64,
    pub catalog_lba: u64,
    pub catalog_crc: u32,
}
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Bucket {
    pub id: u64,
    pub root: u64,
    pub name: String,
}
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Catalog {
    pub buckets: Vec<Bucket>,
}
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Entry {
    pub key: Vec<u8>,
    pub size: u64,
    pub lba: u64,
    pub mtime_ns: i64,
    pub tag: [u8; 16],
    pub crc: u32,
}
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Leaf {
    pub entries: Vec<Entry>,
}

fn u16_at(b: &[u8], n: usize) -> usize {
    u16::from_le_bytes(b[n..n + 2].try_into().unwrap()) as usize
}
fn u32_at(b: &[u8], n: usize) -> u32 {
    u32::from_le_bytes(b[n..n + 4].try_into().unwrap())
}
fn u64_at(b: &[u8], n: usize) -> u64 {
    u64::from_le_bytes(b[n..n + 8].try_into().unwrap())
}
fn put16(b: &mut [u8], n: usize, x: usize) {
    b[n..n + 2].copy_from_slice(&(x as u16).to_le_bytes());
}
fn put32(b: &mut [u8], n: usize, x: u32) {
    b[n..n + 4].copy_from_slice(&x.to_le_bytes());
}
fn put64(b: &mut [u8], n: usize, x: u64) {
    b[n..n + 8].copy_from_slice(&x.to_le_bytes());
}
fn zero(b: &[u8]) -> bool {
    b.iter().all(|v| *v == 0)
}
fn update(mut crc: u32, bytes: &[u8]) -> u32 {
    const TABLE: [u32; 16] = [
        0, 0x105ec76f, 0x20bd8ede, 0x30e349b1, 0x417b1dbc, 0x5125dad3, 0x61c69362, 0x7198540d,
        0x82f63b78, 0x92a8fc17, 0xa24bb5a6, 0xb21572c9, 0xc38d26c4, 0xd3d3e1ab, 0xe330a81a,
        0xf36e6f75,
    ];
    for byte in bytes {
        crc ^= u32::from(*byte);
        crc = (crc >> 4) ^ TABLE[(crc & 15) as usize];
        crc = (crc >> 4) ^ TABLE[(crc & 15) as usize];
    }
    crc
}
pub fn crc32c(bytes: &[u8]) -> u32 {
    !update(u32::MAX, bytes)
}
fn record_crc(bytes: &[u8], offset: usize) -> u32 {
    !update(
        update(update(u32::MAX, &bytes[..offset]), &[0; 4]),
        &bytes[offset + 4..],
    )
}
pub fn page_crc(bytes: &[u8]) -> u32 {
    u32_at(bytes, 40)
}
pub fn payload_blocks(size: u64) -> u64 {
    size / 4096 + u64::from(!size.is_multiple_of(4096))
}
pub fn key_valid(key: &[u8]) -> bool {
    !key.is_empty() && key.len() <= KEY_MAX && std::str::from_utf8(key).is_ok()
}
pub fn bucket_valid(name: &str) -> bool {
    !name.is_empty()
        && name.len() <= BUCKET_MAX
        && !name.starts_with('-')
        && !name.ends_with('-')
        && name
            .bytes()
            .all(|c| c.is_ascii_lowercase() || c.is_ascii_digit() || c == b'-')
}
pub fn page_fits(lba: u64, capacity: u64) -> bool {
    lba >= 4 && lba.is_multiple_of(4) && lba < capacity && capacity - lba >= 4
}

pub fn slot_encode(uuid: &[u8; 16], capacity: u64, slot: &Slot) -> Result<Vec<u8>, E> {
    if !capacity.is_multiple_of(4) || !page_fits(slot.catalog_lba, capacity) || slot.generation == 0
    {
        return Err(E::Invalid);
    }
    let mut b = vec![0; BLOCK];
    b[..8].copy_from_slice(b"LEAFSTOR");
    put16(&mut b, 8, 1);
    put16(&mut b, 10, 80);
    b[16..32].copy_from_slice(uuid);
    put64(&mut b, 32, capacity);
    put64(&mut b, 40, slot.generation);
    put64(&mut b, 48, slot.catalog_lba);
    put32(&mut b, 56, slot.catalog_crc);
    put32(&mut b, 60, BLOCK as u32);
    put32(&mut b, 64, PAGE_BYTES as u32);
    let crc = crc32c(&b);
    put32(&mut b, 68, crc);
    Ok(b)
}
pub fn slot_decode(b: &[u8], uuid: &[u8; 16], capacity: u64) -> Result<Slot, E> {
    if b.len() != BLOCK || u32_at(b, 68) != record_crc(b, 68) {
        return Err(E::Corrupt);
    }
    if &b[..8] != b"LEAFSTOR"
        || u16_at(b, 8) != 1
        || u16_at(b, 10) != 80
        || u32_at(b, 12) != 0
        || u32_at(b, 60) != BLOCK as u32
        || u32_at(b, 64) != PAGE_BYTES as u32
        || !zero(&b[72..])
    {
        return Err(E::Unsupported);
    }
    if &b[16..32] != uuid {
        return Err(E::Identity);
    }
    if u64_at(b, 32) != capacity
        || !capacity.is_multiple_of(4)
        || u64_at(b, 40) == 0
        || !page_fits(u64_at(b, 48), capacity)
    {
        return Err(E::Unsupported);
    }
    Ok(Slot {
        generation: u64_at(b, 40),
        catalog_lba: u64_at(b, 48),
        catalog_crc: u32_at(b, 56),
    })
}
fn page_init(
    uuid: &[u8; 16],
    kind: u8,
    lba: u64,
    generation: u64,
    owner: u64,
    count: usize,
) -> Vec<u8> {
    let mut b = vec![0; PAGE_BYTES];
    b[..4].copy_from_slice(b"LSPG");
    put16(&mut b, 4, 1);
    b[6] = kind;
    put64(&mut b, 8, lba);
    put64(&mut b, 16, generation);
    put64(&mut b, 24, owner);
    put16(&mut b, 32, count);
    b[56..72].copy_from_slice(uuid);
    b
}
fn check_page(
    b: &[u8],
    uuid: &[u8; 16],
    kind: u8,
    lba: u64,
    generation: u64,
    owner: u64,
) -> Result<(), E> {
    if b.len() != PAGE_BYTES || u32_at(b, 40) != record_crc(b, 40) || &b[..4] != b"LSPG" {
        return Err(E::Corrupt);
    }
    if u16_at(b, 4) != 1 || b[6] != kind || b[7] != 0 {
        return Err(E::Unsupported);
    }
    if &b[56..72] != uuid {
        return Err(E::Identity);
    }
    if u64_at(b, 8) != lba
        || u64_at(b, 16) == 0
        || u64_at(b, 16) > generation
        || u64_at(b, 24) != owner
        || !zero(&b[44..56])
        || !zero(&b[72..HEADER])
    {
        return Err(E::Corrupt);
    }
    Ok(())
}
fn catalog_valid(c: &Catalog, capacity: u64, lba: u64) -> bool {
    if c.buckets.len() > BUCKETS_MAX {
        return false;
    }
    let mut seen = [false; BUCKETS_MAX];
    for (i, b) in c.buckets.iter().enumerate() {
        if b.id == 0
            || b.id > c.buckets.len() as u64
            || seen[(b.id - 1) as usize]
            || !bucket_valid(&b.name)
            || !page_fits(b.root, capacity)
            || b.root == lba
            || (i > 0 && c.buckets[i - 1].name >= b.name)
            || c.buckets[..i].iter().any(|p| p.root == b.root)
        {
            return false;
        }
        seen[(b.id - 1) as usize] = true;
    }
    true
}
pub fn catalog_encode(uuid: &[u8; 16], slot: &Slot, c: &Catalog) -> Result<Vec<u8>, E> {
    if c.buckets.len() > BUCKETS_MAX {
        return Err(E::Full);
    }
    if !page_fits(slot.catalog_lba, u64::MAX)
        || slot.generation == 0
        || !catalog_valid(c, u64::MAX, slot.catalog_lba)
    {
        return Err(E::Invalid);
    }
    let mut b = page_init(
        uuid,
        1,
        slot.catalog_lba,
        slot.generation,
        0,
        c.buckets.len(),
    );
    put16(&mut b, 36, HEADER + 96 * c.buckets.len());
    put16(&mut b, 38, PAGE_BYTES);
    for (i, bucket) in c.buckets.iter().enumerate() {
        let n = HEADER + i * 96;
        put64(&mut b, n, bucket.id);
        put64(&mut b, n + 8, bucket.root);
        b[n + 16] = bucket.name.len() as u8;
        b[n + 17..n + 17 + bucket.name.len()].copy_from_slice(bucket.name.as_bytes());
    }
    let crc = crc32c(&b);
    put32(&mut b, 40, crc);
    Ok(b)
}
pub fn catalog_decode(b: &[u8], uuid: &[u8; 16], capacity: u64, slot: &Slot) -> Result<Catalog, E> {
    check_page(b, uuid, 1, slot.catalog_lba, slot.generation, 0)?;
    let count = u16_at(b, 32);
    let end = HEADER + 96 * count;
    if !page_fits(slot.catalog_lba, capacity)
        || slot.catalog_crc != u32_at(b, 40)
        || count > BUCKETS_MAX
        || u16_at(b, 34) != 0
        || u16_at(b, 36) != end
        || u16_at(b, 38) != PAGE_BYTES
        || !zero(&b[end..])
    {
        return Err(E::Corrupt);
    }
    let mut c = Catalog::default();
    for i in 0..count {
        let n = HEADER + 96 * i;
        let len = b[n + 16] as usize;
        if len == 0
            || len > BUCKET_MAX
            || b[n + 17..n + 17 + len].contains(&0)
            || !zero(&b[n + 17 + len..n + 96])
        {
            return Err(E::Corrupt);
        }
        let name = std::str::from_utf8(&b[n + 17..n + 17 + len])
            .map_err(|_| E::Corrupt)?
            .to_owned();
        c.buckets.push(Bucket {
            id: u64_at(b, n),
            root: u64_at(b, n + 8),
            name,
        });
    }
    if !catalog_valid(&c, capacity, slot.catalog_lba) {
        return Err(E::Corrupt);
    }
    Ok(c)
}
fn leaf_valid(leaf: &Leaf, root: u64, capacity: u64) -> bool {
    for (i, e) in leaf.entries.iter().enumerate() {
        if !key_valid(&e.key)
            || e.size > VALUE_MAX as u64
            || (i > 0 && leaf.entries[i - 1].key >= e.key)
        {
            return false;
        }
        if e.size == 0 {
            if e.lba != 0 || e.crc != 0 {
                return false;
            }
            continue;
        }
        let blocks = payload_blocks(e.size);
        if e.lba < 4
            || e.lba >= capacity
            || blocks > capacity - e.lba
            || (e.lba < root + 4 && e.lba + blocks > root)
        {
            return false;
        }
    }
    true
}
fn common_prefix(leaf: &Leaf) -> usize {
    match (leaf.entries.first(), leaf.entries.last()) {
        (Some(a), Some(b)) => a.key.iter().zip(&b.key).take_while(|(x, y)| x == y).count(),
        _ => 0,
    }
}
pub fn leaf_encode(
    uuid: &[u8; 16],
    generation: u64,
    bucket: &Bucket,
    leaf: &Leaf,
) -> Result<Vec<u8>, E> {
    let count = leaf.entries.len();
    if count > ENTRIES_MAX {
        return Err(E::Full);
    }
    if generation == 0
        || bucket.id == 0
        || !page_fits(bucket.root, u64::MAX)
        || !leaf_valid(leaf, bucket.root, u64::MAX)
    {
        return Err(E::Invalid);
    }
    let prefix = common_prefix(leaf);
    let end = HEADER + prefix + 4 * count;
    let mut packed = PAGE_BYTES;
    let mut b = page_init(uuid, 3, bucket.root, generation, bucket.id, count);
    put16(&mut b, 34, prefix);
    put16(&mut b, 36, end);
    if prefix > 0 {
        b[HEADER..HEADER + prefix].copy_from_slice(&leaf.entries[0].key[..prefix]);
    }
    for (i, e) in leaf.entries.iter().enumerate() {
        let suffix = e.key.len() - prefix;
        let len = 64 + suffix;
        if len > packed - end {
            return Err(E::Full);
        }
        packed -= len;
        let n = HEADER + prefix + i * 4;
        put16(&mut b, n, packed);
        put16(&mut b, n + 2, len);
        put16(&mut b, packed, suffix);
        b[packed + 2] = u8::from(e.size != 0);
        put64(&mut b, packed + 8, e.size);
        b[packed + 16..packed + 24].copy_from_slice(&e.mtime_ns.to_le_bytes());
        b[packed + 24..packed + 40].copy_from_slice(&e.tag);
        put64(&mut b, packed + 40, e.lba);
        put32(&mut b, packed + 48, e.size as u32);
        put32(&mut b, packed + 52, e.crc);
        b[packed + 64..packed + len].copy_from_slice(&e.key[prefix..]);
    }
    put16(&mut b, 38, packed);
    let crc = crc32c(&b);
    put32(&mut b, 40, crc);
    Ok(b)
}
pub fn leaf_decode(
    b: &[u8],
    uuid: &[u8; 16],
    capacity: u64,
    generation: u64,
    bucket: &Bucket,
) -> Result<Leaf, E> {
    check_page(b, uuid, 3, bucket.root, generation, bucket.id)?;
    let count = u16_at(b, 32);
    let prefix = u16_at(b, 34);
    let end = HEADER + prefix + 4 * count;
    let packed = u16_at(b, 38);
    if bucket.id == 0
        || !page_fits(bucket.root, capacity)
        || count > ENTRIES_MAX
        || prefix > KEY_MAX
        || u16_at(b, 36) != end
        || end > packed
        || packed > PAGE_BYTES
        || !zero(&b[end..packed])
    {
        return Err(E::Corrupt);
    }
    let mut leaf = Leaf::default();
    let mut ranges = Vec::new();
    let mut bytes = 0;
    for i in 0..count {
        let n = HEADER + prefix + i * 4;
        let off = u16_at(b, n);
        let len = u16_at(b, n + 2);
        if off < packed || off > PAGE_BYTES || len < 64 || len > PAGE_BYTES - off {
            return Err(E::Corrupt);
        }
        if ranges.iter().any(|&(a, z)| a < off + len && off < z) {
            return Err(E::Corrupt);
        }
        ranges.push((off, off + len));
        let cell = &b[off..off + len];
        let suffix = u16_at(cell, 0);
        if suffix != len - 64
            || suffix > KEY_MAX - prefix
            || !zero(&cell[3..8])
            || !zero(&cell[56..64])
        {
            return Err(E::Corrupt);
        }
        if cell[2] > 1 {
            return Err(E::Unsupported);
        }
        let size = u64_at(cell, 8);
        if (cell[2] == 0) != (size == 0) || u64::from(u32_at(cell, 48)) != size {
            return Err(E::Corrupt);
        }
        let mut key = b[HEADER..HEADER + prefix].to_vec();
        key.extend_from_slice(&cell[64..]);
        leaf.entries.push(Entry {
            key,
            size,
            lba: u64_at(cell, 40),
            mtime_ns: i64::from_le_bytes(cell[16..24].try_into().unwrap()),
            tag: cell[24..40].try_into().unwrap(),
            crc: u32_at(cell, 52),
        });
        bytes += len;
    }
    if bytes != PAGE_BYTES - packed
        || !leaf_valid(&leaf, bucket.root, capacity)
        || common_prefix(&leaf) != prefix
    {
        return Err(E::Corrupt);
    }
    Ok(leaf)
}
