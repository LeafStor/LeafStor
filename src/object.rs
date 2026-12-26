// SPDX-License-Identifier: Apache-2.0
use crate::ObjectError;
use crate::allocator::Allocator;
use crate::block::{BLOCK_BYTES, Backend, Volume};
use crate::format::{
    self, BUCKETS_MAX, Bucket, Catalog, ENTRIES_MAX, Entry, Leaf, PAGE_BYTES, Slot, VALUE_MAX,
};
use std::time::{SystemTime, UNIX_EPOCH};

/// A serialized object engine bound exclusively to a verified LeafStor volume.
/// Dropping an unfinished operation makes this store unavailable until a fresh binding.
pub struct Store<B: Backend> {
    volume: Volume<B>,
    uuid: [u8; 16],
    allocator: Option<Allocator>,
    slots: [Option<Slot>; 2],
    active: usize,
    catalog: Catalog,
    ready: bool,
    read_only: bool,
    stopped: bool,
    needs_reopen_flush: bool,
    in_flight: bool,
    slot_submitted: bool,
}

impl<B: Backend> Store<B> {
    pub fn new(volume: Volume<B>, uuid: [u8; 16]) -> Result<Self, ObjectError> {
        if uuid == [0; 16] || !volume.is_open() {
            return Err(ObjectError::Invalid);
        }
        Ok(Self {
            volume,
            uuid,
            allocator: None,
            slots: [None, None],
            active: 0,
            catalog: Catalog::default(),
            ready: false,
            read_only: false,
            stopped: false,
            needs_reopen_flush: false,
            in_flight: false,
            slot_submitted: false,
        })
    }

    pub fn generation(&self) -> u64 {
        if self.ready {
            self.slots[self.active].as_ref().map_or(0, |s| s.generation)
        } else {
            0
        }
    }
    pub fn read_only(&self) -> bool {
        self.read_only
    }
    pub fn volume(&self) -> &Volume<B> {
        &self.volume
    }
    pub fn volume_mut(&mut self) -> &mut Volume<B> {
        &mut self.volume
    }
    pub fn into_volume(self) -> Volume<B> {
        self.volume
    }

    fn admission(&mut self) -> Result<(), ObjectError> {
        if self.stopped || self.in_flight || self.volume.admission().is_err() {
            Err(ObjectError::Closed)
        } else {
            Ok(())
        }
    }
    fn begin(&mut self) -> Result<(), ObjectError> {
        self.admission()?;
        self.in_flight = true;
        self.slot_submitted = false;
        Ok(())
    }
    fn finish<T>(&mut self, result: Result<T, ObjectError>) -> Result<T, ObjectError> {
        self.in_flight = false;
        match result {
            Ok(value) => Ok(value),
            Err(error) => {
                if self.slot_submitted {
                    self.stopped = true;
                    return Err(ObjectError::Unknown);
                }
                if let Some(allocator) = &mut self.allocator {
                    allocator.discard();
                }
                if error == ObjectError::Io || self.volume.admission().is_err() {
                    self.stopped = true;
                }
                if !self.ready {
                    self.allocator = None;
                }
                Err(error)
            }
        }
    }
    fn ready_for(&mut self, mutation: bool) -> Result<(), ObjectError> {
        self.admission()?;
        if !self.ready {
            return Err(ObjectError::Closed);
        }
        if mutation {
            if self.read_only {
                return Err(ObjectError::ReadOnly);
            }
            if self.generation() == u64::MAX {
                return Err(ObjectError::Full);
            }
        }
        Ok(())
    }
    fn bucket_position(&self, name: &str) -> Result<usize, usize> {
        self.catalog
            .buckets
            .binary_search_by(|b| b.name.as_str().cmp(name))
    }
    fn allocator(&mut self) -> &mut Allocator {
        self.allocator.as_mut().expect("initialized allocator")
    }

    pub async fn initialize(&mut self) -> Result<(), ObjectError> {
        self.admission()?;
        if self.ready {
            return Err(ObjectError::Busy);
        }
        self.begin()?;
        let result = self.initialize_inner().await;
        self.finish(result)
    }
    async fn initialize_inner(&mut self) -> Result<(), ObjectError> {
        self.allocator = Some(Allocator::new(self.volume.capacity_blocks())?);
        let mut position = 0;
        while position < self.volume.capacity_blocks() {
            let blocks =
                (self.volume.capacity_blocks() - position).min((VALUE_MAX as u64) / BLOCK_BYTES);
            let mut bytes = vec![0; (blocks * BLOCK_BYTES) as usize];
            self.volume
                .read(position, blocks, &mut bytes)
                .await
                .map_err(|_| ObjectError::Io)?;
            if bytes.iter().any(|b| *b != 0) {
                return Err(ObjectError::NotEmpty);
            }
            position += blocks;
        }
        self.commit(Catalog::default(), None, None, true).await
    }

