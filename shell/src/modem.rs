//! Chiamate e SMS tramite ModemManager (mmcli). Tutto passa da qui, così
//! quando il modem dei Lumia funzionerà in mainline la shell è già pronta.

use std::collections::HashMap;
use std::process::Command;

fn mmcli(args: &[&str]) -> Option<String> {
    let out = Command::new("mmcli").args(args).output().ok()?;
    if !out.status.success() {
        return None;
    }
    Some(String::from_utf8_lossy(&out.stdout).to_string())
}

/// mmcli -K prints every value through g_strescape: letters outside ASCII come
/// as octal bytes ("caf\303\251" for "café"), and \\ \" \n \r \t \b \f as
/// themselves. Back to the real text (SMS with accents, operator names).
pub fn unescape(s: &str) -> String {
    if !s.contains('\\') {
        return s.to_string();
    }
    let b = s.as_bytes();
    let mut out: Vec<u8> = Vec::with_capacity(b.len());
    let mut i = 0;
    while i < b.len() {
        if b[i] != b'\\' || i + 1 >= b.len() {
            out.push(b[i]);
            i += 1;
            continue;
        }
        let c = b[i + 1];
        if (b'0'..=b'7').contains(&c) {
            // up to three octal digits make one byte
            let mut v: u32 = 0;
            let mut n = 0;
            while n < 3 && i + 1 + n < b.len() && (b'0'..=b'7').contains(&b[i + 1 + n]) {
                v = v * 8 + (b[i + 1 + n] - b'0') as u32;
                n += 1;
            }
            out.push((v & 0xff) as u8);
            i += 1 + n;
            continue;
        }
        out.push(match c {
            b'n' => b'\n',
            b'r' => b'\r',
            b't' => b'\t',
            b'b' => 8,
            b'f' => 12,
            other => other,
        });
        i += 2;
    }
    String::from_utf8_lossy(&out).to_string()
}

/// Output "chiave : valore" di mmcli -K
pub fn parse_kv(s: &str) -> HashMap<String, String> {
    s.lines()
        .filter_map(|l| {
            let (k, v) = l.split_once(" : ")?;
            Some((k.trim().to_string(), unescape(v.trim())))
        })
        .collect()
}

/// Percorsi D-Bus in un elenco di mmcli (Call, SMS, Modem)
pub fn parse_paths(s: &str, kind: &str) -> Vec<String> {
    let needle = format!("/org/freedesktop/ModemManager1/{kind}/");
    s.split_whitespace().filter(|w| w.starts_with(&needle)).map(|w| w.to_string()).collect()
}

#[derive(Clone, Debug, Default, PartialEq)]
pub struct Status {
    pub present: bool,
    pub operator: String,
    pub signal: i32,
    pub state: String,
    pub tech: String,
    /// what the SIM asks before it works: "sim-pin", "sim-puk" or "" (none)
    pub lock: String,
    /// tries left for that code (-1 unknown)
    pub retries: i32,
    /// D-Bus path of the SIM
    pub sim: String,
    /// why the modem is "failed" ("sim-missing" with no SIM in)
    pub failed: String,
}

/// Airplane mode on: the modem is never switched on by keep_up
pub static AIRPLANE: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);

