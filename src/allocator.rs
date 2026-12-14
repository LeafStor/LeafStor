// SPDX-License-Identifier: Apache-2.0
use crate::ObjectError;
use crate::format::{Bucket, Entry, KEY_MAX, Leaf, payload_blocks};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Run {
    pub lba: u64,
    pub blocks: u64,
}

#[derive(Debug)]
struct Reference {
    run: Run,
    slot: usize,
    bucket_id: u64,
    entry: Option<Entry>,
}

/// Volatile allocation state. Successful reservations remain protected until reopen.
#[derive(Debug)]
pub struct Allocator {
    capacity: u64,
    used: Vec<u8>,
    references: Vec<Reference>,
    pending: Vec<Run>,
}

impl Allocator {
    pub fn new(capacity: u64) -> Result<Self, ObjectError> {
        if capacity < 8 {
            return Err(ObjectError::Invalid);
        }
        let bytes = usize::try_from(capacity.div_ceil(8)).map_err(|_| ObjectError::NoMemory)?;
        let mut used = Vec::new();
        used.try_reserve_exact(bytes)
            .map_err(|_| ObjectError::NoMemory)?;
        used.resize(bytes, 0);
        let mut result = Self {
            capacity,
            used,
            references: Vec::new(),
            pending: Vec::new(),
        };
        result.mark(Run { lba: 0, blocks: 4 }, true);
        Ok(result)
    }

    fn mark(&mut self, run: Run, used: bool) {
        for i in run.lba..run.lba + run.blocks {
            let mask = 1 << (i % 8);
            if used {
                self.used[(i / 8) as usize] |= mask;
            } else {
                self.used[(i / 8) as usize] &= !mask;
            }
        }
    }

    fn track(
        &mut self,
        slot: usize,
        lba: u64,
        bucket_id: u64,
        entry: Option<&Entry>,
    ) -> Result<(), ObjectError> {
        let blocks = entry.map_or(4, |e| payload_blocks(e.size));
        if lba < 4
            || lba >= self.capacity
            || blocks == 0
            || blocks > self.capacity - lba
            || entry.is_some_and(|e| e.key.len() > KEY_MAX)
            || (entry.is_none() && !lba.is_multiple_of(4))
        {
            return Err(ObjectError::Corrupt);
        }
        self.references
            .try_reserve(1)
            .map_err(|_| ObjectError::NoMemory)?;
        self.references.push(Reference {
            run: Run { lba, blocks },
            slot,
            bucket_id,
            entry: entry.cloned(),
        });
        Ok(())
    }

    pub fn track_catalog(&mut self, slot: usize, lba: u64) -> Result<(), ObjectError> {
        self.track(slot, lba, 0, None)
    }

    pub fn track_leaf(
        &mut self,
        slot: usize,
        bucket: &Bucket,
        leaf: &Leaf,
    ) -> Result<(), ObjectError> {
        self.track(slot, bucket.root, bucket.id, None)?;
        for entry in &leaf.entries {
            if entry.size != 0 {
                self.track(slot, entry.lba, bucket.id, Some(entry))?;
            }
        }
        Ok(())
    }

    pub fn rebuild(&mut self) -> Result<(), ObjectError> {
        if self.references.is_empty() {
            return Err(ObjectError::Corrupt);
        }
        self.references.sort_by_key(|r| (r.run.lba, r.slot));
        for pair in self.references.windows(2) {
            let (a, b) = (&pair[0], &pair[1]);
            let shared = a.slot != b.slot
                && a.run == b.run
                && a.bucket_id == b.bucket_id
                && a.entry == b.entry;
            if a.run.lba + a.run.blocks > b.run.lba && !shared {
                return Err(ObjectError::Corrupt);
            }
        }
        let references = std::mem::take(&mut self.references);
        for reference in references {
            self.mark(reference.run, true);
        }
        Ok(())
    }

    pub fn reserve(&mut self, blocks: u64, alignment: u64) -> Result<u64, ObjectError> {
        if blocks == 0
            || blocks > self.capacity
            || self.pending.len() >= 3
            || !matches!(alignment, 1 | 4)
        {
            return Err(ObjectError::NoSpace);
        }
        let mut start = 4;
        while start <= self.capacity - blocks {
            let mut i = start;
            while i < start + blocks && self.used[(i / 8) as usize] & (1 << (i % 8)) == 0 {
                i += 1;
            }
            if i == start + blocks {
                self.pending
                    .try_reserve(1)
                    .map_err(|_| ObjectError::NoMemory)?;
                let run = Run { lba: start, blocks };
                self.mark(run, true);
                self.pending.push(run);
                return Ok(start);
            }
            start = (i / alignment + 1) * alignment;
        }
        Err(ObjectError::NoSpace)
    }

    pub fn discard(&mut self) {
        while let Some(run) = self.pending.pop() {
            self.mark(run, false);
        }
    }

    pub fn commit(&mut self) {
        self.pending.clear();
    }
}
