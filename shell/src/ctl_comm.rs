//! Telefono e Messaggi: rubrica, registro, chiamate e SMS via ModemManager.

use crate::controller::{initial, model, push_apps, push_notifs, when, CallState, Shared, State};
use crate::modem;
use crate::store::Message;
use crate::with;
use crate::*;
use chrono::{Local, Timelike};
use slint::{ComponentHandle, Model};

fn now_ts() -> i64 {
    Local::now().timestamp()
}

fn name_or_number(st: &State, number: &str) -> String {
    st.store.contact_name(number).unwrap_or_else(|| number.to_string())
}

fn number_rows(c: &crate::store::Contact) -> Vec<NumberRow> {
    c.numbers.iter().map(|n| NumberRow { number: n.number.clone().into(), label: n.label.clone().into() }).collect()
}

/// The row of a contact, on its first number
pub fn contact_row(c: &crate::store::Contact) -> ContactRow {
    contact_row_on(c, 0)
}

/// The row of a contact on its `i`th number: what a tap calls or writes to
fn contact_row_on(c: &crate::store::Contact, i: usize) -> ContactRow {
    let n = c.numbers.get(i).or(c.numbers.first());
    ContactRow {
        name: c.name.clone().into(),
        number: n.map(|n| n.number.clone()).unwrap_or_default().into(),
        label: n.map(|n| n.label.clone()).unwrap_or_default().into(),
        numbers: model(number_rows(c)),
        initial: initial(&c.name),
        favorite: c.favorite,
        section: "".into(),
        first: false,
        last: false,
    }
}

fn digits(s: &str) -> String {
    s.chars().filter(|c| c.is_ascii_digit()).collect()
}

/// The country code goes in front, unless the number already has one
fn with_prefix(ui: &AppWindow, number: &str) -> String {
    let p = ui.global::<Phone>();
    crate::dial::full(number, &p.get_prefix_cc(), &p.get_prefix())
}

/// The numbers being typed in the contact form
fn set_form(ui: &AppWindow, rows: Vec<NumberRow>) {
    ui.global::<Phone>().set_form_nums(model(rows));
}

/// Sets the group header and the rounded ends of each group
fn group<T>(rows: &mut [T], key: impl Fn(&T) -> String, mut set: impl FnMut(&mut T, String, bool, bool)) {
    let keys: Vec<String> = rows.iter().map(&key).collect();
    for (i, r) in rows.iter_mut().enumerate() {
        let first = i == 0 || keys[i - 1] != keys[i];
        let last = i + 1 == keys.len() || keys[i + 1] != keys[i];
        set(r, if first { keys[i].clone() } else { String::new() }, first, last);
    }
}

/// Favorites first, then A to Z with a letter header per group
pub fn contact_rows(st: &State) -> Vec<ContactRow> {
    let mut list: Vec<&crate::store::Contact> = st.store.data.contacts.iter().collect();
    list.sort_by(|a, b| b.favorite.cmp(&a.favorite).then(a.name.to_lowercase().cmp(&b.name.to_lowercase())));
    let mut rows: Vec<(bool, ContactRow)> = list.into_iter().map(|c| (c.favorite, contact_row(c))).collect();
    group(
        &mut rows,
        |(fav, r)| if *fav { "Favorites".to_string() } else { initial(&r.name).to_string() },
        |(_, r), section, first, last| {
            r.section = section.into();
            r.first = first;
            r.last = last;
        },
    );
    rows.into_iter().map(|(_, r)| r).collect()
}

fn day_label(ts: i64, today: chrono::NaiveDate) -> String {
    let Some(t) = chrono::DateTime::from_timestamp(ts, 0).map(|d| d.with_timezone(&Local).date_naive()) else { return String::new() };
    match (today - t).num_days() {
        0 => "Today".into(),
        1 => "Yesterday".into(),
        2..=6 => t.format("%A").to_string(),
        _ => t.format("%a, %b %-d").to_string(),
    }
}

fn call_detail(dir: &str, secs: i64) -> String {
    let len = if secs >= 60 { format!("{} min", secs / 60) } else if secs > 0 { format!("{secs} s") } else { String::new() };
    let what = match dir {
        "missed" => crate::i18n::tr("Missed"),
        "blocked" => crate::i18n::tr("Blocked"),
        "in" => crate::i18n::tr("Incoming"),
        _ => crate::i18n::tr("Outgoing"),
    };
    if len.is_empty() || dir == "missed" || dir == "blocked" { what } else { format!("{what} \u{b7} {len}") }
}

/// Letters to keypad digits (T9): "Anna" is 2662
fn t9(name: &str) -> String {
    name.to_lowercase()
        .chars()
        .map(|c| match c {
            'a'..='c' => '2',
            'd'..='f' => '3',
            'g'..='i' => '4',
            'j'..='l' => '5',
            'm'..='o' => '6',
            'p'..='s' => '7',
            't'..='v' => '8',
            'w'..='z' => '9',
            ' ' => ' ',
            _ => '1',
        })
        .collect()
}

/// Contacts for the digits on the keypad: in the number, or a word of the name in T9
pub fn dial_matches(st: &State, dial: &str) -> Vec<ContactRow> {
    let typed = digits(dial);
    if typed.is_empty() {
        return vec![];
    }
    // the row is on the number that matched (the first one for a name match)
    let mut v: Vec<ContactRow> = st
        .store
        .data
        .contacts
        .iter()
        .filter_map(|c| match c.numbers.iter().position(|n| digits(&n.number).contains(&typed)) {
            Some(i) => Some(contact_row_on(c, i)),
            None if t9(&c.name).split(' ').any(|w| w.starts_with(&typed)) => Some(contact_row(c)),
            None => None,
        })
        .collect();
    v.sort_by(|a, b| b.favorite.cmp(&a.favorite).then(a.name.to_lowercase().cmp(&b.name.to_lowercase())));
    v
}

