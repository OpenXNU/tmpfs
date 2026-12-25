use alloc::borrow::Cow;
use alloc::string::String;
use alloc::vec::Vec;

use unicode_normalization::char::{canonical_combining_class, decompose_canonical};

fn fold_case(letter: char) -> impl Iterator<Item = char> {
    let (fixed, letter) = match letter {
        '\u{131}' | '\u{13a0}'..='\u{13f5}' => (Some(letter), None),
        '\u{13f8}'..='\u{13fd}' => (char::from_u32(letter as u32 - 8), None),
        '\u{ab70}'..='\u{abbf}' => (char::from_u32(letter as u32 - 0x97d0), None),
        '\u{1e9e}' => (None, Some('\u{df}')),
        _ => (None, Some(letter)),
    };
    let folded = letter.into_iter().flat_map(char::to_uppercase);
    fixed.into_iter().chain(folded.flat_map(char::to_lowercase))
}

/// Splits letters and marks, and sorts the marks without the large buffers of a library sort.
fn decompose(letters: impl Iterator<Item = char>) -> Vec<char> {
    let mut parts = Vec::new();
    letters.for_each(|letter| decompose_canonical(letter, |part| parts.push(part)));
    let class = |letter: Option<&char>| letter.map_or(0, |c| canonical_combining_class(*c));
    for end in 1..parts.len() {
        let mark = class(parts.get(end));
        let mut at = end;
        while mark != 0 && at > 0 && class(parts.get(at - 1)) > mark {
            parts.swap(at - 1, at);
            at -= 1;
        }
    }
    parts
}

/// The same for all spellings of a name.
pub fn key(name: &str, ignore_case: bool) -> Cow<'_, str> {
    if name.is_ascii() {
        if ignore_case && name.bytes().any(|byte| byte.is_ascii_uppercase()) {
            return name.to_ascii_lowercase().into();
        }
        return name.into();
    }
    let mut letters = decompose(name.chars());
    if ignore_case {
        letters = decompose(letters.into_iter().flat_map(fold_case));
    }
    letters.into_iter().collect::<String>().into()
}

#[cfg(test)]
mod tests {
    use super::key;

    #[test]
    fn spellings_are_equal() {
        for (left, right) in [("Ab", "aB"), ("\u{e9}", "E\u{301}"), ("Straße", "STRASSE")] {
            assert_eq!(key(left, true), key(right, true));
            assert_ne!(key(left, false), key(right, false));
        }
        assert_eq!(key("\u{e9}", false), key("e\u{301}", false));
        assert_eq!(key("a\u{301}\u{323}", false), key("a\u{323}\u{301}", false));
    }
}
