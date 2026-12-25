use alloc::collections::BTreeMap;
use alloc::vec::Vec;

use crate::{Error, Result};

pub const PAGE: usize = 4096;
const MAX_SIZE: u64 = i64::MAX as u64;

/// The contents of a file. Pages that were never written are not there and read as zeros.
#[derive(Default)]
pub struct Pages {
    pages: BTreeMap<u64, Vec<u8>>,
    size: u64,
}

fn last_page(offset: u64, len: u64) -> Result<u64> {
    let end = offset.checked_add(len).filter(|end| *end <= MAX_SIZE);
    Ok(end.ok_or(Error::TooBig)?.div_ceil(PAGE as u64))
}

impl Pages {
    pub fn size(&self) -> u64 {
        self.size
    }

    pub fn count(&self) -> u64 {
        self.pages.len() as u64
    }

    /// Pages that a write has to add.
    pub fn missing(&self, offset: u64, len: u64) -> Result<u64> {
        let end = last_page(offset, len)?;
        let start = offset / PAGE as u64;
        if len == 0 {
            return Ok(0);
        }
        Ok(end - start - self.pages.range(start..end).count() as u64)
    }

    pub fn read(&self, offset: u64, buf: &mut [u8]) -> usize {
        let left = self.size.saturating_sub(offset);
        let len = usize::try_from(left).unwrap_or(usize::MAX).min(buf.len());
        let mut rest = buf.get_mut(..len).unwrap_or_default();
        let mut at = offset;
        while !rest.is_empty() {
            let skip = (at % PAGE as u64) as usize;
            let step = rest.len().min(PAGE - skip);
            let (part, tail) = rest.split_at_mut(step);
            let page = self.pages.get(&(at / PAGE as u64));
            match page.and_then(|page| page.get(skip..skip + step)) {
                Some(data) => part.copy_from_slice(data),
                None => part.fill(0),
            }
            at += step as u64;
            rest = tail;
        }
        len
    }

    pub fn write(&mut self, offset: u64, data: &[u8]) -> Result<()> {
        last_page(offset, data.len() as u64)?;
        let mut at = offset;
        let mut rest = data;
        while !rest.is_empty() {
            let skip = (at % PAGE as u64) as usize;
            let step = rest.len().min(PAGE - skip);
            let (part, tail) = rest.split_at(step);
            let page = self.page(at / PAGE as u64)?;
            if let Some(target) = page.get_mut(skip..skip + step) {
                target.copy_from_slice(part);
            }
            at += step as u64;
            self.size = self.size.max(at);
            rest = tail;
        }
        Ok(())
    }

    fn page(&mut self, index: u64) -> Result<&mut Vec<u8>> {
        let page = self.pages.entry(index).or_default();
        if page.is_empty() {
            if page.try_reserve_exact(PAGE).is_err() {
                self.pages.remove(&index);
                return Err(Error::NoMemory);
            }
            page.resize(PAGE, 0);
        }
        self.pages.get_mut(&index).ok_or(Error::NoMemory)
    }

    pub fn resize(&mut self, size: u64) -> Result<()> {
        let end = last_page(size, 0)?;
        if size < self.size {
            self.pages.split_off(&end);
            let skip = (size % PAGE as u64) as usize;
            if skip != 0
                && let Some(page) = self.pages.get_mut(&(size / PAGE as u64))
            {
                page.iter_mut().skip(skip).for_each(|byte| *byte = 0);
            }
        }
        self.size = size;
        Ok(())
    }
}