/// Called every few seconds with the modem status, on the modem thread.
/// ModemManager leaves the modem off ("disabled") after the PIN and never
/// looks again at a modem it found without a SIM: switch it on once the SIM
/// is ready, and look for a SIM put in while the phone is on
pub fn keep_up(st: &Status) {
    use std::sync::atomic::Ordering::Relaxed;
    // whose SIM it is: numbers without a country code are from there
    if !crate::dial::sim_known() && !st.sim.is_empty() && st.lock.is_empty() {
        let sim = mmcli(&["-i", &st.sim, "-K"]).map(|s| parse_kv(&s)).unwrap_or_default();
        crate::dial::set_sim(&carrier(&sim, &HashMap::new()));
    }
    use std::sync::Mutex;
    static LAST: Mutex<(u64, u64)> = Mutex::new((0, 0));
    if !st.present {
        return;
    }
    let now = crate::keys::mono_secs();
    let mut last = LAST.lock().unwrap_or_else(|e| e.into_inner());
    if st.state == "disabled" && st.lock.is_empty() && !AIRPLANE.load(Relaxed) && now.saturating_sub(last.0) >= 20 {
        last.0 = now;
        let _ = mmcli(&["-m", "any", "-e"]);
    }
    // no SIM: ModemManager probes again (a SIM slid in shows its PIN screen
    // or joins the network within a minute), at most once a minute
    if st.state == "failed" && st.failed == "sim-missing" && now.saturating_sub(last.1) >= 60 {
        last.1 = now;
        crate::system::helper(&["modem", "reprobe"]);
    }
}

pub fn status() -> Status {
    let Some(list) = mmcli(&["-L"]) else { return Status::default() };
    if parse_paths(&list, "Modem").is_empty() {
        return Status::default();
    }
    let kv = mmcli(&["-m", "any", "-K"]).map(|s| parse_kv(&s)).unwrap_or_default();
    status_from(&kv)
}

pub fn status_from(kv: &HashMap<String, String>) -> Status {
    let get = |k: &str| kv.get(k).cloned().filter(|v| v != "--").unwrap_or_default();
    Status {
        present: true,
        operator: get("modem.3gpp.operator-name"),
        signal: get("modem.generic.signal-quality.value").parse().unwrap_or(0),
        state: get("modem.generic.state"),
        tech: get("modem.generic.access-technologies.value[1]"),
        lock: {
            let l = get("modem.generic.unlock-required");
            if l == "none" { String::new() } else { l }
        },
        retries: (1..=6)
            .filter_map(|i| kv.get(&format!("modem.generic.unlock-retries.value[{i}]")))
            .find_map(|v| {
                let l = get("modem.generic.unlock-required");
                let (name, n) = v.split_once(" (")?;
                (name.trim() == l).then(|| n.trim_end_matches(')').parse().ok()).flatten()
            })
            .unwrap_or(-1),
        sim: get("modem.generic.sim"),
        failed: get("modem.generic.state-failed-reason"),
    }
}

/// The SIM PIN: true when the SIM accepted it
pub fn unlock_pin(sim: &str, pin: &str) -> bool {
    if sim.is_empty() || pin.is_empty() || !pin.chars().all(|c| c.is_ascii_digit()) {
        return false;
    }
    mmcli(&["-i", sim, &format!("--pin={pin}")]).is_some()
}

/// The PUK (after three wrong PINs) and a new PIN
pub fn unlock_puk(sim: &str, puk: &str, new_pin: &str) -> bool {
    if sim.is_empty() || !puk.chars().all(|c| c.is_ascii_digit()) || !new_pin.chars().all(|c| c.is_ascii_digit()) {
        return false;
    }
    mmcli(&["-i", sim, &format!("--puk={puk}"), &format!("--pin={new_pin}")]).is_some()
}

/// GPS through the modem (QMI location): on or off
pub fn set_location(on: bool) -> bool {
    if on {
        mmcli(&["-m", "any", "--location-enable-gps-nmea", "--location-enable-gps-raw"]).is_some()
    } else {
        mmcli(&["-m", "any", "--location-disable-gps-nmea", "--location-disable-gps-raw"]).is_some()
    }
}

/// The last fix, if the GPS has one: (latitude, longitude). Through
/// ModemManager when it runs the modem; without a SIM it gives up on the
/// modem, and the GPS is asked directly (cheip-helper modem gps-on)
pub fn location() -> Option<(f64, f64)> {
    let mm = || -> Option<(f64, f64)> {
        let kv = parse_kv(&mmcli(&["-m", "any", "--location-get", "-K"])?);
        let lat: f64 = kv.get("modem.location.gps.latitude")?.parse().ok()?;
        let lon: f64 = kv.get("modem.location.gps.longitude")?.parse().ok()?;
        Some((lat, lon))
    };
    mm().filter(|(a, b)| *a != 0.0 || *b != 0.0).or_else(gnss)
}

