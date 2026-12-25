//! A file system that lives in memory, without anything that depends on the kernel.

#![no_std]

extern crate alloc;

mod directory;
mod file;
mod names;

use alloc::borrow::Cow;
use alloc::collections::BTreeMap;
use alloc::string::String;
use alloc::vec::Vec;
use core::fmt;

use directory::Directory;
pub use file::PAGE;
use file::Pages;

pub const ROOT: u64 = 2;
pub const MAX_NAME: usize = 255;
const FIRST_ID: u64 = 16;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Error {
    NotFound,
    NoAttribute,
    Exists,
    NotDirectory,
    IsDirectory,
    NotEmpty,
    InvalidName,
    /// A directory cannot be moved into itself.
    Loop,
    NotFile,
    NoSpace,
    NoMemory,
    TooBig,
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(match self {
            Self::NotFound => "not found",
            Self::NoAttribute => "no such extended attribute",
            Self::Exists => "name exists",
            Self::NotDirectory => "not a directory",
            Self::IsDirectory => "is a directory",
            Self::NotEmpty => "directory is not empty",
            Self::InvalidName => "invalid name",
            Self::Loop => "directory would contain itself",
            Self::NotFile => "not a regular file",
            Self::NoSpace => "file system is full",
            Self::NoMemory => "out of memory",
            Self::TooBig => "file is too big",
        })
    }
}

impl core::error::Error for Error {}

pub type Result<T> = core::result::Result<T, Error>;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Kind {
    Fifo,
    Character,
    Directory,
    Block,
    Regular,
    Symlink,
    Socket,
}

impl Kind {
    /// From the file type bits of a mode.
    pub fn from_mode(mode: u16) -> Option<Self> {
        Some(match mode >> 12 {
            1 => Self::Fifo,
            2 => Self::Character,
            4 => Self::Directory,
            6 => Self::Block,
            8 => Self::Regular,
            10 => Self::Symlink,
            12 => Self::Socket,
            _ => return None,
        })
    }

    pub fn bits(self) -> u8 {
        match self {
            Self::Fifo => 1,
            Self::Character => 2,
            Self::Directory => 4,
            Self::Block => 6,
            Self::Regular => 8,
            Self::Symlink => 10,
            Self::Socket => 12,
        }
    }
}

enum Body {
    File(Pages),
    Directory(Directory),
    Symlink(String),
    Special,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Attributes {
    pub id: u64,
    pub parent: u64,
    pub size: u64,
    /// Memory that holds the contents.
    pub allocated: u64,
    pub created: u64,
    pub modified: u64,
    pub changed: u64,
    pub accessed: u64,
    /// Names of a file, entries of a directory.
    pub links: u32,
    pub uid: u32,
    pub gid: u32,
    pub flags: u32,
    pub device: u32,
    pub mode: u16,
}

/// Values to change, everything else stays as it is.
#[derive(Default)]
pub struct Changes {
    pub mode: Option<u16>,
    pub uid: Option<u32>,
    pub gid: Option<u32>,
    pub flags: Option<u32>,
    pub created: Option<u64>,
    pub modified: Option<u64>,
    pub accessed: Option<u64>,
}

pub struct NewFile<'a> {
    /// Permissions and the file type.
    pub mode: u16,
    pub uid: u32,
    pub gid: u32,
    pub device: u32,
    pub link: Option<&'a str>,
}

pub struct Entry<'a> {
    pub name: &'a str,
    pub id: u64,
    pub kind: Kind,
    /// Where reading continues after this entry.
    pub position: u64,
}

struct Node {
    attributes: Attributes,
    body: Body,
    xattrs: BTreeMap<String, Vec<u8>>,
}

impl Node {
    fn directory(&self) -> Result<&Directory> {
        match &self.body {
            Body::Directory(directory) => Ok(directory),
            _ => Err(Error::NotDirectory),
        }
    }

    fn directory_mut(&mut self) -> Result<&mut Directory> {
        match &mut self.body {
            Body::Directory(directory) => Ok(directory),
            _ => Err(Error::NotDirectory),
        }
    }

    fn is_directory(&self) -> bool {
        matches!(self.body, Body::Directory(_))
    }

    fn touch(&mut self, now: u64) {
        self.attributes.modified = now;
        self.attributes.changed = now;
    }

