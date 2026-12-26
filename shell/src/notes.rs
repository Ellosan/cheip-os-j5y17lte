//! A note is never lost: what is typed waits here, and a second after the last
//! key it is on the card. Home, a call, an app closed for memory or an empty
//! battery find it written.

use crate::controller::{push_notes, shared, ui_handle};
use crate::store::Store;
use std::cell::{Cell, RefCell};

struct Typed {
    id: i32,
    title: String,
    body: String,
}

thread_local! {
    static TYPED: RefCell<Option<Typed>> = const { RefCell::new(None) };
    // the id a new note got the first time it was written
    static NEW: Cell<Option<i32>> = const { Cell::new(None) };
    static LATER: RefCell<Option<slint::Timer>> = const { RefCell::new(None) };
}

/// A key in the editor. `id`: -1 for a new note
pub fn typing(id: i32, title: &str, body: &str) {
    TYPED.with(|t| *t.borrow_mut() = Some(Typed { id, title: title.into(), body: body.into() }));
    let t = slint::Timer::default();
    t.start(slint::TimerMode::SingleShot, std::time::Duration::from_secs(1), later);
    LATER.with(|l| *l.borrow_mut() = Some(t));
}

fn later() {
    let (Some(ui), Some(st)) = (ui_handle(), shared()) else { return };
    let Ok(mut s) = st.try_borrow_mut() else { return };
    write(&mut s.store);
    push_notes(&ui, &s);
}

/// What was typed and is not written yet, written now
pub fn write(store: &mut Store) {
    let Some(n) = TYPED.with(|t| t.borrow_mut().take()) else { return };
    let new = n.id < 0;
    let known = if new { NEW.with(|x| x.get()) } else { Some(n.id) };
    // deleted meanwhile
    if known.is_some_and(|id| store.note(id).is_none()) {
        return;
    }
    if n.title.trim().is_empty() && n.body.trim().is_empty() {
        // a new note emptied again is no note; an old one keeps its last text
        match known {
            Some(id) if new => store.remove_note(id),
            _ => return,
        }
        NEW.with(|x| x.set(None));
    } else {
        let title = if n.title.trim().is_empty() { "Untitled" } else { &n.title };
        if known.and_then(|id| store.note(id)).is_some_and(|o| o.title == title && o.body == n.body) {
            return;
        }
        let id = store.upsert_note(known.unwrap_or(-1), title, &n.body, chrono::Local::now().timestamp());
        if new {
            NEW.with(|x| x.set(Some(id)));
        }
    }
    store.save();
}

/// The editor closes
pub fn leave(store: &mut Store, id: i32, title: &str, body: &str) {
    TYPED.with(|t| *t.borrow_mut() = Some(Typed { id, title: title.into(), body: body.into() }));
    write(store);
    forget();
}

/// Another note opens, or this one is deleted
pub fn forget() {
    LATER.with(|l| *l.borrow_mut() = None);
    TYPED.with(|t| *t.borrow_mut() = None);
    NEW.with(|x| x.set(None));
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::store::Data;

    fn key(store: &mut Store, id: i32, title: &str, body: &str) {
        TYPED.with(|t| *t.borrow_mut() = Some(Typed { id, title: title.into(), body: body.into() }));
        write(store);
    }

    #[test]
    fn a_new_note_is_written_once_and_kept() {
        let mut s = Store::memory(Data::default());
        s.data.notes.clear();
        forget();
        key(&mut s, -1, "", "\u{3ba}\u{3b1}");
        key(&mut s, -1, "", "\u{3ba}\u{3b1}\u{3bb}");
        assert_eq!(s.data.notes.len(), 1);
        assert_eq!((s.data.notes[0].title.as_str(), s.data.notes[0].body.as_str()), ("Untitled", "\u{3ba}\u{3b1}\u{3bb}"));
        // left with the arrow, then a second new note
        leave(&mut s, -1, "A", "\u{3ba}\u{3b1}\u{3bb}");
        assert_eq!((s.data.notes.len(), s.data.notes[0].title.as_str()), (1, "A"));
        key(&mut s, -1, "B", "");
        assert_eq!(s.data.notes.len(), 2);
        // emptied again: gone. The first one stays
        key(&mut s, -1, "", "");
        assert_eq!(s.data.notes.len(), 1);
        forget();
    }

    #[test]
    fn deleted_stays_deleted_and_old_text_survives() {
        let mut s = Store::memory(Data::default());
        s.data.notes.clear();
        forget();
        let id = s.upsert_note(-1, "A", "text", 1);
        key(&mut s, id, "", "");
        assert_eq!(s.data.notes[0].body, "text");
        s.remove_note(id);
        key(&mut s, id, "A", "more");
        assert!(s.data.notes.is_empty());
        leave(&mut s, -1, "", "");
        assert!(s.data.notes.is_empty());
    }
}