/// The GPS without ModemManager: asked to run (again) at most once a
/// minute, the last NMEA line read from what the helper writes
fn gnss() -> Option<(f64, f64)> {
    static ASKED: std::sync::Mutex<Option<std::time::Instant>> = std::sync::Mutex::new(None);
    {
        let mut a = ASKED.lock().unwrap_or_else(|e| e.into_inner());
        if a.is_none_or(|t| t.elapsed().as_secs() >= 60) {
            *a = Some(std::time::Instant::now());
            std::thread::spawn(|| {
                crate::system::helper(&["modem", "gps-on"]);
            });
        }
    }
    let f = std::path::Path::new("/run/cheip-gnss/nmea");
    // a fix older than half a minute is not where the phone is now
    let fresh = std::fs::metadata(f).and_then(|m| m.modified()).ok().and_then(|t| t.elapsed().ok()).is_some_and(|e| e.as_secs() < 30);
    if !fresh {
        return None;
    }
    nmea_fix(&std::fs::read_to_string(f).ok()?)
}

/// latitude and longitude of a GGA (with a fix) or RMC (valid) sentence
pub fn nmea_fix(line: &str) -> Option<(f64, f64)> {
    let p: Vec<&str> = line.trim().split(',').collect();
    let (lat, ns, lon, ew) = if p.first()?.ends_with("GGA") {
        if p.get(6)?.parse::<u32>().unwrap_or(0) == 0 {
            return None;
        }
        (p.get(2)?, p.get(3)?, p.get(4)?, p.get(5)?)
    } else if p.first()?.ends_with("RMC") {
        if *p.get(2)? != "A" {
            return None;
        }
        (p.get(3)?, p.get(4)?, p.get(5)?, p.get(6)?)
    } else {
        return None;
    };
    let deg = |v: &str, d: usize| -> Option<f64> {
        let whole: f64 = v.get(..d)?.parse().ok()?;
        let min: f64 = v.get(d..)?.parse().ok()?;
        Some(whole + min / 60.0)
    };
    let mut la = deg(lat, 2)?;
    let mut lo = deg(lon, 3)?;
    if *ns == "S" {
        la = -la;
    }
    if *ew == "W" {
        lo = -lo;
    }
    Some((la, lo))
}

#[cfg(test)]
mod gnss_tests {
    #[test]
    fn reads_a_fix() {
        let (la, lo) = super::nmea_fix("$GPGGA,123519,4543.530,N,00837.740,E,1,08,0.9,545.4,M,46.9,M,,*47").unwrap();
        assert!((la - 45.7255).abs() < 1e-3 && (lo - 8.629).abs() < 1e-3);
        assert!(super::nmea_fix("$GPGGA,,,,,,0,,,,,,,,*66").is_none());
        assert!(super::nmea_fix("$GPRMC,,V,,,,,,,,,,N*53").is_none());
    }
}

#[derive(Clone, Debug, PartialEq)]
pub struct Call {
    pub path: String,
    pub number: String,
    pub incoming: bool,
    pub state: String,
}

pub fn call_from(path: &str, kv: &HashMap<String, String>) -> Call {
    let get = |k: &str| kv.get(k).cloned().unwrap_or_default();
    Call {
        path: path.to_string(),
        number: get("call.properties.number"),
        incoming: get("call.properties.direction") == "incoming",
        state: get("call.properties.state"),
    }
}

pub fn calls() -> Vec<Call> {
    let Some(list) = mmcli(&["-m", "any", "--voice-list-calls"]) else { return vec![] };
    parse_paths(&list, "Call")
        .into_iter()
        .filter_map(|p| mmcli(&["-o", &p, "-K"]).map(|s| call_from(&p, &parse_kv(&s))))
        .collect()
}

