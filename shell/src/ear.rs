//! The phone at the ear during a call: the proximity sensor turns the screen
//! off, and with it the touches of a cheek, until the phone comes away. Read
//! only during a call through the earpiece.

use slint::ComponentHandle;
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, AtomicU32, Ordering::Relaxed};
use std::time::Duration;

/// Which call is watched (0 none): the watcher of an older one stops
static WATCHED: AtomicU32 = AtomicU32::new(0);
static TURN: AtomicU32 = AtomicU32::new(0);
/// Loudspeaker on: the phone is not at the ear
static ALOUD: AtomicBool = AtomicBool::new(false);
/// The screen is off because of the ear
static DARK: AtomicBool = AtomicBool::new(false);
/// The power key brought the screen back: until the phone comes away
static GIVEN_BACK: AtomicBool = AtomicBool::new(false);

/// How much light comes back: (near from, away from). Sensors differ, only
/// the known ones are used
fn limits(name: &str) -> Option<(i32, i32)> {
    match name.trim() {
        // Samsung's own numbers for the Galaxy J5 (2017)
        "tmd3725" => Some((55, 40)),
        _ => None,
    }
}

fn sensor() -> Option<(PathBuf, (i32, i32))> {
    std::fs::read_dir("/sys/bus/iio/devices").ok()?.flatten().map(|e| e.path()).find_map(|p| {
        let l = limits(&std::fs::read_to_string(p.join("name")).ok()?)?;
        Some((p.join("in_proximity_raw"), l))
    })
}

fn near(was: bool, raw: i32, (close, away): (i32, i32)) -> bool {
    if was { raw > away } else { raw >= close }
}

/// The call is on (or being placed)
pub fn begin(speaker: bool) {
    ALOUD.store(speaker, Relaxed);
    let turn = TURN.fetch_add(1, Relaxed) + 1;
    WATCHED.store(turn, Relaxed);
    GIVEN_BACK.store(false, Relaxed);
    std::thread::spawn(move || {
        let Some((file, l)) = sensor() else { return };
        let mut is = false;
        while WATCHED.load(Relaxed) == turn {
            let read = if ALOUD.load(Relaxed) { None } else { std::fs::read_to_string(&file).ok().and_then(|v| v.trim().parse().ok()) };
            // no reading: never leave the screen off
            is = read.is_some_and(|raw| near(is, raw, l));
            if !is {
                GIVEN_BACK.store(false, Relaxed);
            }
            show(is && !GIVEN_BACK.load(Relaxed));
            std::thread::sleep(Duration::from_millis(250));
        }
    });
}

pub fn aloud(speaker: bool) {
    ALOUD.store(speaker, Relaxed);
}

pub fn end() {
    WATCHED.store(0, Relaxed);
    GIVEN_BACK.store(false, Relaxed);
    show(false);
    crate::keys::touch_activity();
}

/// The power key: true if it gave back a screen the ear had turned off
pub fn give_back() -> bool {
    if !DARK.load(Relaxed) {
        return false;
    }
    GIVEN_BACK.store(true, Relaxed);
    show(false);
    true
}

fn show(dark: bool) {
    if DARK.swap(dark, Relaxed) == dark {
        return;
    }
    let _ = slint::invoke_from_event_loop(|| {
        let (Some(ui), Some(st)) = (crate::controller::ui_handle(), crate::controller::shared()) else { return };
        // how it is now, not when it was asked
        let dark = DARK.load(Relaxed);
        ui.global::<crate::Phone>().set_at_ear(dark);
        // with the power key off the screen stays off
        if st.try_borrow().is_ok_and(|s| s.live && !s.screen_off) {
            crate::system::set_screen(!dark);
        }
    });
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn near_and_away_do_not_flicker() {
        let l = limits("tmd3725\n").unwrap();
        let mut is = false;
        let seen: Vec<bool> = [0, 54, 55, 50, 41, 40, 50, 255]
            .iter()
            .map(|r| {
                is = near(is, *r, l);
                is
            })
            .collect();
        assert_eq!(seen, [false, false, true, true, true, false, false, true]);
        assert!(limits("lsm6ds3_accel").is_none());
    }
}
