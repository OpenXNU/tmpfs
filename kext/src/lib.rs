#![no_std]

extern crate alloc;

use alloc::boxed::Box;
use core::alloc::{GlobalAlloc, Layout};
use core::ffi::{CStr, c_char, c_int, c_void};
use core::{ptr, slice, str};

use tmpfs::{Changes, Error, NewFile, Options, Tmpfs};

const ENOENT: c_int = 2;
const ENOMEM: c_int = 12;
const EEXIST: c_int = 17;
const ENOTDIR: c_int = 20;
const EISDIR: c_int = 21;
const EINVAL: c_int = 22;
const EFBIG: c_int = 27;
const ENOSPC: c_int = 28;
const ENOTEMPTY: c_int = 66;
const EILSEQ: c_int = 92;
const ENOATTR: c_int = 93;

const ALLOC_ALIGN: usize = 16;

unsafe extern "C" {
    fn tmpfs_alloc(size: usize) -> *mut c_void;
    fn tmpfs_free(data: *mut c_void, size: usize);
    fn tmpfs_panic() -> !;
}

struct KernelAllocator;

// SAFETY: tmpfs_alloc returns 16-byte aligned blocks or null, and larger alignments are refused.
unsafe impl GlobalAlloc for KernelAllocator {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        if layout.align() > ALLOC_ALIGN {
            return ptr::null_mut();
        }
        unsafe { tmpfs_alloc(layout.size()).cast() }
    }

    unsafe fn dealloc(&self, data: *mut u8, layout: Layout) {
        unsafe { tmpfs_free(data.cast(), layout.size()) }
    }
}

#[global_allocator]
static ALLOCATOR: KernelAllocator = KernelAllocator;

#[panic_handler]
fn panic(_: &core::panic::PanicInfo<'_>) -> ! {
    unsafe { tmpfs_panic() }
}

#[repr(C)]
pub struct Attributes {
    id: u64,
    parent: u64,
    size: u64,
    allocated: u64,
    created: u64,
    modified: u64,
    changed: u64,
    accessed: u64,
    links: u32,
    uid: u32,
    gid: u32,
    flags: u32,
    device: u32,
    mode: u16,
}

#[repr(C)]
pub struct RawChanges {
    created: u64,
    modified: u64,
    accessed: u64,
    set: u32,
    uid: u32,
    gid: u32,
    flags: u32,
    mode: u16,
}

impl RawChanges {
    fn changes(&self) -> Changes {
        let is_set = |bit: u32| self.set & 1 << bit != 0;
        Changes {
            mode: is_set(0).then_some(self.mode),
            uid: is_set(1).then_some(self.uid),
            gid: is_set(2).then_some(self.gid),
            flags: is_set(3).then_some(self.flags),
            created: is_set(4).then_some(self.created),
            modified: is_set(5).then_some(self.modified),
            accessed: is_set(6).then_some(self.accessed),
        }
    }

    fn file<'a>(&self, link: Option<&'a str>) -> NewFile<'a> {
        NewFile {
            mode: self.mode,
            uid: self.uid,
            gid: self.gid,
            device: 0,
            link,
        }
    }
}

#[repr(C)]
pub struct Name {
    directory: u64,
    text: *const c_char,
    len: usize,
}

impl Name {
    /// # Safety
    /// `text` must be readable for `len` bytes.
    unsafe fn get(&self) -> Result<(u64, &str), c_int> {
        let bytes = unsafe { slice::from_raw_parts(self.text.cast(), self.len) };
        let text = str::from_utf8(bytes).map_err(|_| EILSEQ)?;
        Ok((self.directory, text))
    }
}

#[repr(C)]
pub struct Usage {
    limit: u64,
    used: u64,
    count: u64,
    most: u64,
}

#[repr(C)]
pub struct RawOptions {
    pages: u64,
    nodes: u64,
    ignore_case: bool,
}

type EntryCallback = unsafe extern "C" fn(
    context: *mut c_void,
    name: *const u8,
    len: usize,
    id: u64,
    kind: u8,
    next: u64,
) -> bool;
type DataCallback = unsafe extern "C" fn(context: *mut c_void, data: *const u8, len: usize) -> bool;