    pub async fn open(&mut self) -> Result<(), ObjectError> {
        self.admission()?;
        if self.ready {
            return Err(ObjectError::Busy);
        }
        self.begin()?;
        let result = self.open_inner().await;
        self.finish(result)
    }
    async fn open_inner(&mut self) -> Result<(), ObjectError> {
        let capacity = self.volume.capacity_blocks();
        self.allocator = Some(Allocator::new(capacity)?);
        self.catalog = Catalog::default();
        self.slots = [None, None];
        let mut anchors = vec![0; PAGE_BYTES];
        self.volume
            .read(0, 4, &mut anchors)
            .await
            .map_err(|_| ObjectError::Io)?;
        if anchors[8192..].iter().any(|b| *b != 0) {
            return Err(ObjectError::Corrupt);
        }
        for i in 0..2 {
            match format::slot_decode(&anchors[i * 4096..(i + 1) * 4096], &self.uuid, capacity) {
                Ok(slot) => self.slots[i] = Some(slot),
                Err(ObjectError::Corrupt) => {}
                Err(error) => return Err(error),
            }
        }
        let walking: Vec<usize> = match (&self.slots[0], &self.slots[1]) {
            (None, None) => return Err(ObjectError::Corrupt),
            (Some(_), None) => {
                self.read_only = true;
                self.active = 0;
                vec![0]
            }
            (None, Some(_)) => {
                self.read_only = true;
                self.active = 1;
                vec![1]
            }
            (Some(a), Some(b)) => {
                if a.generation.abs_diff(b.generation) > 1
                    || (a.generation == b.generation && anchors[..4096] != anchors[4096..8192])
                {
                    return Err(ObjectError::Corrupt);
                }
                self.read_only = false;
                self.active = usize::from(b.generation > a.generation);
                if a.generation == b.generation {
                    vec![self.active]
                } else {
                    vec![1 - self.active, self.active]
                }
            }
        };
        let mut previous: Option<Catalog> = None;
        for slot_index in walking {
            let slot = self.slots[slot_index].clone().expect("valid slot");
            let mut page = vec![0; PAGE_BYTES];
            self.volume
                .read(slot.catalog_lba, 4, &mut page)
                .await
                .map_err(|_| ObjectError::Io)?;
            let catalog = format::catalog_decode(&page, &self.uuid, capacity, &slot)?;
            self.allocator()
                .track_catalog(slot_index, slot.catalog_lba)?;
            for bucket in &catalog.buckets {
                self.volume
                    .read(bucket.root, 4, &mut page)
                    .await
                    .map_err(|_| ObjectError::Io)?;
                let leaf =
                    format::leaf_decode(&page, &self.uuid, capacity, slot.generation, bucket)?;
                self.allocator().track_leaf(slot_index, bucket, &leaf)?;
            }
            if let Some(old_catalog) = previous {
                for old in old_catalog.buckets {
                    let position = catalog
                        .buckets
                        .binary_search_by(|b| b.name.cmp(&old.name))
                        .map_err(|_| ObjectError::Corrupt)?;
                    if catalog.buckets[position].id != old.id {
                        return Err(ObjectError::Corrupt);
                    }
                }
            }
            previous = Some(catalog);
        }
        self.allocator().rebuild()?;
        self.catalog = previous.expect("at least one graph");
        self.ready = true;
        self.needs_reopen_flush = true;
        Ok(())
    }

    pub async fn create_bucket(&mut self, name: &str) -> Result<(), ObjectError> {
        self.ready_for(true)?;
        if !format::bucket_valid(name) {
            return Err(ObjectError::Invalid);
        }
        let position = self
            .bucket_position(name)
            .err()
            .ok_or(ObjectError::Exists)?;
        if self.catalog.buckets.len() == BUCKETS_MAX {
            return Err(ObjectError::Full);
        }
        let mut next = self.catalog.clone();
        next.buckets.insert(
            position,
            Bucket {
                id: next.buckets.len() as u64 + 1,
                root: 0,
                name: name.to_owned(),
            },
        );
        self.begin()?;
        let result = self
            .commit(next, Some((position, Leaf::default())), None, false)
            .await;
        self.finish(result)
    }