/// Avvia una chiamata, restituisce il percorso D-Bus
pub fn dial(number: &str) -> Option<String> {
    if crate::calls::here() {
        return crate::calls::order(serde_json::json!({"do": "dial", "number": number})).is_empty().then(String::new);
    }
    let clean: String = number.chars().filter(|c| c.is_ascii_digit() || *c == '+' || *c == '*' || *c == '#').collect();
    if clean.is_empty() {
        return None;
    }
    let out = mmcli(&["-m", "any", &format!("--voice-create-call=number={clean}")])?;
    let path = parse_paths(&out, "Call").into_iter().next()?;
    mmcli(&["-o", &path, "--start"])?;
    Some(path)
}

pub fn accept(path: &str) -> bool {
    mmcli(&["-o", path, "--accept"]).is_some()
}

/// A keypad tone during the call (IVR menus)
pub fn dtmf(path: &str, tone: &str) -> bool {
    if crate::calls::here() {
        return crate::calls::order(serde_json::json!({"do": "tone", "tone": tone})).is_empty();
    }
    mmcli(&["-o", path, &format!("--send-dtmf={tone}")]).is_some()
}

/// Puts the active call on hold, or brings the held one back
/// (ModemManager: hold the active calls, take the held or waiting one)
pub fn hold_swap() {
    if crate::calls::here() {
        crate::calls::order(serde_json::json!({"do": "hold"}));
        return;
    }
    let _ = mmcli(&["-m", "any", "--voice-hold-and-accept"]);
}

/// Microphone off during a call
pub fn set_mic_mute(on: bool) {
    crate::voice::mute(on);
}

/// Loudspeaker or earpiece during a call
pub fn set_speaker(on: bool) {
    crate::voice::route(on);
}

pub fn hangup(path: &str) -> bool {
    mmcli(&["-o", path, "--hangup"]).is_some()
}

#[derive(Clone, Debug, PartialEq)]
pub struct Sms {
    pub path: String,
    pub number: String,
    pub text: String,
    /// RFC 3339 dal modem
    pub timestamp: String,
    pub outgoing: bool,
}

pub fn sms_from(path: &str, kv: &HashMap<String, String>) -> Sms {
    let get = |k: &str| kv.get(k).cloned().unwrap_or_default();
    Sms {
        path: path.to_string(),
        number: get("sms.content.number"),
        text: get("sms.content.text"),
        timestamp: get("sms.properties.timestamp"),
        outgoing: get("sms.properties.pdu-type") == "submit",
    }
}

/// SMS ricevuti completi presenti nel modem
pub fn received_sms() -> Vec<Sms> {
    let Some(list) = mmcli(&["-m", "any", "--messaging-list-sms"]) else { return vec![] };
    parse_paths(&list, "SMS")
        .into_iter()
        .filter_map(|p| {
            let kv = parse_kv(&mmcli(&["-s", &p, "-K"])?);
            (kv.get("sms.properties.state").map(String::as_str) == Some("received")).then(|| sms_from(&p, &kv))
        })
        .collect()
}

pub fn delete_sms(path: &str) {
    mmcli(&["-m", "any", &format!("--messaging-delete-sms={path}")]);
}

/// mmcli separa i campi con la virgola e usa gli apici per i valori:
/// gli apici nel testo diventano apostrofi tipografici
pub fn sms_create_arg(number: &str, text: &str) -> String {
    let text = text.replace('\'', "\u{2019}");
    let number: String = number.chars().filter(|c| c.is_ascii_digit() || *c == '+').collect();
    format!("--messaging-create-sms=text='{text}',number='{number}'")
}

pub fn send_sms(number: &str, text: &str) -> bool {
    send_sms_retry(number, text, 1, std::time::Duration::ZERO)
}