fn errno(error: Error) -> c_int {
    match error {
        Error::NotFound => ENOENT,
        Error::NoAttribute => ENOATTR,
        Error::Exists => EEXIST,
        Error::NotDirectory => ENOTDIR,
        Error::IsDirectory => EISDIR,
        Error::NotEmpty => ENOTEMPTY,
        Error::InvalidName | Error::Loop | Error::NotFile => EINVAL,
        Error::NoSpace => ENOSPC,
        Error::NoMemory => ENOMEM,
        Error::TooBig => EFBIG,
    }
}

fn status(result: Result<(), c_int>) -> c_int {
    result.err().unwrap_or(0)
}

/// # Safety
/// `text` must be a C string.
unsafe fn string<'a>(text: *const c_char) -> Result<&'a str, c_int> {
    unsafe { CStr::from_ptr(text) }.to_str().map_err(|_| EILSEQ)
}

#[unsafe(no_mangle)]
pub extern "C" fn tmpfs_new(options: &RawOptions, root: &RawChanges, now: u64) -> *mut Tmpfs {
    let options = Options {
        pages: options.pages,
        nodes: options.nodes,
        ignore_case: options.ignore_case,
    };
    Box::into_raw(Box::new(Tmpfs::new(options, &root.file(None), now)))
}

/// # Safety
/// `fs` must come from `tmpfs_new` and must not be used afterwards.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn tmpfs_delete(fs: *mut Tmpfs) {
    drop(unsafe { Box::from_raw(fs) });
}

#[unsafe(no_mangle)]
pub extern "C" fn tmpfs_usage(fs: &Tmpfs, usage: &mut Usage) {
    *usage = Usage {
        limit: fs.limit(),
        used: fs.used(),
        count: fs.count(),
        most: fs.most(),
    };
}

#[unsafe(no_mangle)]
pub extern "C" fn tmpfs_set_limit(fs: &mut Tmpfs, limit: u64) -> c_int {
    status(fs.set_limit(limit).map_err(errno))
}

#[unsafe(no_mangle)]
pub extern "C" fn tmpfs_attributes(fs: &Tmpfs, id: u64, out: &mut Attributes) -> c_int {
    let result = fs.attributes(id).map_err(errno);
    status(result.map(|from| {
        *out = Attributes {
            id: from.id,
            parent: from.parent,
            size: from.size,
            allocated: from.allocated,
            created: from.created,
            modified: from.modified,
            changed: from.changed,
            accessed: from.accessed,
            links: from.links,
            uid: from.uid,
            gid: from.gid,
            flags: from.flags,
            device: from.device,
            mode: from.mode,
        }
    }))
}

#[unsafe(no_mangle)]
pub extern "C" fn tmpfs_set_attributes(
    fs: &mut Tmpfs,
    id: u64,
    changes: &RawChanges,
    now: u64,
) -> c_int {
    let result = fs.set_attributes(id, &changes.changes(), now);
    status(result.map_err(errno))
}

/// # Safety
/// `name` must hold a readable name.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn tmpfs_lookup(fs: &Tmpfs, name: &Name, id: &mut u64) -> c_int {
    let result = unsafe { name.get() }
        .and_then(|(directory, name)| fs.lookup(directory, name).map_err(errno));
    status(result.map(|found| *id = found))
}

/// # Safety
/// `callback` must accept `context`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn tmpfs_read_dir(
    fs: &Tmpfs,
    id: u64,
    position: u64,
    callback: EntryCallback,
    context: *mut c_void,
) -> c_int {
    let result = fs.read_dir(id, position).map_err(errno);
    status(result.map(|entries| {
        for entry in entries {
            let (name, kind) = (entry.name.as_bytes(), entry.kind.bits());
            let (len, next) = (name.len(), entry.position);
            if !unsafe { callback(context, name.as_ptr(), len, entry.id, kind, next) } {
                break;
            }
        }
    }))
}

/// # Safety
/// `name` must hold a readable name, and `link` must be null or a C string.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn tmpfs_create(
    fs: &mut Tmpfs,
    name: &Name,
    file: &RawChanges,
    link: *const c_char,
    now: u64,
    id: &mut u64,
) -> c_int {
    let mut create = || {
        let (directory, name) = unsafe { name.get() }?;
        let link = match link.is_null() {
            true => None,
            false => Some(unsafe { string(link) }?),
        };
        fs.create(directory, name, &file.file(link), now)
            .map_err(errno)
    };
    status(create().map(|made| *id = made))
}

