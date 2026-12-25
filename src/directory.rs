use alloc::collections::BTreeMap;
use alloc::string::String;

/// Names with a position each, which never changes while the name exists. They are found by a key
/// that all spellings of a name share.
#[derive(Default)]
pub struct Directory {
    keys: BTreeMap<String, u64>,
    entries: BTreeMap<u64, (String, u64)>,
    next: u64,
}

impl Directory {
    pub fn len(&self) -> u32 {
        self.keys.len() as u32
    }

    pub fn get(&self, key: &str) -> Option<u64> {
        let position = self.keys.get(key)?;
        self.entries.get(position).map(|(_, id)| *id)
    }

    pub fn insert(&mut self, key: &str, name: &str, id: u64) {
        self.keys.insert(key.into(), self.next);
        self.entries.insert(self.next, (name.into(), id));
        self.next += 1;
    }

    pub fn remove(&mut self, key: &str) {
        if let Some(position) = self.keys.remove(key) {
            self.entries.remove(&position);
        }
    }

    pub fn iter(&self, position: u64) -> impl Iterator<Item = (u64, &str, u64)> {
        let entries = self.entries.range(position..);
        entries.map(|(at, (name, id))| (*at, name.as_str(), *id))
    }
}