/// Sends an SMS; when that fails (a network that drops the phone every minute
/// or two) the same message goes out again after a pause, up to `tries` times.
/// One SMS object is made and reused; it is deleted if every try fails.
pub fn send_sms_retry(number: &str, text: &str, tries: u32, pause: std::time::Duration) -> bool {
    let Some(out) = mmcli(&["-m", "any", &sms_create_arg(number, text)]) else { return false };
    let Some(path) = parse_paths(&out, "SMS").into_iter().next() else { return false };
    for i in 0..tries.max(1) {
        if i > 0 {
            std::thread::sleep(pause);
        }
        if mmcli(&["-s", &path, "--send"]).is_some() {
            return true;
        }
    }
    delete_sms(&path);
    false
}

#[cfg(test)]
mod tests {
    use super::*;

    const MODEM: &str = "modem.generic.state                          : registered
modem.generic.signal-quality.value           : 67
modem.generic.access-technologies.value[1]   : lte
modem.3gpp.operator-name                     : TIM";

    #[test]
    fn modem_status() {
        let s = status_from(&parse_kv(MODEM));
        assert_eq!(s.operator, "TIM");
        assert_eq!(s.signal, 67);
        assert_eq!(s.state, "registered");
        assert_eq!(s.tech, "lte");
    }

    #[test]
    fn call_and_paths() {
        let list = "    /org/freedesktop/ModemManager1/Call/3 incoming (ringing-in)\n";
        assert_eq!(parse_paths(list, "Call"), vec!["/org/freedesktop/ModemManager1/Call/3"]);
        let kv = parse_kv("call.properties.number    : +393331234567\ncall.properties.direction : incoming\ncall.properties.state     : ringing-in");
        let c = call_from("/x", &kv);
        assert!(c.incoming);
        assert_eq!(c.state, "ringing-in");
        assert_eq!(c.number, "+393331234567");
    }

    #[test]
    fn sms_parse_and_escape() {
        let kv = parse_kv("sms.content.number : +39333\nsms.content.text : Ci vediamo alle 8 : ok\nsms.properties.pdu-type : deliver\nsms.properties.timestamp : 2026-11-25T22:47:00+01:00");
        let s = sms_from("/s", &kv);
        assert_eq!(s.text, "Ci vediamo alle 8 : ok");
        assert!(!s.outgoing);
        assert_eq!(sms_create_arg("+39 333-1", "l'ora"), "--messaging-create-sms=text='l\u{2019}ora',number='+393331'");
    }

    #[test]
    fn sms_accents_come_back() {
        // what mmcli -K prints for "café à ü ñ, 5 € "ok"\n" (the euro sign is three bytes)
        let kv = parse_kv("sms.content.text : caf\\303\\251 \\303\\240 \\303\\274 \\303\\261, 5 \\342\\202\\254 \\\"ok\\\"\\nline2 back\\\\slash");
        assert_eq!(kv["sms.content.text"], "café à ü ñ, 5 € \"ok\"\nline2 back\\slash");
        assert_eq!(unescape("plain text"), "plain text");
        assert_eq!(unescape("end\\"), "end\\");
        // an octal escape followed by a digit: \0401 is a space then "1"
        assert_eq!(unescape("a\\0401"), "a 1");
    }
}