    pub async fn put(&mut self, bucket: &str, key: &[u8], body: &[u8]) -> Result<(), ObjectError> {
        self.put_declared(bucket, key, body, body.len() as u64)
            .await
    }
    pub async fn put_declared(
        &mut self,
        bucket: &str,
        key: &[u8],
        body: &[u8],
        declared_size: u64,
    ) -> Result<(), ObjectError> {
        self.validate_key_input(bucket, key, true)?;
        if declared_size > VALUE_MAX as u64 {
            return Err(ObjectError::TooLarge);
        }
        if body.len() as u64 != declared_size {
            return Err(ObjectError::Length);
        }
        let position = self
            .bucket_position(bucket)
            .map_err(|_| ObjectError::NotFound)?;
        self.begin()?;
        let result = self.put_inner(position, key, body, None).await;
        self.finish(result)
    }
    /// Explicit metadata supports deterministic fixtures and preserves opaque tags.
    pub async fn put_with_metadata(
        &mut self,
        bucket: &str,
        key: &[u8],
        body: &[u8],
        mtime_ns: i64,
        tag: [u8; 16],
    ) -> Result<(), ObjectError> {
        self.validate_key_input(bucket, key, true)?;
        if body.len() > VALUE_MAX {
            return Err(ObjectError::TooLarge);
        }
        let position = self
            .bucket_position(bucket)
            .map_err(|_| ObjectError::NotFound)?;
        self.begin()?;
        let result = self
            .put_inner(position, key, body, Some((mtime_ns, tag)))
            .await;
        self.finish(result)
    }
    fn validate_key_request(
        &mut self,
        bucket: &str,
        key: &[u8],
        mutation: bool,
    ) -> Result<usize, ObjectError> {
        self.validate_key_input(bucket, key, mutation)?;
        self.bucket_position(bucket)
            .map_err(|_| ObjectError::NotFound)
    }
    fn validate_key_input(
        &mut self,
        bucket: &str,
        key: &[u8],
        mutation: bool,
    ) -> Result<(), ObjectError> {
        self.ready_for(mutation)?;
        if !format::bucket_valid(bucket) || !format::key_valid(key) {
            return Err(ObjectError::Invalid);
        }
        Ok(())
    }
    async fn read_leaf(&mut self, index: usize) -> Result<Leaf, ObjectError> {
        let bucket = &self.catalog.buckets[index];
        let mut page = vec![0; PAGE_BYTES];
        self.volume
            .read(bucket.root, 4, &mut page)
            .await
            .map_err(|_| ObjectError::Io)?;
        let result = format::leaf_decode(
            &page,
            &self.uuid,
            self.volume.capacity_blocks(),
            self.generation(),
            bucket,
        );
        if result.is_err() {
            self.stopped = true;
        }
        result
    }
    async fn put_inner(
        &mut self,
        index: usize,
        key: &[u8],
        body: &[u8],
        metadata: Option<(i64, [u8; 16])>,
    ) -> Result<(), ObjectError> {
        let mut leaf = self.read_leaf(index).await?;
        let found = leaf.entries.binary_search_by(|e| e.key.as_slice().cmp(key));
        if found.is_err() && leaf.entries.len() == ENTRIES_MAX {
            return Err(ObjectError::Full);
        }
        let (mtime_ns, tag) = match metadata {
            Some(value) => value,
            None => {
                let now = SystemTime::now()
                    .duration_since(UNIX_EPOCH)
                    .map_err(|_| ObjectError::Io)?;
                let nanos = i64::try_from(now.as_nanos()).map_err(|_| ObjectError::Io)?;
                let mut tag = [0; 16];
                getrandom::fill(&mut tag).map_err(|_| ObjectError::Io)?;
                (nanos, tag)
            }
        };
        let mut entry = Entry {
            key: key.to_vec(),
            size: body.len() as u64,
            lba: 0,
            mtime_ns,
            tag,
            crc: 0,
        };
        let payload = if body.is_empty() {
            None
        } else {
            let blocks = format::payload_blocks(entry.size);
            entry.lba = self.allocator().reserve(blocks, 1)?;
            entry.crc = format::crc32c(body);
            let mut bytes = vec![0; (blocks * BLOCK_BYTES) as usize];
            bytes[..body.len()].copy_from_slice(body);
            Some((entry.lba, bytes))
        };
        match found {
            Ok(pos) => leaf.entries[pos] = entry,
            Err(pos) => leaf.entries.insert(pos, entry),
        }
        self.commit(self.catalog.clone(), Some((index, leaf)), payload, false)
            .await
    }