pub fn push_phone(ui: &AppWindow, st: &State) {
    let now = Local::now().naive_local();
    let p = ui.global::<Phone>();
    p.set_modem_ok(st.modem_ok);
    p.set_contacts(model(contact_rows(st)));
    let mut calls: Vec<(String, CallRow)> = st
        .store
        .data
        .calls
        .iter()
        .map(|c| {
            let name = name_or_number(st, &c.number);
            (
                day_label(c.ts, now.date()),
                CallRow {
                    initial: crate::controller::initial(&name),
                    name: name.into(),
                    number: c.number.clone().into(),
                    // the day is the group header: the row shows the time
                    when: chrono::DateTime::from_timestamp(c.ts, 0)
                        .map(|d| d.with_timezone(&Local).format("%H:%M").to_string())
                        .unwrap_or_default()
                        .into(),
                    dir: c.dir.clone().into(),
                    day: "".into(),
                    detail: call_detail(&c.dir, c.secs).into(),
                    first: false,
                    last: false,
                    known: st.store.contact_name(&c.number).is_some(),
                },
            )
        })
        .collect();
    group(&mut calls, |(d, _)| d.clone(), |(_, r), day, first, last| {
        r.day = day.into();
        r.first = first;
        r.last = last;
    });
    p.set_recents(model(calls.into_iter().map(|(_, r)| r).collect()));
    let dial = p.get_dial();
    p.set_matches(model(dial_matches(st, &dial)));
}

pub fn push_threads(ui: &AppWindow, st: &State) {
    let now = Local::now().naive_local();
    let m = ui.global::<Msg>();
    m.set_modem_ok(st.modem_ok);
    let q = m.get_query().trim().to_lowercase();
    let digits: String = q.chars().filter(|c| c.is_ascii_digit()).collect();
    let hit = |number: &str| {
        q.is_empty()
            || name_or_number(st, number).to_lowercase().contains(&q)
            || (!digits.is_empty() && number.chars().filter(|c| c.is_ascii_digit()).collect::<String>().contains(&digits))
            || st.store.data.messages.iter().any(|x| crate::store::same_number(&x.number, number) && x.text.to_lowercase().contains(&q))
    };
    m.set_threads(model(
        st.store
            .threads()
            .into_iter()
            .filter(|(number, _, _)| hit(number))
            .map(|(number, last, unread)| {
                let name = name_or_number(st, &number);
                let selected = st.msg_sel.iter().any(|n| crate::store::same_number(n, &number));
                ThreadRow {
                    initial: initial(&name),
                    name: name.into(),
                    number: number.into(),
                    last: one_line(&if last.state == "failed" { format!("Not sent: {}", last.text) } else if last.outgoing { format!("You: {}", last.text) } else { last.text }).into(),
                    when: when(last.ts, now).into(),
                    unread: unread as i32,
                    selected,
                }
            })
            .collect(),
    ));
    push_sel(ui, st);
}

/// A text as one line for the list of conversations: operators send texts
/// with line breaks, and the second line came out under its row
fn one_line(s: &str) -> String {
    s.split_whitespace().collect::<Vec<_>>().join(" ")
}

/// How many are ticked, and the name when it is one conversation
fn push_sel(ui: &AppWindow, st: &State) {
    let m = ui.global::<Msg>();
    m.set_sel_threads(st.msg_sel.len() as i32);
    m.set_sel_msgs(st.msg_pick.len() as i32);
    m.set_sel_name(match st.msg_sel.as_slice() {
        [one] => name_or_number(st, one).into(),
        _ => "".into(),
    });
}

fn conversation_sorted(st: &State) -> Vec<Message> {
    let mut msgs: Vec<Message> =
        st.store.data.messages.iter().filter(|x| crate::store::same_number(&x.number, &st.open_thread)).cloned().collect();
    msgs.sort_by_key(|x| x.ts);
    msgs
}

pub fn push_conversation(ui: &AppWindow, st: &State) {
    let now = Local::now().naive_local();
    let m = ui.global::<Msg>();
    m.set_open_number(st.open_thread.clone().into());
    m.set_open_name(name_or_number(st, &st.open_thread).into());
    m.set_open_known(st.store.contact_name(&st.open_thread).is_some());
    m.set_open_blocked(!st.open_thread.is_empty() && st.store.is_blocked(&st.open_thread));
    m.set_open_initial(initial(&name_or_number(st, &st.open_thread)));
    let msgs = conversation_sorted(st);
    let local = |ts: i64| chrono::DateTime::from_timestamp(ts, 0).map(|d| d.with_timezone(&Local).naive_local());
    let mut prev_day = String::new();
    let n = msgs.len();
    let rows: Vec<Bubble> = msgs
        .iter()
        .enumerate()
        .map(|(i, x)| {
            let day = day_label(x.ts, now.date());
            let sep = if day != prev_day { day.clone() } else { String::new() };
            prev_day = day;
            // consecutive bubbles from the same side within 5 minutes form a group
            let next_same = msgs.get(i + 1).is_some_and(|y| y.outgoing == x.outgoing && y.ts - x.ts < 300 && day_label(y.ts, now.date()) == prev_day);
            let time = local(x.ts).map(|t| format!("{:02}:{:02}", t.hour(), t.minute())).unwrap_or_default();
            let state = match (x.outgoing, x.state.as_str()) {
                (true, "sending") => "Sending\u{2026}",
                (true, "failed") => "Not sent. Tap to try again",
                (true, _) if i + 1 == n => "Sent",
                _ => "",
            };
            Bubble {
                text: x.text.clone().into(),
                when: time.into(),
                out: x.outgoing,
                day: sep.into(),
                state: state.into(),
                failed: x.state == "failed",
                tail: !next_same,
                idx: i as i32,
                selected: st.msg_pick.contains(x),
            }
        })
        .collect();
    m.set_messages(model(rows));
    push_sel(ui, st);
}

pub fn push(ui: &AppWindow, st: &State) {
    push_phone(ui, st);
    push_threads(ui, st);
    push_conversation(ui, st);
    ui.global::<Msg>().set_status(
        (if st.modem_ok || !st.live { "" } else { crate::system::dev_str("The modem on this phone is not active yet. Texts will arrive once it is.") }).into(),
    );
}