/// Mobile data: NetworkManager needs a mobile connection with the operator's
/// APN. Made once, from the operator code of the SIM and the public list of
/// APNs (mobile-broadband-provider-info): nothing to type for the owner
pub fn ensure_data_connection() -> bool {
    let have = Command::new("nmcli")
        .args(["-t", "-f", "NAME", "connection", "show"])
        .output()
        .map(|o| String::from_utf8_lossy(&o.stdout).lines().any(|l| l.trim() == "Mobile data"))
        .unwrap_or(false);
    let kv = mmcli(&["-m", "any", "-K"]).map(|s| parse_kv(&s)).unwrap_or_default();
    let sim = kv
        .get("modem.generic.sim")
        .and_then(|s| mmcli(&["-i", s, "-K"]))
        .map(|s| parse_kv(&s))
        .unwrap_or_default();
    let code = carrier(&sim, &kv);
    if have {
        // another operator's SIM went in: its own APN, not the old one's
        let made_for = Command::new("nmcli")
            .args(["-g", "gsm.sim-operator-id", "connection", "show", "Mobile data"])
            .output()
            .map(|o| String::from_utf8_lossy(&o.stdout).trim().to_string())
            .unwrap_or_default();
        if code.is_empty() || made_for.is_empty() || made_for == code {
            return true;
        }
        let _ = Command::new("nmcli").args(["connection", "delete", "Mobile data"]).output();
    }
    if code.is_empty() {
        // no SIM read yet (its PIN, no network): made the next time, or it
        // would stay without the operator's APN for good
        return false;
    }
    let args = connection_args(&apn_for(&code).unwrap_or_default(), &code);
    Command::new("nmcli").args(&args).output().map(|o| o.status.success()).unwrap_or(false)
}

/// The operator code of the SIM. The network's own is the same only at home:
/// abroad it is another operator, with another APN
fn carrier(sim: &HashMap<String, String>, modem: &HashMap<String, String>) -> String {
    let get = |kv: &HashMap<String, String>, k: &str| kv.get(k).cloned().filter(|v| v != "--").unwrap_or_default();
    let own = get(sim, "sim.properties.operator-code");
    if own.is_empty() && get(modem, "modem.3gpp.registration-state") == "home" {
        return get(modem, "modem.3gpp.operator-code");
    }
    own
}

fn connection_args(apn: &Apn, code: &str) -> Vec<String> {
    let mut args = vec!["connection", "add", "type", "gsm", "ifname", "*", "con-name", "Mobile data", "connection.autoconnect", "yes"];
    for (key, value) in [("apn", &apn.name), ("gsm.username", &apn.user), ("gsm.password", &apn.password)] {
        if !value.is_empty() {
            args.extend([key, value.as_str()]);
        }
    }
    if !code.is_empty() {
        args.extend(["gsm.sim-operator-id", code]);
    }
    args.into_iter().map(String::from).collect()
}

/// An operator's internet access: some ask for a name and a password too, the
/// same for everybody
#[derive(Debug, Default, PartialEq)]
pub struct Apn {
    pub name: String,
    pub user: String,
    pub password: String,
}

/// The internet APN of an operator (MCC+MNC, "22201") from
/// serviceproviders.xml; the first one marked for internet, or the first one
pub fn apn_for(code: &str) -> Option<Apn> {
    if code.len() < 5 || !code.is_ascii() {
        return None;
    }
    let (mcc, mnc) = code.split_at(3);
    let xml = std::fs::read_to_string("/usr/share/mobile-broadband-provider-info/serviceproviders.xml").ok()?;
    apn_in(&xml, mcc, mnc)
}

pub fn apn_in(xml: &str, mcc: &str, mnc: &str) -> Option<Apn> {
    let mnc_alt = mnc.trim_start_matches('0');
    for prov in xml.split("<provider").skip(1) {
        let prov = prov.split("</provider>").next().unwrap_or("");
        let Some(gsm) = prov.split("<gsm>").nth(1).and_then(|s| s.split("</gsm>").next()) else { continue };
        let matches = gsm.split("<network-id").skip(1).any(|n| {
            let get = |k: &str| n.split(&format!("{k}=\"")).nth(1).and_then(|v| v.split('"').next()).unwrap_or("");
            get("mcc") == mcc && (get("mnc") == mnc || get("mnc").trim_start_matches('0') == mnc_alt)
        });
        if !matches {
            continue;
        }
        let apns: Vec<&str> = gsm.split("<apn ").skip(1).collect();
        let pick = apns.iter().find(|a| a.contains("<usage type=\"internet\"")).or(apns.first())?;
        let pick = pick.split("</apn>").next().unwrap_or("");
        let plain = |s: &str| {
            s.trim().replace("&lt;", "<").replace("&gt;", ">").replace("&quot;", "\"").replace("&apos;", "'").replace("&amp;", "&")
        };
        let inside = |tag: &str| {
            pick.split(&format!("<{tag}>")).nth(1).and_then(|v| v.split(&format!("</{tag}>")).next()).map(plain).unwrap_or_default()
        };
        return pick.split("value=\"").nth(1).and_then(|v| v.split('"').next()).map(|v| Apn {
            name: plain(v),
            user: inside("username"),
            password: inside("password"),
        });
    }
    None
}