    pub async fn get(&mut self, bucket: &str, key: &[u8]) -> Result<Vec<u8>, ObjectError> {
        let position = self.validate_key_request(bucket, key, false)?;
        self.begin()?;
        let result = self.get_inner(position, key, usize::MAX).await;
        self.finish(result)
    }
    /// No byte is copied to `out` until the complete value and tail padding validate.
    pub async fn get_into(
        &mut self,
        bucket: &str,
        key: &[u8],
        out: &mut [u8],
    ) -> Result<usize, ObjectError> {
        let position = self.validate_key_request(bucket, key, false)?;
        self.begin()?;
        let result = self.get_inner(position, key, out.len()).await;
        let data = self.finish(result)?;
        out[..data.len()].copy_from_slice(&data);
        Ok(data.len())
    }
    async fn get_inner(
        &mut self,
        index: usize,
        key: &[u8],
        capacity: usize,
    ) -> Result<Vec<u8>, ObjectError> {
        let leaf = self.read_leaf(index).await?;
        let position = leaf
            .entries
            .binary_search_by(|e| e.key.as_slice().cmp(key))
            .map_err(|_| ObjectError::NotFound)?;
        let entry = &leaf.entries[position];
        if entry.size > capacity as u64 {
            return Err(ObjectError::Length);
        }
        if entry.size == 0 {
            return Ok(Vec::new());
        }
        let blocks = format::payload_blocks(entry.size);
        let mut bytes = vec![0; (blocks * BLOCK_BYTES) as usize];
        self.volume
            .read(entry.lba, blocks, &mut bytes)
            .await
            .map_err(|_| ObjectError::Io)?;
        let size = entry.size as usize;
        if format::crc32c(&bytes[..size]) != entry.crc || bytes[size..].iter().any(|b| *b != 0) {
            return Err(ObjectError::Corrupt);
        }
        bytes.truncate(size);
        Ok(bytes)
    }

    async fn commit(
        &mut self,
        mut next: Catalog,
        changed: Option<(usize, Leaf)>,
        payload: Option<(u64, Vec<u8>)>,
        initialize: bool,
    ) -> Result<(), ObjectError> {
        let generation = if initialize {
            1
        } else {
            self.generation().checked_add(1).ok_or(ObjectError::Full)?
        };
        let leaf_page = if let Some((index, leaf)) = changed {
            next.buckets[index].root = self.allocator().reserve(4, 4)?;
            Some((
                next.buckets[index].root,
                format::leaf_encode(&self.uuid, generation, &next.buckets[index], &leaf)?,
            ))
        } else {
            None
        };
        let mut candidate = Slot {
            generation,
            catalog_lba: self.allocator().reserve(4, 4)?,
            catalog_crc: 0,
        };
        let catalog_page = format::catalog_encode(&self.uuid, &candidate, &next)?;
        candidate.catalog_crc = format::page_crc(&catalog_page);
        let anchor = format::slot_encode(&self.uuid, self.volume.capacity_blocks(), &candidate)?;

        // Stabilize recovered cache-visible roots before overwriting any reusable run.
        if !initialize && self.needs_reopen_flush {
            self.volume.flush().await.map_err(|_| ObjectError::Io)?;
            self.needs_reopen_flush = false;
        }
        if let Some((lba, bytes)) = payload {
            self.volume
                .write(lba, bytes.len() as u64 / BLOCK_BYTES, &bytes)
                .await
                .map_err(|_| ObjectError::Io)?;
        }
        if let Some((lba, bytes)) = leaf_page {
            self.volume
                .write(lba, 4, &bytes)
                .await
                .map_err(|_| ObjectError::Io)?;
        }
        self.volume
            .write(candidate.catalog_lba, 4, &catalog_page)
            .await
            .map_err(|_| ObjectError::Io)?;
        self.volume.flush().await.map_err(|_| ObjectError::Io)?;
        let target = if initialize { 0 } else { 1 - self.active };
        // Any failed attempt here is conservatively uncertain, never replayable.
        self.slot_submitted = true;
        self.volume
            .write(target as u64, 1, &anchor)
            .await
            .map_err(|_| ObjectError::Io)?;
        if initialize {
            self.volume
                .write(1, 1, &anchor)
                .await
                .map_err(|_| ObjectError::Io)?;
        }
        self.volume.flush().await.map_err(|_| ObjectError::Io)?;

        // Publication and acknowledgment occur only after the second durable barrier.
        self.active = target;
        self.slots[target] = Some(candidate.clone());
        if initialize {
            self.slots[1] = Some(candidate);
        }
        self.catalog = next;
        self.ready = true;
        self.allocator().commit();
        Ok(())
    }
}