/// Music, radio and podcasts wait while there is a call, then go on
fn hush(call: bool) {
    thread_local! { static WAITS: std::cell::Cell<bool> = const { std::cell::Cell::new(false) }; }
    let Some(ui) = crate::controller::ui_handle() else { return };
    let a = ui.global::<crate::Audio>();
    if call && a.get_playing() {
        WAITS.with(|w| w.set(true));
        a.invoke_toggle();
    } else if !call && WAITS.with(|w| w.replace(false)) && !a.get_playing() && a.get_active() {
        a.invoke_toggle();
    }
}

fn show_call(ui: &AppWindow, st: &mut State) {
    if st.live {
        let call = st.call.is_some();
        // once this borrow of the state is over: the player needs it too
        slint::Timer::single_shot(std::time::Duration::ZERO, move || hush(call));
    }
    let ringing_now = st.call.as_ref().map(|c| c.incoming && c.answered_at.is_none()).unwrap_or(false);
    if ringing_now && !st.call.as_ref().is_some_and(|c| c.silenced) {
        crate::controller::start_ring(st);
    } else {
        crate::controller::stop_ring(st);
    }
    let p = ui.global::<Phone>();
    if ringing_now && st.live && !p.get_incoming() {
        // the screen on, to answer (once this borrow of the state is over)
        slint::Timer::single_shot(std::time::Duration::ZERO, crate::controller::wake_screen);
    }
    // call audio from the moment we dial or answer (the ringback tone of an
    // outgoing call comes from the network, through the same path)
    if st.live && st.call.is_some() && !ringing_now && !st.voice_on {
        st.voice_on = true;
        let speaker = p.get_call_speaker();
        std::thread::spawn(move || crate::voice::start(speaker));
        crate::ear::begin(speaker);
    }
    match &st.call {
        Some(c) => {
            let name = name_or_number(st, &c.number);
            p.set_call_initial(if c.sos { "!".into() } else { initial(&name) });
            p.set_call_name(if c.sos { crate::i18n::tr("Emergency call").into() } else { name.into() });
            p.set_call_number(c.number.clone().into());
            let ringing = c.incoming && c.answered_at.is_none();
            p.set_incoming(ringing);
            p.set_in_call(!ringing);
            match c.answered_at {
                Some(t) => {
                    let secs = (now_ts() - t).max(0);
                    p.set_call_time(format!("{:02}:{:02}", secs / 60, secs % 60).into());
                }
                None => p.set_call_time("".into()),
            }
            if crate::calls::here() {
                let text = match c.state.as_str() {
                    "ringing-out" => "Ringing…",
                    "dialing" if c.sos && !NETWORK.with(|n| n.get()) => "Looking for any mobile network…",
                    "ending" => "Ending the call…",
                    _ => "Calling…",
                };
                p.set_call_state(crate::i18n::tr(text).into());
                p.set_call_held(c.state == "held");
            } else if !st.modem_ok && st.live {
                p.set_call_state(crate::i18n::tr("Modem not available").into());
            } else if c.answered_at.is_none() && !c.incoming {
                p.set_call_state(crate::i18n::tr("Calling…").into());
            }
            // the other line: one that waits, or one on hold
            let other = st.lines.iter().find(|l| !l.blocked && l.path != c.path);
            p.set_other_name(other.map(|l| name_or_number(st, &l.number)).unwrap_or_default().into());
            p.set_other_waiting(other.is_some_and(|l| l.state == "waiting"));
        }
        None => {
            p.set_other_name("".into());
            p.set_incoming(false);
            p.set_in_call(false);
        }
    }
}

/// Fine chiamata: registro, eventuale notifica di chiamata persa
fn end_call(ui: &AppWindow, st: &mut State) {
    let Some(c) = st.call.take() else { return };
    log_ended(ui, st, &c);
    if st.voice_on {
        st.voice_on = false;
        std::thread::spawn(crate::voice::stop);
        crate::ear::end();
    }
    let p = ui.global::<Phone>();
    p.set_call_pad(false);
    p.set_call_tones("".into());
    if p.get_call_muted() && st.live {
        std::thread::spawn(|| modem::set_mic_mute(false));
    }
    if p.get_call_speaker() && st.live {
        std::thread::spawn(|| modem::set_speaker(false));
    }
    p.set_call_muted(false);
    p.set_call_speaker(false);
    p.set_call_held(false);
    show_call(ui, st);
    push_phone(ui, st);
}

/// The line in Recents, and the notification if nobody answered
fn log_ended(ui: &AppWindow, st: &mut State, c: &CallState) {
    if !c.number.is_empty() && !c.blocked && (st.modem_ok || !st.live || !c.path.is_empty()) {
        let (dir, secs) = match (c.incoming, c.answered_at) {
            (true, None) => ("missed", 0),
            (true, Some(t)) => ("in", now_ts() - t),
            (false, Some(t)) => ("out", now_ts() - t),
            (false, None) => ("out", 0),
        };
        st.store.log_call(&c.number, c.started_at, dir, secs);
        st.store.save();
        if dir == "missed" {
            st.missed += 1;
            let who = name_or_number(st, &c.number);
            crate::controller::post(ui, st, "phone", "Missed call", &who, crate::feedback::Sound::Notification);
        }
    }
}

thread_local! {
    /// The phone is on its operator's network (its own call service says so)
    static NETWORK: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
}