#[cfg(test)]
mod apn_tests {
    #[test]
    fn finds_internet_apn() {
        let xml = r#"<serviceproviders><country code="it">
            <provider><name>CDMA Only</name><cdma><sid value="1"/></cdma></provider>
            <provider><name>TIM</name><gsm>
            <network-id mcc="222" mnc="01"/>
            <apn value="wap.tim.it"><usage type="wap"/></apn>
            <apn value="ibox.tim.it"><usage type="internet"/></apn></gsm></provider>
            <provider><name>Iliad</name><gsm><network-id mcc="222" mnc="50"/><apn value="iliad"><usage type="internet"/></apn></gsm></provider>
            </country></serviceproviders>"#;
        assert_eq!(super::apn_in(xml, "222", "01").map(|a| a.name).as_deref(), Some("ibox.tim.it"));
        assert_eq!(super::apn_in(xml, "222", "50").map(|a| a.name).as_deref(), Some("iliad"));
        assert_eq!(super::apn_in(xml, "222", "99"), None);
    }

    #[test]
    fn carrier_login_goes_along() {
        let xml = r#"<provider><name>Wind</name><gsm><network-id mcc="202" mnc="09"/>
            <apn value="mms.example"><usage type="mms"/><username>wrong</username></apn>
            <apn value="gint.b-online.gr"><usage type="internet"/><username>web</username><password>a&amp;b</password></apn>
            </gsm></provider>"#;
        let apn = super::apn_in(xml, "202", "09").unwrap();
        assert_eq!((apn.name.as_str(), apn.user.as_str(), apn.password.as_str()), ("gint.b-online.gr", "web", "a&b"));
        let args = super::connection_args(&apn, "");
        assert!(args.ends_with(&["apn", "gint.b-online.gr", "gsm.username", "web", "gsm.password", "a&b"].map(String::from)));
        // nothing for a carrier without a login, or one that is not in the list
        let plain = super::Apn { name: "internet".into(), ..Default::default() };
        assert!(super::connection_args(&plain, "").ends_with(&["apn".to_string(), "internet".to_string()]));
        assert!(super::connection_args(&Default::default(), "").ends_with(&["yes".to_string()]));
        assert!(super::connection_args(&plain, "20205").ends_with(&["gsm.sim-operator-id".to_string(), "20205".to_string()]));
    }

    #[test]
    fn carrier_is_the_sims_not_the_network_it_roams_on() {
        let kv = |s: &str| super::parse_kv(s);
        let abroad = kv("modem.3gpp.operator-code : 22210\nmodem.3gpp.registration-state : roaming");
        assert_eq!(super::carrier(&kv("sim.properties.operator-code : 20205"), &abroad), "20205");
        // a SIM that does not say: the network, but only at home
        assert_eq!(super::carrier(&kv("sim.properties.operator-code : --"), &abroad), "");
        let home = kv("modem.3gpp.operator-code : 20205\nmodem.3gpp.registration-state : home");
        assert_eq!(super::carrier(&kv(""), &home), "20205");
        assert_eq!(super::carrier(&kv(""), &kv("modem.3gpp.operator-code : --")), "");
    }
}
