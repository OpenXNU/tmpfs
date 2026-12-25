use std::collections::BTreeMap;

use tmpfs::{Changes, Error, Kind, NewFile, Options, PAGE, ROOT, Tmpfs};

fn file(mode: u16) -> NewFile<'static> {
    NewFile {
        mode,
        uid: 1,
        gid: 2,
        device: 0,
        link: None,
    }
}

fn new(limit: u64) -> Tmpfs {
    let options = Options {
        pages: limit,
        nodes: 500,
        ignore_case: true,
    };
    Tmpfs::new(options, &file(0o40755), 1)
}

fn names(fs: &Tmpfs, id: u64) -> Vec<String> {
    let entries = fs.read_dir(id, 0).unwrap();
    entries.map(|entry| entry.name.to_owned()).collect()
}

struct Random(u64);

impl Random {
    fn next(&mut self, limit: usize) -> usize {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        (self.0 >> 20) as usize % limit
    }
}

#[test]
fn names_follow_the_rules() {
    let mut fs = new(100);
    let dir = fs.create(ROOT, "dir", &file(0o40755), 2).unwrap();
    let inner = fs.create(dir, "inner", &file(0o40755), 2).unwrap();
    let a = fs.create(ROOT, "a", &file(0o100_644), 2).unwrap();
    let b = fs.create(dir, "b", &file(0o100_644), 2).unwrap();
    assert_eq!(
        fs.create(ROOT, "a", &file(0o100_644), 2),
        Err(Error::Exists)
    );
    for name in ["", ".", "..", "x/y", &"n".repeat(256)] {
        let result = fs.create(ROOT, name, &file(0o100_644), 2);
        assert_eq!(result, Err(Error::InvalidName));
    }
    assert_eq!(fs.remove(ROOT, "dir", 3), Err(Error::NotEmpty));
    assert_eq!(
        fs.rename((ROOT, "dir"), (inner, "loop"), 3),
        Err(Error::Loop)
    );
    assert_eq!(fs.rename((ROOT, "dir"), (dir, "me"), 3), Err(Error::Loop));
    assert_eq!(
        fs.rename((ROOT, "a"), (dir, "inner"), 3),
        Err(Error::IsDirectory)
    );
    assert_eq!(
        fs.rename((dir, "inner"), (ROOT, "a"), 3),
        Err(Error::NotDirectory)
    );
    fs.link(a, dir, "link", 3).unwrap();
    assert_eq!(fs.attributes(a).unwrap().links, 2);
    fs.rename((ROOT, "a"), (dir, "link"), 4).unwrap();
    assert_eq!(names(&fs, ROOT), ["dir", "a"]);
    fs.rename((ROOT, "a"), (dir, "b"), 4).unwrap();
    assert_eq!(names(&fs, dir), ["inner", "link", "b"]);
    assert_eq!(fs.lookup(dir, "b"), Ok(a));
    assert_eq!(fs.attributes(b).unwrap().links, 0);
    fs.reclaim(b).unwrap();
    assert_eq!(fs.attributes(b), Err(Error::NotFound));
    fs.reclaim(a).unwrap();
    assert_eq!(fs.attributes(a).unwrap().links, 2);
    assert_eq!(fs.attributes(dir).unwrap().links, 3);
    assert_eq!(fs.count(), 4);
    assert_eq!(fs.used(), 4);
}

#[test]
fn case_can_change() {
    let mut fs = new(100);
    let a = fs.create(ROOT, "Name", &file(0o100_644), 1).unwrap();
    assert_eq!(fs.lookup(ROOT, "nAME"), Ok(a));
    let again = fs.create(ROOT, "NAME", &file(0o100_644), 1);
    assert_eq!(again, Err(Error::Exists));
    fs.rename((ROOT, "name"), (ROOT, "NAME"), 2).unwrap();
    assert_eq!(names(&fs, ROOT), ["NAME"]);
    assert_eq!(fs.attributes(a).unwrap().links, 1);
    fs.remove(ROOT, "name", 3).unwrap();
    assert_eq!(names(&fs, ROOT).len(), 0);
}

#[test]
fn stops_at_the_file_limit() {
    let mut fs = new(10_000);
    let made = (0..).take_while(|index| {
        let name = format!("{index}");
        fs.create(ROOT, &name, &file(0o100_644), 1).is_ok()
    });
    assert_eq!(made.count(), 499);
}

#[test]
fn reading_a_directory_survives_changes() {
    let mut fs = new(1000);
    for index in 0..100 {
        fs.create(ROOT, &format!("{index}"), &file(0o100_600), 1)
            .unwrap();
    }
    let (mut position, mut seen) = (0, 0);
    loop {
        let entry = fs.read_dir(ROOT, position).unwrap().next();
        let Some(entry) = entry.map(|entry| (entry.name.to_owned(), entry.position)) else {
            break;
        };
        fs.remove(ROOT, &entry.0, 2).unwrap();
        position = entry.1;
        seen += 1;
    }
    assert_eq!((seen, names(&fs, ROOT).len()), (100, 0));
}