    /// Pages that count against the limit, every node costs at least one.
    fn cost(&self) -> u64 {
        let xattrs: usize = self.xattrs.values().map(Vec::len).sum();
        let pages = match &self.body {
            Body::File(pages) => pages.count(),
            _ => 0,
        };
        1 + pages + (xattrs as u64).div_ceil(PAGE as u64)
    }
}

pub struct Tmpfs {
    nodes: BTreeMap<u64, Node>,
    next: u64,
    used: u64,
    limit: u64,
    most: u64,
    ignore_case: bool,
}

/// What a file system may hold and how it compares names.
#[derive(Clone, Copy)]
pub struct Options {
    /// Pages of contents, names and attributes.
    pub pages: u64,
    pub nodes: u64,
    pub ignore_case: bool,
}

fn check_name(name: &str) -> Result<()> {
    let bad = matches!(name, "" | "." | "..") || name.contains(['/', '\0']);
    if bad || name.len() > MAX_NAME {
        return Err(Error::InvalidName);
    }
    Ok(())
}

impl Tmpfs {
    /// An empty file system. `root` is the root directory.
    pub fn new(options: Options, root: &NewFile<'_>, now: u64) -> Self {
        let mut fs = Self {
            nodes: BTreeMap::new(),
            next: FIRST_ID,
            used: 1,
            limit: options.pages,
            most: options.nodes,
            ignore_case: options.ignore_case,
        };
        let body = Body::Directory(Directory::default());
        fs.nodes.insert(ROOT, new_node(ROOT, ROOT, root, body, now));
        fs
    }

    /// Pages that may be used.
    pub fn limit(&self) -> u64 {
        self.limit
    }

    pub fn set_limit(&mut self, limit: u64) -> Result<()> {
        if limit < self.used {
            return Err(Error::NoSpace);
        }
        self.limit = limit;
        Ok(())
    }

    pub fn used(&self) -> u64 {
        self.used
    }