/// What the phone's own call service says, at every change (calls.rs)
fn from_service(ui: &AppWindow, st: &mut State, now: crate::calls::Now) {
    use serde_json::json;
    NETWORK.with(|n| n.set(now.network));
    // dialled here, not yet known there
    let pending = st.call.as_ref().is_some_and(|c| c.path.is_empty());
    if pending && now.calls.is_empty() && now.failed.is_empty() {
        return;
    }
    if pending && st.lines.is_empty() {
        st.lines.extend(st.call.clone());
    }
    let before = st.lines.len();
    let ended = crate::calls::merge(&mut st.lines, &now.calls, now_ts());
    for c in &ended {
        log_ended(ui, st, c);
    }
    let mut blocked = vec![];
    for i in 0..st.lines.len() {
        let l = &st.lines[i];
        if !l.blocked && matches!(l.state.as_str(), "ringing-in" | "waiting") && st.store.is_blocked(&l.number) {
            blocked.push(l.number.clone());
            st.lines[i].blocked = true;
        }
    }
    for number in blocked {
        std::thread::spawn(|| crate::calls::order(json!({"do": "decline"})));
        log_blocked(ui, st, &number);
    }
    if st.lines.len() > before.max(1) && st.lines.iter().any(|l| l.state == "waiting" && !l.blocked) {
        // a short buzz: ringing would cover the voice
        crate::feedback::vibrate(500);
    }
    match crate::calls::main_line(&st.lines) {
        Some(i) => {
            st.call = Some(st.lines[i].clone());
            show_call(ui, st);
        }
        None => {
            // its line is in Recents already: only the screen and the sound
            if let Some(c) = st.call.as_mut() {
                c.number.clear();
            }
            end_call(ui, st);
            push_phone(ui, st);
        }
    }
    if !ended.is_empty() && !now.failed.is_empty() {
        let why = crate::calls::why(&now.failed);
        if !why.is_empty() {
            crate::controller::toast(ui, why);
        }
    }
}

/// An order to the phone's own call service, off the interface thread. When
/// it cannot be done the reason is shown; `last`: and no call is left there
fn order(o: serde_json::Value, last: bool) {
    std::thread::spawn(move || {
        let e = crate::calls::order(o);
        if e.is_empty() {
            return;
        }
        let _ = slint::invoke_from_event_loop(move || {
            let (Some(ui), Some(st)) = (crate::controller::ui_handle(), crate::controller::shared()) else { return };
            let mut s = st.borrow_mut();
            if last {
                s.lines.clear();
                end_call(&ui, &mut s);
            }
            let why = crate::calls::why(&e);
            if !why.is_empty() {
                crate::controller::toast(&ui, why);
            }
        });
    });
}

/// Emergency numbers of the country the phone is in now
pub fn push_emergency(ui: &AppWindow, cc: &str) {
    let v: Vec<crate::SosRow> = crate::calls::emergency(cc)
        .iter()
        .map(|(n, what)| crate::SosRow { number: (*n).into(), what: crate::i18n::tr(what).into() })
        .collect();
    ui.global::<Phone>().set_sos(model(v));
}

fn store_incoming(ui: &AppWindow, st: &mut State, list: Vec<modem::Sms>) {
    let mut fresh = 0;
    for sms in list {
        let ts = chrono::DateTime::parse_from_rfc3339(&sms.timestamp).map(|d| d.timestamp()).unwrap_or_else(|_| now_ts());
        let is_open = crate::store::same_number(&sms.number, &st.open_thread);
        let blocked = st.store.is_blocked(&sms.number);
        let added = st.store.add_message(Message { number: sms.number.clone(), text: sms.text.clone(), ts, outgoing: false, read: is_open, ..Default::default() });
        if added && !blocked {
            fresh += 1;
            let who = name_or_number(st, &sms.number);
            crate::controller::post(ui, st, "messages", &who, &sms.text, crate::feedback::Sound::Message);
        }
        // Salvato in locale: lo togliamo dalla SIM/modem che ha poco spazio
        modem::delete_sms(&sms.path);
        if added && blocked {
            st.store.save();
        }
    }
    if fresh > 0 {
        st.store.save();
        push_threads(ui, st);
        push_conversation(ui, st);
        push_notifs(ui, st);
        push_apps(ui, st);
    }
}

/// Demo: chiamata in arrivo finta
pub fn simulate_incoming(ui: &AppWindow, st: &mut State, number: &str) {
    if st.call.is_some() {
        return;
    }
    if st.store.is_blocked(number) {
        log_blocked(ui, st, number);
        return;
    }
    st.call = Some(CallState { number: number.into(), incoming: true, started_at: now_ts(), ..Default::default() });
    show_call(ui, st);
}

/// A call from a blocked number: never rings, only a line in Recents
fn log_blocked(ui: &AppWindow, st: &mut State, number: &str) {
    st.store.log_call(number, now_ts(), "blocked", 0);
    st.store.save();
    push_phone(ui, st);
}

/// Demo: SMS in arrivo finto
pub fn simulate_message(ui: &AppWindow, st: &mut State, number: &str, text: &str) {
    let is_open = crate::store::same_number(number, &st.open_thread);
    st.store.add_message(Message { number: number.into(), text: text.into(), ts: now_ts(), outgoing: false, read: is_open, ..Default::default() });
    if st.store.is_blocked(number) {
        return;
    }
    let who = name_or_number(st, number);
    push_threads(ui, st);
    push_conversation(ui, st);
    crate::controller::post(ui, st, "messages", &who, text, crate::feedback::Sound::Message);
}

fn push_countries(ui: &AppWindow, q: &str) {
    let q = q.trim().to_lowercase();
    let v: Vec<crate::CountryRow> = crate::dial::COUNTRIES
        .iter()
        .filter(|(cc, n, d)| q.is_empty() || n.to_lowercase().contains(&q) || cc.to_lowercase() == q || d.contains(q.trim_start_matches('+')))
        .map(|(cc, n, d)| crate::CountryRow { cc: (*cc).into(), name: (*n).into(), dial: (*d).into() })
        .collect();
    ui.global::<Phone>().set_countries(crate::controller::model(v));
}