#[test]
fn attributes_and_links_are_kept() {
    let mut fs = new(10);
    let link = NewFile {
        link: Some("some/where"),
        ..file(0o120_755)
    };
    let id = fs.create(ROOT, "link", &link, 5).unwrap();
    assert_eq!(fs.read_link(id), Ok("some/where"));
    assert_eq!(fs.attributes(id).unwrap().size, 10);
    assert_eq!(
        fs.read_dir(ROOT, 0).unwrap().next().unwrap().kind,
        Kind::Symlink
    );
    let changes = Changes {
        mode: Some(0o600),
        uid: Some(7),
        modified: Some(9),
        ..Changes::default()
    };
    fs.set_attributes(id, &changes, 11).unwrap();
    let new = fs.attributes(id).unwrap();
    assert_eq!((new.mode, new.uid, new.gid), (0o120_600, 7, 2));
    assert_eq!((new.created, new.modified, new.changed), (5, 9, 11));

    fs.set_xattr(id, "one", &[1; 5000], 12).unwrap();
    assert_eq!(fs.used(), 4);
    fs.set_xattr(id, "one", b"short", 12).unwrap();
    fs.set_xattr(id, "two", b"", 12).unwrap();
    assert_eq!(fs.xattr(id, "one"), Ok(&b"short"[..]));
    assert_eq!(fs.xattrs(id).unwrap().collect::<Vec<_>>(), ["one", "two"]);
    fs.remove_xattr(id, "one", 13).unwrap();
    assert_eq!(fs.remove_xattr(id, "one", 13), Err(Error::NoAttribute));
    assert_eq!(fs.used(), 2);
}

#[test]
fn stops_at_the_limit() {
    let mut fs = new(10);
    let id = fs.create(ROOT, "file", &file(0o100_644), 1).unwrap();
    assert_eq!(fs.write(id, 0, &[1; 8 * PAGE + 1], 1), Err(Error::NoSpace));
    assert_eq!(fs.attributes(id).unwrap().size, 0);
    fs.write(id, 0, &[1; 8 * PAGE], 1).unwrap();
    assert_eq!(
        fs.create(ROOT, "x", &file(0o100_644), 1),
        Err(Error::NoSpace)
    );
    fs.write(id, 5, &[2; PAGE], 1).unwrap();
    fs.resize(id, 1 << 40, 1).unwrap();
    assert_eq!(fs.used(), 10);
    assert_eq!(fs.write(id, u64::MAX, &[1; 2], 1), Err(Error::TooBig));
    assert_eq!(fs.resize(id, u64::MAX, 1), Err(Error::TooBig));
    fs.resize(id, 1, 1).unwrap();
    assert_eq!(fs.used(), 3);
    assert_eq!(fs.set_limit(2), Err(Error::NoSpace));
    fs.remove(ROOT, "file", 1).unwrap();
    assert_eq!(fs.used(), 3);
    fs.reclaim(id).unwrap();
    assert_eq!(fs.used(), 1);
}

#[test]
fn contents_match_a_model() {
    let mut random = Random(77);
    let mut fs = new(100_000);
    let mut model: BTreeMap<u64, Vec<u8>> = BTreeMap::new();
    for index in 0..8 {
        let id = fs.create(ROOT, &format!("{index}"), &file(0o100_644), 1);
        model.insert(id.unwrap(), Vec::new());
    }
    let ids: Vec<u64> = model.keys().copied().collect();
    for _ in 0..20_000 {
        let id = ids[random.next(ids.len())];
        let data = model.get_mut(&id).unwrap();
        let offset = random.next(100_000);
        match random.next(8) {
            0 => {
                fs.resize(id, offset as u64, 1).unwrap();
                data.resize(offset, 0);
            }
            1..=4 => {
                let part = vec![random.next(255) as u8 + 1; random.next(12_000)];
                fs.write(id, offset as u64, &part, 1).unwrap();
                if !part.is_empty() {
                    data.resize(data.len().max(offset + part.len()), 0);
                    data[offset..offset + part.len()].copy_from_slice(&part);
                }
            }
            _ => {
                let mut buf = vec![0xee; random.next(20_000)];
                let len = fs.read(id, offset as u64, &mut buf).unwrap();
                let end = data.len().min(offset + buf.len());
                assert_eq!(&buf[..len], data.get(offset..end).unwrap_or_default());
            }
        }
    }
    let mut used = 1 + ids.len() as u64;
    for (id, data) in &model {
        let new = fs.attributes(*id).unwrap();
        assert_eq!(new.size, data.len() as u64);
        used += new.allocated / PAGE as u64;
    }
    assert_eq!(fs.used(), used);
}