    fn key<'a>(&self, name: &'a str) -> Cow<'a, str> {
        names::key(name, self.ignore_case)
    }

    fn find(&self, directory: u64, name: &str) -> Result<Option<u64>> {
        Ok(self.node(directory)?.directory()?.get(&self.key(name)))
    }

    /// Files and directories that may exist.
    pub fn most(&self) -> u64 {
        self.most
    }

    /// Files and directories.
    pub fn count(&self) -> u64 {
        self.nodes.len() as u64
    }

    fn node(&self, id: u64) -> Result<&Node> {
        self.nodes.get(&id).ok_or(Error::NotFound)
    }

    fn node_mut(&mut self, id: u64) -> Result<&mut Node> {
        self.nodes.get_mut(&id).ok_or(Error::NotFound)
    }

    fn check_space(&self, pages: u64) -> Result<()> {
        if pages > self.limit.saturating_sub(self.used) {
            return Err(Error::NoSpace);
        }
        Ok(())
    }

    pub fn attributes(&self, id: u64) -> Result<Attributes> {
        let node = self.node(id)?;
        let mut attributes = node.attributes;
        match &node.body {
            Body::File(pages) => {
                attributes.size = pages.size();
                attributes.allocated = pages.count() * PAGE as u64;
            }
            Body::Directory(directory) => attributes.links = directory.len(),
            Body::Symlink(target) => attributes.size = target.len() as u64,
            Body::Special => {}
        }
        Ok(attributes)
    }

    pub fn set_attributes(&mut self, id: u64, new: &Changes, now: u64) -> Result<()> {
        let attributes = &mut self.node_mut(id)?.attributes;
        if let Some(mode) = new.mode {
            attributes.mode = attributes.mode & 0xf000 | mode & 0xfff;
        }
        attributes.uid = new.uid.unwrap_or(attributes.uid);
        attributes.gid = new.gid.unwrap_or(attributes.gid);
        attributes.flags = new.flags.unwrap_or(attributes.flags);
        attributes.created = new.created.unwrap_or(attributes.created);
        attributes.modified = new.modified.unwrap_or(attributes.modified);
        attributes.accessed = new.accessed.unwrap_or(attributes.accessed);
        attributes.changed = now;
        Ok(())
    }

    pub fn lookup(&self, directory: u64, name: &str) -> Result<u64> {
        self.find(directory, name)?.ok_or(Error::NotFound)
    }

    /// Entries from a position on, zero is the start. Changes do not move other entries.
    pub fn read_dir(&self, id: u64, position: u64) -> Result<impl Iterator<Item = Entry<'_>>> {
        let directory = self.node(id)?.directory()?;
        Ok(directory.iter(position).filter_map(|(at, name, id)| {
            let kind = Kind::from_mode(self.node(id).ok()?.attributes.mode)?;
            Some(Entry {
                name,
                id,
                kind,
                position: at + 1,
            })
        }))
    }

    pub fn create(
        &mut self,
        directory: u64,
        name: &str,
        file: &NewFile<'_>,
        now: u64,
    ) -> Result<u64> {
        check_name(name)?;
        let kind = Kind::from_mode(file.mode).ok_or(Error::InvalidName)?;
        if self.find(directory, name)?.is_some() {
            return Err(Error::Exists);
        }
        self.check_space(1)?;
        if self.count() >= self.most {
            return Err(Error::NoSpace);
        }
        let body = match (kind, file.link) {
            (Kind::Symlink, Some(target)) => Body::Symlink(target.into()),
            (Kind::Symlink, None) | (_, Some(_)) => return Err(Error::InvalidName),
            (Kind::Directory, None) => Body::Directory(Directory::default()),
            (Kind::Regular, None) => Body::File(Pages::default()),
            _ => Body::Special,
        };
        let id = self.next;
        self.next += 1;
        self.used += 1;
        self.nodes
            .insert(id, new_node(id, directory, file, body, now));
        self.enter(directory, name, id, now)?;
        Ok(id)
    }

    fn enter(&mut self, directory: u64, name: &str, id: u64, now: u64) -> Result<()> {
        let key = self.key(name);
        let node = self.node_mut(directory)?;
        node.directory_mut()?.insert(&key, name, id);
        node.touch(now);
        Ok(())
    }

    fn leave(&mut self, directory: u64, name: &str, now: u64) -> Result<()> {
        let key = self.key(name);
        let node = self.node_mut(directory)?;
        node.directory_mut()?.remove(&key);
        node.touch(now);
        Ok(())
    }

    pub fn link(&mut self, id: u64, directory: u64, name: &str, now: u64) -> Result<()> {
        check_name(name)?;
        if self.node(id)?.is_directory() {
            return Err(Error::IsDirectory);
        }
        if self.find(directory, name)?.is_some() {
            return Err(Error::Exists);
        }
        self.enter(directory, name, id, now)?;
        let attributes = &mut self.node_mut(id)?.attributes;
        attributes.links += 1;
        attributes.changed = now;
        Ok(())
    }

    /// Takes a name away from a node that is no longer in any directory under it. A file without
    /// names stays until `reclaim`, because it can still be open.
    fn drop_name(&mut self, id: u64, now: u64) -> Result<()> {
        let node = self.node_mut(id)?;
        if node.is_directory() {
            self.used -= node.cost();
            self.nodes.remove(&id);
            return Ok(());
        }
        node.attributes.links = node.attributes.links.saturating_sub(1);
        node.attributes.changed = now;
        Ok(())
    }

    pub fn remove(&mut self, directory: u64, name: &str, now: u64) -> Result<()> {
        let id = self.lookup(directory, name)?;
        let node = self.node(id)?;
        if node.directory().is_ok_and(|directory| directory.len() > 0) {
            return Err(Error::NotEmpty);
        }
        self.leave(directory, name, now)?;
        self.drop_name(id, now)
    }

    /// Frees a file that has no names.
    pub fn reclaim(&mut self, id: u64) -> Result<()> {
        let node = self.node(id)?;
        if !node.is_directory() && node.attributes.links == 0 {
            self.used -= node.cost();
            self.nodes.remove(&id);
        }
        Ok(())
    }

    /// Moves a name and takes the place of one that is already there.
    pub fn rename(
        &mut self,
        (from, name): (u64, &str),
        (to, new_name): (u64, &str),
        now: u64,
    ) -> Result<()> {
        check_name(new_name)?;
        let id = self.lookup(from, name)?;
        let is_directory = self.node(id)?.is_directory();
        let same = from == to && self.key(name) == self.key(new_name);
        let old = self.find(to, new_name)?.filter(|_| !same);
        if old == Some(id) {
            // Two names of one file both stay.
            return Ok(());
        }
        if is_directory {
            let mut above = to;
            while above != ROOT {
                if above == id {
                    return Err(Error::Loop);
                }
                above = self.node(above)?.attributes.parent;
            }
        }
        if let Some(old) = old {
            match (is_directory, self.node(old)?.directory()) {
                (true, Err(_)) => return Err(Error::NotDirectory),
                (false, Ok(_)) => return Err(Error::IsDirectory),
                (true, Ok(directory)) if directory.len() > 0 => return Err(Error::NotEmpty),
                _ => {}
            }
            self.leave(to, new_name, now)?;
            self.drop_name(old, now)?;
        }
        self.leave(from, name, now)?;
        self.enter(to, new_name, id, now)?;
        let attributes = &mut self.node_mut(id)?.attributes;
        attributes.parent = to;
        attributes.changed = now;
        Ok(())
    }

    pub fn read_link(&self, id: u64) -> Result<&str> {
        match &self.node(id)?.body {
            Body::Symlink(target) => Ok(target),
            _ => Err(Error::NotFile),
        }
    }

    /// Returns how much was read, which is less than asked for at the end of the file.
    pub fn read(&self, id: u64, offset: u64, buf: &mut [u8]) -> Result<usize> {
        match &self.node(id)?.body {
            Body::File(pages) => Ok(pages.read(offset, buf)),
            _ => Err(Error::NotFile),
        }
    }

    fn pages_mut(&mut self, id: u64) -> Result<&mut Pages> {
        match &mut self.node_mut(id)?.body {
            Body::File(pages) => Ok(pages),
            _ => Err(Error::NotFile),
        }
    }

    pub fn write(&mut self, id: u64, offset: u64, data: &[u8], now: u64) -> Result<()> {
        let pages = self.pages_mut(id)?;
        let more = pages.missing(offset, data.len() as u64)?;
        self.check_space(more)?;
        let pages = self.pages_mut(id)?;
        let before = pages.count();
        let result = pages.write(offset, data);
        self.used += pages.count() - before;
        result?;
        self.node_mut(id)?.touch(now);
        Ok(())
    }

    pub fn resize(&mut self, id: u64, size: u64, now: u64) -> Result<()> {
        let pages = self.pages_mut(id)?;
        let before = pages.count();
        pages.resize(size)?;
        self.used -= before - pages.count();
        self.node_mut(id)?.touch(now);
        Ok(())
    }

    pub fn xattr(&self, id: u64, name: &str) -> Result<&[u8]> {
        let data = self.node(id)?.xattrs.get(name);
        data.map(Vec::as_slice).ok_or(Error::NoAttribute)
    }

    pub fn xattrs(&self, id: u64) -> Result<impl Iterator<Item = &str>> {
        Ok(self.node(id)?.xattrs.keys().map(String::as_str))
    }

    pub fn set_xattr(&mut self, id: u64, name: &str, data: &[u8], now: u64) -> Result<()> {
        if name.is_empty() || name.len() > MAX_NAME || name.contains('\0') {
            return Err(Error::InvalidName);
        }
        self.check_space((data.len() as u64).div_ceil(PAGE as u64))?;
        let mut copy = Vec::new();
        copy.try_reserve_exact(data.len())
            .map_err(|_| Error::NoMemory)?;
        copy.extend_from_slice(data);
        let node = self.node_mut(id)?;
        let before = node.cost();
        node.xattrs.insert(name.into(), copy);
        node.attributes.changed = now;
        let after = node.cost();
        self.used = self.used - before + after;
        Ok(())
    }

    pub fn remove_xattr(&mut self, id: u64, name: &str, now: u64) -> Result<()> {
        let node = self.node_mut(id)?;
        let before = node.cost();
        node.xattrs.remove(name).ok_or(Error::NoAttribute)?;
        node.attributes.changed = now;
        let after = node.cost();
        self.used = self.used - before + after;
        Ok(())
    }
}

fn new_node(id: u64, parent: u64, file: &NewFile<'_>, body: Body, now: u64) -> Node {
    Node {
        attributes: Attributes {
            id,
            parent,
            size: 0,
            allocated: 0,
            created: now,
            modified: now,
            changed: now,
            accessed: now,
            links: 1,
            uid: file.uid,
            gid: file.gid,
            flags: 0,
            device: file.device,
            mode: file.mode,
        },
        body,
        xattrs: BTreeMap::new(),
    }
}
