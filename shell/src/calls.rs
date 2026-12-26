//! Calls on a phone whose own service holds the line (Galaxy J5 2017:
//! j5-modemd), not ModemManager. One JSON line for each order, one for each
//! change: nothing is polled, and nothing here waits on the interface thread.

use serde::Deserialize;
use std::io::{BufRead, BufReader, Write};
use std::os::unix::net::UnixStream;
use std::sync::OnceLock;
use std::time::{Duration, Instant};

use crate::controller::CallState;

const DOOR: &str = "/run/j5-calls";
const SERVICE: &str = "/usr/libexec/j5-modemd";

/// This phone's calls go through its own service
pub fn here() -> bool {
    static HERE: OnceLock<bool> = OnceLock::new();
    *HERE.get_or_init(|| std::path::Path::new(SERVICE).exists())
}

#[derive(Deserialize, Clone, Debug, Default, PartialEq)]
#[serde(default)]
pub struct Line {
    pub id: i32,
    pub number: String,
    pub incoming: bool,
    pub state: String,
    pub sos: bool,
}

#[derive(Deserialize, Clone, Debug, Default, PartialEq)]
#[serde(default)]
pub struct Now {
    pub calls: Vec<Line>,
    pub failed: String,
    pub modem: bool,
    pub network: bool,
    pub error: Option<String>,
}

/// An order and its answer: "" done, else what is wrong. Never on the
/// interface thread
pub fn order(o: serde_json::Value) -> String {
    ask(o).unwrap_or_else(|| "no-service".into())
}

fn ask(o: serde_json::Value) -> Option<String> {
    let mut s = UnixStream::connect(DOOR).ok()?;
    s.set_read_timeout(Some(Duration::from_secs(5))).ok()?;
    s.set_write_timeout(Some(Duration::from_secs(5))).ok()?;
    s.write_all(format!("{o}\n").as_bytes()).ok()?;
    let end = Instant::now() + Duration::from_secs(5);
    for line in BufReader::new(s).lines() {
        // the first line is how things are; the answer is the one with "error"
        if let Some(e) = serde_json::from_str::<Now>(&line.ok()?).ok()?.error {
            return Some(e);
        }
        if Instant::now() > end {
            break;
        }
    }
    None
}

/// Every change, for as long as the shell runs. `None`: the service went away
pub fn follow(each: impl Fn(Option<Now>) + Send + 'static) {
    std::thread::spawn(move || loop {
        if let Ok(s) = UnixStream::connect(DOOR) {
            for line in BufReader::new(s).lines() {
                let Ok(line) = line else { break };
                if let Ok(now) = serde_json::from_str::<Now>(&line) {
                    each(Some(now));
                }
            }
            each(None);
        }
        // the service starts after the shell, or starts again
        std::thread::sleep(Duration::from_secs(3));
    });
}

/// What went wrong, in words (the caller translates them)
pub fn why(code: &str) -> &'static str {
    match code {
        "refused" => "The network refused the call",
        "no-answer" => "The call did not go through",
        "no-network" => "No mobile network",
        "no-modem" => "The modem is not ready yet, try again in a moment",
        "codes" => "Codes with * and # do not work on this phone yet",
        "busy" => "Another call is in progress",
        "bad" => "This number can't be called",
        "no-service" => "The call service is not running",
        _ => "",
    }
}

fn path(id: i32) -> String {
    format!("line:{id}")
}

/// The lines the shell knows, brought up to date. Gives back the ones that
/// ended
pub fn merge(known: &mut Vec<CallState>, calls: &[Line], now: i64) -> Vec<CallState> {
    let mut old = std::mem::take(known);
    for l in calls {
        // a call just dialled has no number of its own yet (id 0)
        let at = old
            .iter()
            .position(|c| c.path == path(l.id) && c.incoming == l.incoming)
            .or_else(|| old.iter().position(|c| !l.incoming && !c.incoming && (c.path.is_empty() || c.path == path(0))));
        let mut c = match at {
            Some(i) => old.remove(i),
            None => CallState { incoming: l.incoming, started_at: now, ..Default::default() },
        };
        c.path = path(l.id);
        if !l.number.is_empty() {
            c.number = l.number.clone();
        }
        c.state = l.state.clone();
        c.sos |= l.sos;
        if matches!(l.state.as_str(), "active" | "held") && c.answered_at.is_none() {
            c.answered_at = Some(now);
        }
        known.push(c);
    }
    old
}