/// Contacts from .vcf files, read off the interface thread
pub fn import_contacts(files: Vec<String>) {
    std::thread::spawn(move || {
        // a file with every contact's picture can be large, never this large
        let new: Vec<_> = files
            .iter()
            .filter(|f| std::fs::metadata(f).is_ok_and(|m| m.len() < 64 << 20))
            .filter_map(|f| std::fs::read(f).ok())
            .flat_map(|b| crate::vcard::read(&String::from_utf8_lossy(&b)))
            .collect();
        let _ = slint::invoke_from_event_loop(move || {
            let (Some(ui), Some(st)) = (crate::controller::ui_handle(), crate::controller::shared()) else { return };
            if new.is_empty() {
                crate::controller::toast(&ui, "No contacts in this file");
                return;
            }
            let mut s = st.borrow_mut();
            let (added, changed) = crate::vcard::merge(&mut s.store.data.contacts, new);
            s.store.save();
            push(&ui, &s);
            let text = match (added, changed) {
                (0, 0) => crate::i18n::tr("These contacts are already here"),
                (0, n) => format!("{}: {n}", crate::i18n::tr("Contacts updated")),
                (n, _) => format!("{}: {n}", crate::i18n::tr("Contacts added")),
            };
            crate::controller::toast(&ui, &text);
        });
    });
}

/// Every contact into Documents/Contacts.vcf, for another phone or as a copy
fn export_contacts(st: &State) {
    let text = crate::vcard::write(&st.store.data.contacts);
    std::thread::spawn(move || {
        let dir = crate::files::home().join("Documents");
        let done = std::fs::create_dir_all(&dir).and_then(|_| std::fs::write(dir.join("Contacts.vcf"), text));
        crate::controller::toast_any(if done.is_ok() { "Saved in Documents as Contacts.vcf" } else { "Couldn't save the contacts" });
    });
}

