//! The on-screen keyboard's own memory: Greek letters where they are needed,
//! the emoji (Unicode's list, by kind), capitals after a full stop.

use crate::controller::{shared, State};
use crate::{AppWindow, EmojiRow, Kbd};
use slint::{ComponentHandle, ModelRc, SharedString, VecModel};
use std::cell::Cell;

/// One line for each kind, in the order of the keyboard's bar
const EMOJI: &str = include_str!("emoji.txt");
const RECENT: &str = "emoji_recent";
const RECENT_MOST: usize = 40;

thread_local! {
    static KIND: Cell<(i32, i32)> = const { Cell::new((1, 8)) };
    /// A full stop, then a space: the next letter is a capital
    static STOP: Cell<bool> = const { Cell::new(false) };
}

pub fn kind(i: i32) -> Vec<&'static str> {
    usize::try_from(i - 1).ok().and_then(|i| EMOJI.lines().nth(i)).map(|l| l.split(' ').collect()).unwrap_or_default()
}

/// The last used, newest first
fn add_recent(list: &str, e: &str) -> String {
    let mut v = vec![e];
    v.extend(list.split(' ').filter(|x| !x.is_empty() && *x != e));
    v.truncate(RECENT_MOST);
    v.join(" ")
}

/// Every row full: empty cells at the end keep the columns in line
fn rows(list: &[&str], cols: usize) -> Vec<Vec<SharedString>> {
    let cols = cols.max(1);
    list.chunks(cols)
        .map(|c| (0..cols).map(|i| c.get(i).copied().unwrap_or("").into()).collect())
        .collect()
}

fn show(ui: &AppWindow, k: i32, cols: i32) {
    KIND.with(|c| c.set((k, cols)));
    let recent = shared().and_then(|st| st.try_borrow().ok().and_then(|s| s.store.data.prefs.get(RECENT).cloned())).unwrap_or_default();
    let list: Vec<&str> = if k == 0 { recent.split(' ').filter(|x| !x.is_empty()).collect() } else { kind(k) };
    let v: Vec<EmojiRow> = rows(&list, cols.max(1) as usize).into_iter().map(|r| EmojiRow { cells: ModelRc::new(VecModel::from(r)) }).collect();
    ui.global::<Kbd>().set_emoji(ModelRc::new(VecModel::from(v)));
}

/// What the capital after a sentence needs to know of each key
fn after(stop: bool, key: &str, greek: bool) -> (bool, bool) {
    match key {
        "." | "!" | "?" | "\u{2026}" => (true, false),
        ";" if greek => (true, false),
        " " => (stop, stop),
        _ => (false, false),
    }
}

pub fn typed(ui: &AppWindow, key: &str) {
    let k = ui.global::<Kbd>();
    let (stop, capital) = after(STOP.with(|s| s.get()), key, k.get_greek() && k.get_greek_on());
    STOP.with(|s| s.set(stop));
    if capital && k.get_auto_caps() && !k.get_symbols() {
        k.set_shift(true);
    }
}

/// Greek is there by itself with a Greek or Cypriot SIM, or a phone set to
/// those countries, until Settings > Keyboard says otherwise
pub fn by_country(ui: &AppWindow, st: &State) {
    let p = &st.store.data.prefs;
    if !p.contains_key("p_kbd_greek") {
        let greek = matches!(crate::dial::home(), Some(("GR" | "CY", _)));
        let k = ui.global::<Kbd>();
        if k.get_greek_on() != greek {
            k.set_greek_on(greek);
        }
    }
}

fn remember(k: &str, v: String) {
    let Some(st) = shared() else { return };
    let Ok(mut s) = st.try_borrow_mut() else { return };
    s.store.data.prefs.insert(k.into(), v);
    s.store.save();
}

pub fn wire(ui: &AppWindow) {
    let k = ui.global::<Kbd>();
    let w = ui.as_weak();
    k.on_emoji_show(move |k, cols| {
        if let Some(ui) = w.upgrade() {
            show(&ui, k, cols);
        }
    });
    let w = ui.as_weak();
    k.on_emoji_pick(move |e| {
        let Some(ui) = w.upgrade() else { return };
        ui.global::<Kbd>().invoke_key(e.clone());
        let old = shared().and_then(|st| st.try_borrow().ok().and_then(|s| s.store.data.prefs.get(RECENT).cloned())).unwrap_or_default();
        remember(RECENT, add_recent(&old, &e));
    });
    k.on_set_greek(|on| remember("p_kbd_greek_now", (on as i32).to_string()));
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn eight_kinds_of_emoji() {
        assert_eq!(EMOJI.lines().count(), 8);
        assert!((1..=8).all(|k| kind(k).len() > 80), "a kind is short");
        assert_eq!(kind(1)[0], "\u{1f600}");
        assert!(kind(8).contains(&"\u{1f1ec}\u{1f1f7}"), "no Greek flag");
        assert!(kind(0).is_empty() && kind(9).is_empty() && kind(-3).is_empty());
    }

    #[test]
    fn rows_keep_their_columns() {
        let r = rows(&["a", "b", "c", "d", "e"], 3);
        assert_eq!(r, vec![vec!["a", "b", "c"], vec!["d", "e", ""]]);
        assert!(rows(&[], 8).is_empty());
    }

    #[test]
    fn last_used_first_and_once() {
        assert_eq!(add_recent("", "x"), "x");
        assert_eq!(add_recent("a b c", "b"), "b a c");
        let long: String = (0..60).map(|i| format!("{i} ")).collect();
        assert_eq!(add_recent(&long, "new").split(' ').count(), RECENT_MOST);
    }

    #[test]
    fn capital_after_a_sentence() {
        let run = |keys: &[&str], greek| {
            let mut s = (false, false);
            for k in keys {
                s = after(s.0, k, greek);
            }
            s.1
        };
        assert!(run(&["a", ".", " "], false));
        assert!(run(&["a", "?", " ", " "], false));
        assert!(!run(&["a", " "], false));
        assert!(!run(&["3", ".", "5", " "], false));
        assert!(run(&["α", ";", " "], true), "the Greek question mark");
        assert!(!run(&["a", ";", " "], false));
    }
}