/// The line on the screen: the one you talk on, then the one you call, then
/// the one that rings, then the one on hold
pub fn main_line(known: &[CallState]) -> Option<usize> {
    let rank = |c: &CallState| match c.state.as_str() {
        "active" => 0,
        "dialing" | "ringing-out" => 1,
        "ringing-in" => 2,
        "held" => 3,
        _ => 4,
    };
    (0..known.len()).filter(|i| !known[*i].blocked).min_by_key(|i| rank(&known[*i]))
}

/// Emergency numbers for the country the phone is in: 112 works everywhere
/// in Europe and on every mobile network
pub fn emergency(cc: &str) -> &'static [(&'static str, &'static str)] {
    match cc {
        "GR" => &[("112", "All emergencies"), ("100", "Police"), ("166", "Ambulance"), ("199", "Fire service"), ("108", "Coast guard")],
        "CY" => &[("112", "All emergencies"), ("199", "Police, ambulance, fire service")],
        "IT" => &[("112", "All emergencies"), ("118", "Ambulance"), ("115", "Fire service"), ("1530", "Coast guard")],
        "US" | "CA" => &[("911", "All emergencies"), ("112", "All emergencies")],
        "GB" => &[("999", "All emergencies"), ("112", "All emergencies")],
        _ => &[("112", "All emergencies")],
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn line(id: i32, number: &str, incoming: bool, state: &str) -> Line {
        Line { id, number: number.into(), incoming, state: state.into(), sos: false }
    }

    #[test]
    fn a_call_from_the_keypad_to_the_end() {
        let mut k = vec![CallState { number: "2101234567".into(), started_at: 10, ..Default::default() }];
        assert!(merge(&mut k, &[line(0, "2101234567", false, "dialing")], 11).is_empty());
        assert!(merge(&mut k, &[line(1, "2101234567", false, "ringing-out")], 12).is_empty());
        assert_eq!((k.len(), k[0].started_at, k[0].answered_at), (1, 10, None));
        assert!(merge(&mut k, &[line(1, "", false, "active")], 20).is_empty());
        assert!(merge(&mut k, &[line(1, "", false, "active")], 25).is_empty());
        assert_eq!((k[0].number.as_str(), k[0].answered_at), ("2101234567", Some(20)));
        let ended = merge(&mut k, &[], 60);
        assert!(k.is_empty() && ended.len() == 1 && ended[0].answered_at == Some(20));
    }

    #[test]
    fn a_second_call() {
        let mut k = vec![];
        merge(&mut k, &[line(1, "A", true, "ringing-in")], 1);
        assert_eq!(k[main_line(&k).unwrap()].number, "A");
        merge(&mut k, &[line(1, "A", true, "active"), line(2, "B", true, "waiting")], 5);
        assert_eq!(k[main_line(&k).unwrap()].number, "A");
        merge(&mut k, &[line(1, "A", true, "held"), line(2, "B", true, "active")], 9);
        assert_eq!(k[main_line(&k).unwrap()].number, "B");
        let ended = merge(&mut k, &[line(1, "A", true, "active")], 12);
        assert_eq!((ended[0].number.as_str(), ended[0].answered_at), ("B", Some(9)));
        assert_eq!(k[main_line(&k).unwrap()].answered_at, Some(5));
    }

    #[test]
    fn a_blocked_line_is_never_shown() {
        let mut k = vec![];
        merge(&mut k, &[line(1, "A", true, "ringing-in")], 1);
        k[0].blocked = true;
        merge(&mut k, &[line(1, "A", true, "ringing-in")], 2);
        assert!(k[0].blocked && main_line(&k).is_none());
    }

    #[test]
    fn reads_the_service() {
        let n: Now = serde_json::from_str(r#"{"calls":[{"id":1,"number":"112","incoming":false,"state":"dialing","sos":true}],"failed":"","sound":false,"path":"earpiece","muted":false,"volume":4,"modem":true,"network":false,"sos_network":true}"#).unwrap();
        assert!(n.calls[0].sos && n.error.is_none() && !n.network);
        let n: Now = serde_json::from_str(r#"{"calls":[],"error":"no-network"}"#).unwrap();
        assert_eq!(why(&n.error.unwrap()), "No mobile network");
    }

    #[test]
    fn every_country_has_112() {
        for (cc, _, _) in crate::dial::COUNTRIES {
            assert!(emergency(cc).iter().any(|(n, _)| *n == "112"), "{cc}");
        }
    }
}