pub fn wire(ui: &AppWindow, st: &Shared) {
    let p = ui.global::<Phone>();
    push_countries(ui, "");
    {
        let w = ui.as_weak();
        p.on_country_search(move |q| {
            if let Some(ui) = w.upgrade() {
                push_countries(&ui, &q);
            }
        });
    }
    p.on_add_contact(with!(ui, st, |ui, s, name, number| {
        let full = with_prefix(&ui, &number);
        if full.is_empty() {
            return;
        }
        s.store.add_contact(name.trim(), &full);
        s.store.save();
        push_phone(&ui, &s);
        push_threads(&ui, &s);
    }));
    // The contact that has this number, with all its numbers (an empty row
    // when there is none)
    {
        let st = st.clone();
        p.on_lookup(move |number| {
            let Ok(s) = st.try_borrow() else { return ContactRow::default() };
            s.store
                .contact(&number)
                .map(|c| {
                    let i = c.numbers.iter().position(|n| crate::store::same_number(&n.number, &number)).unwrap_or(0);
                    contact_row_on(c, i)
                })
                .unwrap_or_default()
        });
    }
    // The form opens: the numbers of the contact being edited, or one row
    // (empty, or the number it was opened from)
    p.on_form_start(with!(ui, st, |ui, s, old, number| {
        if let Some((cc, code)) = crate::dial::home() {
            let p = ui.global::<Phone>();
            p.set_prefix_cc(cc.into());
            p.set_prefix(code.into());
        }
        let rows = match s.store.contact(&old).filter(|_| !old.is_empty()) {
            Some(c) => number_rows(c),
            None => vec![NumberRow { number: number.clone(), label: "mobile".into() }],
        };
        set_form(&ui, rows);
    }));
    p.on_form_add(with!(ui, st, |ui, _s| {
        let mut rows: Vec<NumberRow> = ui.global::<Phone>().get_form_nums().iter().collect();
        // a new row gets the next kind not used yet: home after mobile, then work
        let label = ["mobile", "home", "work", "other"].into_iter().find(|l| !rows.iter().any(|r| r.label == *l)).unwrap_or("other");
        rows.push(NumberRow { number: "".into(), label: label.into() });
        set_form(&ui, rows);
    }));
    p.on_form_set(with!(ui, st, |ui, _s, i, label, number| {
        let m = ui.global::<Phone>().get_form_nums();
        if i >= 0 && (i as usize) < m.row_count() {
            m.set_row_data(i as usize, NumberRow { number, label });
        }
    }));
    p.on_form_remove(with!(ui, st, |ui, _s, i| {
        let mut rows: Vec<NumberRow> = ui.global::<Phone>().get_form_nums().iter().collect();
        if i >= 0 && (i as usize) < rows.len() && rows.len() > 1 {
            rows.remove(i as usize);
            set_form(&ui, rows);
        }
    }));
    let (w, shared) = (ui.as_weak(), st.clone());
    p.on_save_contact(move |old, name| {
        let Some(ui) = w.upgrade() else { return false };
        let Ok(mut s) = shared.try_borrow_mut() else { return false };
        let numbers: Vec<crate::store::PhoneNumber> = ui
            .global::<Phone>()
            .get_form_nums()
            .iter()
            .map(|r| crate::store::PhoneNumber::new(&with_prefix(&ui, &r.number), &r.label))
            .filter(|n| !n.number.is_empty())
            .collect();
        if name.trim().is_empty() || numbers.is_empty() {
            return false;
        }
        let gone = s.store.save_contact(&old, name.trim(), &numbers);
        s.store.save();
        push_phone(&ui, &s);
        push_threads(&ui, &s);
        // a contact whose only number moved here is gone: say so
        if !gone.is_empty() {
            let msg = crate::i18n::tr("Number moved from %1").replace("%1", &gone.join(", "));
            crate::controller::toast(&ui, &msg);
        }
        true
    });
    p.on_remove_contact(with!(ui, st, |ui, s, number| {
        s.store.remove_contact(&number);
        s.store.save();
        push_phone(&ui, &s);
        push_threads(&ui, &s);
    }));
    p.on_toggle_favorite(with!(ui, st, |ui, s, number| {
        s.store.toggle_favorite(&number);
        s.store.save();
        push_phone(&ui, &s);
    }));
    let st2 = st.clone();
    p.on_is_blocked(move |number| st2.try_borrow().map(|s| s.store.is_blocked(&number)).unwrap_or(false));
    p.on_set_blocked(with!(ui, st, |ui, s, number, on| {
        if on {
            s.store.block(&number);
        } else {
            s.store.unblock(&number);
        }
        s.store.save();
        push(&ui, &s);
        if on {
            crate::controller::toast(&ui, "Number blocked");
        } else {
            crate::controller::toast(&ui, "Number unblocked");
        }
    }));
    p.on_backspace(with!(ui, st, |ui, s| {
        let p = ui.global::<Phone>();
        let mut d = p.get_dial().to_string();
        d.pop();
        p.set_matches(model(dial_matches(&s, &d)));
        p.set_dial(d.into());
    }));
    p.on_dial_search(with!(ui, st, |ui, s, dial| {
        ui.global::<Phone>().set_matches(model(dial_matches(&s, &dial)));
    }));
    p.on_message(with!(ui, st, |ui, s, number| {
        s.open_thread = number.to_string();
        s.store.conversation(&number);
        push_threads(&ui, &s);
        push_conversation(&ui, &s);
        drop(s);
        let w = ui.window().size().to_logical(ui.window().scale_factor());
        ui.global::<Shell>().invoke_open_app("messages".into(), w.width / 2.0 - 28.0, w.height / 2.0, 56.0);
    }));
    p.on_set_mute(with!(ui, st, |ui, s, on| {
        ui.global::<Phone>().set_call_muted(on);
        if s.live {
            std::thread::spawn(move || modem::set_mic_mute(on));
        }
    }));
    p.on_set_speaker(with!(ui, st, |ui, s, on| {
        ui.global::<Phone>().set_call_speaker(on);
        if s.live {
            crate::ear::aloud(on);
            std::thread::spawn(move || modem::set_speaker(on));
        }
    }));
    p.on_set_hold(with!(ui, st, |ui, s, on| {
        let has_path = s.call.as_ref().is_some_and(|c| !c.path.is_empty());
        ui.global::<Phone>().set_call_held(on);
        if s.live && crate::calls::here() {
            order(serde_json::json!({"do": "hold"}), false);
            return;
        }
        if s.live && has_path {
            // the active call goes on hold; the same command brings it back
            std::thread::spawn(modem::hold_swap);
        }
    }));
    p.on_call(with!(ui, st, |ui, s, number| {
        if s.call.is_some() || number.trim().is_empty() {
            return;
        }
        s.call = Some(CallState { number: number.to_string(), started_at: now_ts(), ..Default::default() });
        if s.live && crate::calls::here() {
            order(serde_json::json!({"do": "dial", "number": number.as_str()}), true);
        } else if s.live && s.modem_ok {
            let path = modem::dial(&number).unwrap_or_default();
            if let Some(c) = s.call.as_mut() {
                c.path = path;
            }
        } else if !s.live {
            // Screenshot e test: chiamata simulata subito attiva
            if let Some(c) = s.call.as_mut() {
                c.answered_at = Some(now_ts() - 83);
            }
        }
        ui.global::<Phone>().set_dial("".into());
        show_call(&ui, &mut s);
    }));
    let w = ui.as_weak();
    p.on_sos_show(move || {
        if let Some(ui) = w.upgrade() {
            push_emergency(&ui, crate::dial::home().map(|(cc, _)| cc).unwrap_or(""));
            ui.global::<Phone>().set_sos_open(true);
        }
    });
    let w = ui.as_weak();
    p.on_import_contacts(move || {
        let Some(ui) = w.upgrade() else { return };
        crate::ctl_pick::ask(&ui, &crate::i18n::tr("Contacts file (.vcf)"), false, true, "Downloads", |files| {
            if let Some(f) = files.filter(|f| !f.is_empty()) {
                import_contacts(f);
            }
        });
    });
    p.on_export_contacts(with!(ui, st, |_ui, s| { export_contacts(&s) }));
    p.on_decline_other(|| order(serde_json::json!({"do": "decline"}), false));
    p.on_answer(with!(ui, st, |ui, s| {
        if s.live && crate::calls::here() {
            // the call is on once the network says so
            crate::controller::stop_ring(&mut s);
            order(serde_json::json!({"do": "answer"}), false);
            return;
        }
        let live = s.live;
        if let Some(c) = s.call.as_mut() {
            if live {
                modem::accept(&c.path);
            }
            c.answered_at = Some(now_ts());
        }
        show_call(&ui, &mut s);
    }));
    p.on_tone(with!(ui, st, |_ui, s, t| {
        if let Some(c) = &s.call {
            if s.live && !c.path.is_empty() {
                let (path, t) = (c.path.clone(), t.to_string());
                std::thread::spawn(move || {
                    modem::dtmf(&path, &t);
                });
            }
        }
    }));
    p.on_hangup(with!(ui, st, |ui, s| {
        if s.live && crate::calls::here() {
            crate::controller::stop_ring(&mut s);
            if let Some(c) = s.call.as_mut() {
                c.state = "ending".into();
            }
            ui.global::<Phone>().set_call_time("".into());
            ui.global::<Phone>().set_call_state(crate::i18n::tr("Ending the call…").into());
            order(serde_json::json!({"do": "hangup"}), true);
            return;
        }
        if let Some(c) = &s.call {
            if s.live && !c.path.is_empty() {
                modem::hangup(&c.path);
            }
        }
        end_call(&ui, &mut s);
    }));

    let m = ui.global::<Msg>();
    m.on_pick_search(with!(ui, st, |ui, s, q| {
        let q = q.trim().to_lowercase();
        let typed = digits(&q);
        // one row per number: a contact with a mobile and a work number can
        // be written to on either
        let mut v: Vec<ContactRow> = Vec::new();
        for c in &s.store.data.contacts {
            let by_name = q.is_empty() || c.name.to_lowercase().contains(&q);
            for (i, n) in c.numbers.iter().enumerate() {
                if by_name || (!typed.is_empty() && digits(&n.number).contains(&typed)) {
                    v.push(contact_row_on(c, i));
                }
            }
        }
        v.sort_by(|a, b| a.name.to_lowercase().cmp(&b.name.to_lowercase()));
        ui.global::<Msg>().set_picks(model(v));
    }));
    m.on_open_thread(with!(ui, st, |ui, s, number| {
        s.open_thread = number.to_string();
        s.msg_sel.clear();
        s.msg_pick.clear();
        s.store.conversation(&number);
        s.store.save();
        push_threads(&ui, &s);
        push_conversation(&ui, &s);
        push_apps(&ui, &s);
    }));
    m.on_close_thread(with!(ui, st, |ui, s| {
        s.open_thread.clear();
        s.msg_pick.clear();
        push_conversation(&ui, &s);
    }));
    m.on_send(with!(ui, st, |ui, s, number, text| {
        let (number, text) = (number.trim().to_string(), text.trim().to_string());
        if number.is_empty() || text.is_empty() {
            return;
        }
        if s.live && !s.modem_ok {
            ui.global::<Msg>().set_status(crate::i18n::tr("Modem not available, message not sent").into());
            return;
        }
        let ts = now_ts();
        // shown at once as "Sending", then sent or failed
        let state = if s.live { "sending".to_string() } else { String::new() };
        s.store.add_message(Message { number: number.clone(), text: text.clone(), ts, outgoing: true, read: true, state });
        s.store.save();
        if s.live {
            let weak = ui.as_weak();
            let (n2, t2) = (number.clone(), text.clone());
            std::thread::spawn(move || {
                let ok = modem::send_sms_retry(&n2, &t2, 6, std::time::Duration::from_secs(12));
                let _ = slint::invoke_from_event_loop(move || {
                    let Some(ui) = weak.upgrade() else { return };
                    let Some(st2) = crate::controller::shared() else { return };
                    let mut s = st2.borrow_mut();
                    if let Some(m) = s.store.data.messages.iter_mut().find(|m| m.outgoing && m.ts == ts && m.text == t2 && crate::store::same_number(&m.number, &n2)) {
                        m.state = if ok { String::new() } else { "failed".into() };
                    }
                    s.store.save();
                    if !ok {
                        ui.global::<Msg>().set_status(crate::i18n::tr("Sending failed").into());
                    }
                    push_threads(&ui, &s);
                    push_conversation(&ui, &s);
                });
            });
        }
        s.open_thread = number;
        push_threads(&ui, &s);
        push_conversation(&ui, &s);
    }));
    m.on_retry(with!(ui, st, |ui, s, idx| {
        // the failed bubble goes again: removed, then sent like a new one
        let msgs = conversation_sorted(&s);
        let Some(old) = msgs.get(idx.max(0) as usize).cloned() else { return };
        if old.state != "failed" {
            return;
        }
        s.store.data.messages.retain(|m| m != &old);
        drop(s);
        ui.global::<Msg>().invoke_send(old.number.into(), old.text.into());
    }));
    m.on_search(with!(ui, st, |ui, s, q| {
        ui.global::<Msg>().set_query(q);
        push_threads(&ui, &s);
    }));
    m.on_delete_thread(with!(ui, st, |ui, s, number| {
        s.store.remove_thread(&number);
        s.store.save();
        if crate::store::same_number(&s.open_thread, &number) {
            s.open_thread.clear();
        }
        s.msg_sel.retain(|n| !crate::store::same_number(n, &number));
        push_threads(&ui, &s);
        push_conversation(&ui, &s);
        push_apps(&ui, &s);
    }));
    // Multi-select, the same way as in Files
    m.on_select_thread(with!(ui, st, |ui, s, number| {
        if let Some(k) = s.msg_sel.iter().position(|n| crate::store::same_number(n, &number)) {
            s.msg_sel.remove(k);
        } else {
            s.msg_sel.push(number.to_string());
        }
        push_threads(&ui, &s);
    }));
    m.on_select_msg(with!(ui, st, |ui, s, idx| {
        let Some(x) = conversation_sorted(&s).get(idx.max(0) as usize).cloned() else { return };
        if let Some(k) = s.msg_pick.iter().position(|m| *m == x) {
            s.msg_pick.remove(k);
        } else {
            s.msg_pick.push(x);
        }
        push_conversation(&ui, &s);
    }));
    m.on_select_all(with!(ui, st, |ui, s| {
        if s.open_thread.is_empty() {
            // the conversations on screen (search results when searching)
            s.msg_sel = ui.global::<Msg>().get_threads().iter().map(|t: ThreadRow| t.number.to_string()).collect();
            push_threads(&ui, &s);
        } else {
            s.msg_pick = conversation_sorted(&s);
            push_conversation(&ui, &s);
        }
    }));
    m.on_clear_selection(with!(ui, st, |ui, s| {
        s.msg_sel.clear();
        s.msg_pick.clear();
        push_threads(&ui, &s);
        push_conversation(&ui, &s);
    }));
    m.on_mark_selected(with!(ui, st, |ui, s, read| {
        for n in std::mem::take(&mut s.msg_sel) {
            s.store.set_thread_read(&n, read);
        }
        s.store.save();
        push_threads(&ui, &s);
        push_apps(&ui, &s);
    }));
    m.on_delete_selected(with!(ui, st, |ui, s| {
        if s.open_thread.is_empty() {
            for n in std::mem::take(&mut s.msg_sel) {
                s.store.remove_thread(&n);
            }
        } else {
            let gone = std::mem::take(&mut s.msg_pick);
            s.store.remove_messages(&gone);
        }
        s.store.save();
        push_threads(&ui, &s);
        push_conversation(&ui, &s);
        push_apps(&ui, &s);
    }));
    m.on_copy_selected(with!(ui, st, |ui, s| {
        // in the order they were written, one per line
        let text = conversation_sorted(&s).into_iter().filter(|x| s.msg_pick.contains(x)).map(|x| x.text).collect::<Vec<_>>().join("\n");
        let n = s.msg_pick.len();
        s.msg_pick.clear();
        crate::controller::clip_copied(&text);
        push_conversation(&ui, &s);
        let msg = if n == 1 { crate::i18n::tr("Message copied") } else { crate::i18n::tr("Messages copied") };
        crate::controller::toast(&ui, &msg);
    }));
}