/// # Safety
/// `name` must hold a readable name.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn tmpfs_link(fs: &mut Tmpfs, id: u64, name: &Name, now: u64) -> c_int {
    let result = unsafe { name.get() };
    status(result.and_then(|(dir, name)| fs.link(id, dir, name, now).map_err(errno)))
}

/// # Safety
/// `name` must hold a readable name.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn tmpfs_remove(fs: &mut Tmpfs, name: &Name, now: u64) -> c_int {
    let result = unsafe { name.get() };
    status(result.and_then(|(dir, name)| fs.remove(dir, name, now).map_err(errno)))
}

/// # Safety
/// `from` and `to` must hold readable names.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn tmpfs_rename(fs: &mut Tmpfs, from: &Name, to: &Name, now: u64) -> c_int {
    let mut rename = || {
        let (from, to) = unsafe { (from.get()?, to.get()?) };
        fs.rename(from, to, now).map_err(errno)
    };
    status(rename())
}

#[unsafe(no_mangle)]
pub extern "C" fn tmpfs_reclaim(fs: &mut Tmpfs, id: u64) -> c_int {
    status(fs.reclaim(id).map_err(errno))
}

/// # Safety
/// `callback` must accept `context`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn tmpfs_read_link(
    fs: &Tmpfs,
    id: u64,
    callback: DataCallback,
    context: *mut c_void,
) -> c_int {
    let result = fs.read_link(id).map_err(errno);
    status(result.map(|link| {
        unsafe { callback(context, link.as_ptr(), link.len()) };
    }))
}

/// # Safety
/// `data` must be writable for `len` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn tmpfs_read(
    fs: &Tmpfs,
    id: u64,
    offset: u64,
    data: *mut u8,
    len: usize,
    done: &mut usize,
) -> c_int {
    let buf = unsafe { slice::from_raw_parts_mut(data, len) };
    let result = fs.read(id, offset, buf).map_err(errno);
    status(result.map(|len| *done = len))
}

/// # Safety
/// `data` must be readable for `len` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn tmpfs_write(
    fs: &mut Tmpfs,
    id: u64,
    offset: u64,
    data: *const u8,
    len: usize,
    now: u64,
) -> c_int {
    let data = unsafe { slice::from_raw_parts(data, len) };
    status(fs.write(id, offset, data, now).map_err(errno))
}

#[unsafe(no_mangle)]
pub extern "C" fn tmpfs_resize(fs: &mut Tmpfs, id: u64, size: u64, now: u64) -> c_int {
    status(fs.resize(id, size, now).map_err(errno))
}

/// # Safety
/// `name` must be a C string, and `callback` must accept `context`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn tmpfs_xattr(
    fs: &Tmpfs,
    id: u64,
    name: *const c_char,
    callback: DataCallback,
    context: *mut c_void,
) -> c_int {
    let result = unsafe { string(name) }.and_then(|name| fs.xattr(id, name).map_err(errno));
    status(result.map(|data| {
        unsafe { callback(context, data.as_ptr(), data.len()) };
    }))
}

/// # Safety
/// `callback` must accept `context`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn tmpfs_xattrs(
    fs: &Tmpfs,
    id: u64,
    callback: DataCallback,
    context: *mut c_void,
) -> c_int {
    let result = fs.xattrs(id).map_err(errno);
    status(result.map(|mut names| {
        names.all(|name| unsafe { callback(context, name.as_ptr(), name.len()) });
    }))
}

/// # Safety
/// `name` must be a C string, and `data` must be readable for `len` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn tmpfs_set_xattr(
    fs: &mut Tmpfs,
    id: u64,
    name: *const c_char,
    data: *const u8,
    len: usize,
    now: u64,
) -> c_int {
    let data = unsafe { slice::from_raw_parts(data, len) };
    let name = unsafe { string(name) };
    status(name.and_then(|name| fs.set_xattr(id, name, data, now).map_err(errno)))
}

/// # Safety
/// `name` must be a C string.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn tmpfs_remove_xattr(
    fs: &mut Tmpfs,
    id: u64,
    name: *const c_char,
    now: u64,
) -> c_int {
    let name = unsafe { string(name) };
    status(name.and_then(|name| fs.remove_xattr(id, name, now).map_err(errno)))
}