thread_local! {
    static SIM_SKIPPED: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
    static SIM_PATH: std::cell::RefCell<String> = const { std::cell::RefCell::new(String::new()) };
}

/// SIM PIN screen: the code goes to ModemManager off the UI thread
pub fn wire_sim(ui: &AppWindow) {
    let g = ui.global::<crate::SimG>();
    fn answer(ok: bool) {
        let _ = slint::invoke_from_event_loop(move || {
            let Some(ui) = crate::controller::ui_handle() else { return };
            let g = ui.global::<crate::SimG>();
            g.set_busy(false);
            if ok {
                g.set_shown(false);
                crate::controller::toast(&ui, "SIM unlocked");
            } else {
                g.set_wrong(true);
                g.set_retries((g.get_retries() - 1).max(0));
            }
        });
    }
    g.on_submit(|pin| {
        let Some(ui) = crate::controller::ui_handle() else { return };
        ui.global::<crate::SimG>().set_busy(true);
        let sim = SIM_PATH.with(|p| p.borrow().clone());
        let pin = pin.to_string();
        std::thread::spawn(move || answer(modem::unlock_pin(&sim, &pin)));
    });
    g.on_submit_puk(|puk, pin| {
        let Some(ui) = crate::controller::ui_handle() else { return };
        ui.global::<crate::SimG>().set_busy(true);
        let sim = SIM_PATH.with(|p| p.borrow().clone());
        let (puk, pin) = (puk.to_string(), pin.to_string());
        std::thread::spawn(move || answer(modem::unlock_puk(&sim, &puk, &pin)));
    });
    g.on_skip(|| {
        SIM_SKIPPED.with(|k| k.set(true));
        if let Some(ui) = crate::controller::ui_handle() {
            ui.global::<crate::SimG>().set_shown(false);
        }
    });
}

// the last call rejected because its number is blocked
thread_local! {
    static REJECTED: std::cell::RefCell<String> = const { std::cell::RefCell::new(String::new()) };
}

/// Polling del modem: stato ogni 5 s, chiamate ogni secondo, SMS ogni 15 s
pub fn timers(ui: &AppWindow, st: &Shared) -> Vec<slint::Timer> {
    if !st.borrow().live {
        return vec![];
    }
    if crate::calls::here() {
        crate::calls::follow(|now| {
            let _ = slint::invoke_from_event_loop(move || {
                let (Some(ui), Some(st)) = (crate::controller::ui_handle(), crate::controller::shared()) else { return };
                let mut s = st.borrow_mut();
                // the service went away: with it the calls it held
                from_service(&ui, &mut s, now.unwrap_or(crate::calls::Now { failed: "ended".into(), ..Default::default() }));
            });
        });
    }
    let status = slint::Timer::default();
    status.start(
        slint::TimerMode::Repeated,
        std::time::Duration::from_secs(5),
        with!(ui, st, |ui, s| {
            // Read on the background thread (mmcli is slow), never here
            let Some(ms) = crate::controller::hw_snapshot().and_then(|h| h.modem) else { return };
            let ok = ms.present;
            let p = ui.global::<Phone>();
            p.set_modem_label((if ok { ms.operator.clone() } else { "Modem not available".to_string() }).into());
            let set = ui.global::<Settings>();
            set.set_modem_operator(ms.operator.into());
            set.set_modem_signal(if ok { format!("{}%", ms.signal) } else { "--".into() }.into());
            set.set_modem_state(ms.state.into());
            // SIM PIN or PUK: its screen comes first, once per start unless
            // a code was wrong (then it stays until the SIM is open or skipped)
            let g = ui.global::<crate::SimG>();
            let locked = ms.lock == "sim-pin" || ms.lock == "sim-puk";
            if locked && !SIM_SKIPPED.with(|k| k.get()) {
                g.set_puk(ms.lock == "sim-puk");
                g.set_retries(ms.retries);
                SIM_PATH.with(|p| *p.borrow_mut() = ms.sim.clone());
                if !g.get_shown() {
                    g.set_shown(true);
                }
            } else if !locked && g.get_shown() && !g.get_busy() {
                g.set_shown(false);
            }
            // the SIM just said its country
            crate::kbd::by_country(&ui, &s);
            if ok != s.modem_ok {
                s.modem_ok = ok;
                push(&ui, &s);
            }
        }),
    );
    let calls = slint::Timer::default();
    calls.start(
        slint::TimerMode::Repeated,
        std::time::Duration::from_secs(1),
        with!(ui, st, |ui, s| {
            if crate::calls::here() {
                // only the seconds: the calls come by themselves
                if s.call.as_ref().is_some_and(|c| c.answered_at.is_some() && c.state != "ending") {
                    show_call(&ui, &mut s);
                }
                return;
            }
            if !s.modem_ok {
                return;
            }
            let list = modem::calls();
            let active = list.into_iter().find(|c| c.state != "terminated" && c.state != "unknown");
            match (s.call.is_some(), active) {
                (false, Some(c)) if c.incoming && c.state == "ringing-in" && s.store.is_blocked(&c.number) => {
                    // rejected once: the modem may still list it for a second
                    if REJECTED.with(|r| r.replace(c.path.clone())) != c.path {
                        let path = c.path.clone();
                        std::thread::spawn(move || modem::hangup(&path));
                        log_blocked(&ui, &mut s, &c.number);
                    }
                    return;
                }
                (false, Some(c)) if c.incoming && c.state == "ringing-in" => {
                    s.call = Some(CallState { path: c.path, number: c.number, incoming: true, started_at: now_ts(), ..Default::default() });
                }
                (true, Some(c)) => {
                    if let Some(cs) = s.call.as_mut() {
                        if cs.path.is_empty() {
                            cs.path = c.path.clone();
                        }
                        if c.state == "active" && cs.answered_at.is_none() {
                            cs.answered_at = Some(now_ts());
                        }
                    }
                }
                (true, None) => {
                    end_call(&ui, &mut s);
                    return;
                }
                _ => return,
            }
            show_call(&ui, &mut s);
        }),
    );
    let sms = slint::Timer::default();
    sms.start(
        slint::TimerMode::Repeated,
        std::time::Duration::from_secs(15),
        with!(ui, st, |ui, s| {
            if s.modem_ok {
                let list = modem::received_sms();
                store_incoming(&ui, &mut s, list);
            }
        }),
    );
    vec![status, calls, sms]
}
