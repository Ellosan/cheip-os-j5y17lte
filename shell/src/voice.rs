//! Call audio. The modem hands the call to the ADSP (CS voice); q6voice
//! routes it to the codec on SLIMBUS_0 and takes the mic back from it. The
//! voice front end only runs while its PCM is open, so cheip-voice holds the
//! playback and capture streams open for the length of the call.

use std::process::{Child, Command};
use std::sync::Mutex;

static HOLDER: Mutex<Option<Child>> = Mutex::new(None);

const COMMON: &[(&str, &str)] = &[
    // DSP: voice to the codec port, codec port to voice
    ("SLIMBUS_0_RX Voice Mixer CS-Voice", "1"),
    ("CS-Voice Capture Mixer SLIMBUS_0_TX", "1"),
    // Codec: the SLIMbus channels of AIF1, both ways
    ("SLIM RX1 MUX", "AIF1_PB"),
    ("SLIM RX2 MUX", "AIF1_PB"),
    ("AIF1_CAP Mixer SLIM TX1", "1"),
    ("AIF1_CAP Mixer SLIM TX2", "1"),
    ("SLIM TX1 MUX", "DEC1"),
    ("SLIM TX2 MUX", "DEC2"),
    ("RX1 Digital Volume", "84"),
    ("RX2 Digital Volume", "84"),
    ("DEC1 Volume", "84"),
    ("DEC2 Volume", "84"),
    ("ADC1 Volume", "6"),
];

const MIC_ON: &[(&str, &str)] = &[("DEC1 MUX", "ADC1"), ("DEC2 MUX", "ADC1")];
const MIC_OFF: &[(&str, &str)] = &[("DEC1 MUX", "ZERO"), ("DEC2 MUX", "ZERO")];

const EARPIECE_ON: &[(&str, &str)] = &[
    ("RX1 MIX1 INP1", "RX1"),
    ("RX1 MIX1 INP2", "RX2"),
    ("CLASS_H_DSM MUX", "RX_HPHL"),
    ("DAC1 Switch", "1"),
];
const EARPIECE_OFF: &[(&str, &str)] = &[("DAC1 Switch", "0"), ("RX1 MIX1 INP1", "ZERO"), ("RX1 MIX1 INP2", "ZERO")];

const SPEAKER_ON: &[(&str, &str)] = &[
    ("RX3 MIX1 INP1", "RX1"),
    ("RX3 MIX1 INP2", "RX2"),
    ("RX3 Digital Volume", "78"),
    ("CLASS_H_DSM MUX", "RX_SPKR"),
    ("SPK DRV Volume", "7"),
    ("SPK DAC Switch", "1"),
];
const SPEAKER_OFF: &[(&str, &str)] = &[("SPK DAC Switch", "0"), ("RX3 MIX1 INP1", "ZERO"), ("RX3 MIX1 INP2", "ZERO")];

const STOP: &[(&str, &str)] = &[
    ("SLIMBUS_0_RX Voice Mixer CS-Voice", "0"),
    ("CS-Voice Capture Mixer SLIMBUS_0_TX", "0"),
];

const SDM_COMMON: &[(&str, &str)] = &[
    ("CS-Voice Capture Mixer LPI_MI2S_TX_3", "1"),
    ("Digital CIC1 MUX", "AMIC"),
    ("Digital DEC1 MUX", "ADC1"),
    ("ADC1 Volume", "5"),
    ("Digital TX1 Digital Volume", "96"),
    ("Digital RX1 Mute Switch", "0"),
    ("Digital RX1 Digital Volume", "88"),
];
const SDM_MIC_ON: &[(&str, &str)] = &[("Digital DEC1 MUX", "ADC1")];
const SDM_MIC_OFF: &[(&str, &str)] = &[("Digital DEC1 MUX", "ZERO")];
const SDM_EARPIECE_ROUTE: &[(&str, &str)] = &[
    ("PRI_MI2S_RX Voice Mixer CS-Voice", "0"),
    ("LPI_MI2S_RX_0 Voice Mixer CS-Voice", "1"),
    ("Digital RX1 MIX1 INP1", "RX1"),
    ("EAR_S", "Switch"),
];
const SDM_SPEAKER_ROUTE: &[(&str, &str)] = &[
    ("EAR_S", "ZERO"),
    ("LPI_MI2S_RX_0 Voice Mixer CS-Voice", "0"),
    ("PRI_MI2S_RX Voice Mixer CS-Voice", "1"),
    ("Speaker Volume", "6"),
    ("Digital Volume", "96"),
];
const SDM_STOP: &[(&str, &str)] = &[
    ("EAR_S", "ZERO"),
    ("PRI_MI2S_RX Voice Mixer CS-Voice", "0"),
    ("LPI_MI2S_RX_0 Voice Mixer CS-Voice", "0"),
    ("CS-Voice Capture Mixer LPI_MI2S_TX_3", "0"),
    ("PRI_MI2S_RX Audio Mixer MultiMedia1", "1"),
];

/// True only when both SDM660 LPI_MI2S CS-Voice mixer controls are present.
pub fn has_sdm660_voice_controls(scontrols: &str) -> bool {
    scontrols.contains("LPI_MI2S_RX_0 Voice Mixer CS-Voice")
        && scontrols.contains("CS-Voice Capture Mixer LPI_MI2S_TX_3")
}

fn is_sdm_voice(card: u32) -> bool {
    Command::new("amixer")
        .args(["-c", &card.to_string(), "scontrols"])
        .output()
        .map(|o| has_sdm660_voice_controls(&String::from_utf8_lossy(&o.stdout)))
        .unwrap_or(false)
}

/// Card and device of the CS-Voice front end, from /proc/asound/pcm
/// ("00-04: CS-Voice (*) :  : playback 1 : capture 1")
pub fn voice_pcm(list: &str) -> Option<(u32, u32)> {
    let line = list.lines().find(|l| l.contains("CS-Voice"))?;
    let (c, d) = line.split(':').next()?.trim().split_once('-')?;
    Some((c.parse().ok()?, d.parse().ok()?))
}

fn cset(card: u32, list: &[(&str, &str)]) {
    // one amixer for the whole list (stdin batch), so a route change is quick
    let mut script = String::new();
    for (name, val) in list {
        script.push_str(&format!("cset name='{name}' {val}\n"));
    }
    if let Ok(mut child) = Command::new("amixer")
        .args(["-q", "-c", &card.to_string(), "-s"])
        .stdin(std::process::Stdio::piped())
        .stderr(std::process::Stdio::null())
        .spawn()
    {
        if let Some(mut stdin) = child.stdin.take() {
            use std::io::Write;
            let _ = stdin.write_all(script.as_bytes());
        }
        let _ = child.wait();
    }
}

fn pcm() -> Option<(u32, u32)> {
    voice_pcm(&std::fs::read_to_string("/proc/asound/pcm").ok()?)
}

// Galaxy J5 (2017): the voice goes from the modem to the codec by itself, in
// a mixer the kernel opens with one switch. It needs the clock of the sound
// card, which runs while something plays and records: silence, and a recording
// thrown away. Gains from Samsung's own call profiles for this phone.
const J5_ON: &[(&str, &str)] = &[
    ("Mono Mix Mode", "L"),
    ("DAC Playback Volume", "127,127"),
    ("DAC Playback Switch", "on"),
    ("Voice Call Switch", "on"),
];
const J5_EARPIECE: &[(&str, &str)] = &[
    ("Speaker Switch", "off"),
    ("Headphone Playback Switch", "off"),
    ("Earpiece Playback Volume", "2"),
    ("Earpiece Playback Switch", "on"),
    ("Main Mic Boost", "1"),
    ("Main Mic Volume", "16"),
    ("Capture Volume", "127,127"),
];
const J5_SPEAKER: &[(&str, &str)] = &[
    ("Earpiece Playback Switch", "off"),
    ("Headphone Playback Switch", "off"),
    ("Speaker Switch", "on"),
    ("Main Mic Boost", "1"),
    ("Main Mic Volume", "13"),
    ("Capture Volume", "129,129"),
];
const J5_HEADSET: &[(&str, &str)] = &[
    ("Earpiece Playback Switch", "off"),
    ("Speaker Switch", "off"),
    ("Headphone Playback Switch", "on"),
    ("Headset Mic Boost", "1"),
    ("Headset Mic Volume", "11"),
    ("Capture Volume", "133,133"),
];
// as j5-audio-defaults leaves them at start
const J5_OFF: &[(&str, &str)] = &[
    ("Voice Call Switch", "off"),
    ("Mono Mix Mode", "Disable"),
    ("DAC Playback Volume", "126,126"),
    ("Earpiece Playback Switch", "off"),
    ("Headphone Playback Switch", "on"),
    ("Speaker Switch", "on"),
    ("Main Mic Capture Switch", "on"),
    ("Main Mic Boost", "2"),
    ("Main Mic Volume", "11"),
    ("Headset Mic Capture Switch", "off"),
    ("Headset Mic Boost", "2"),
    ("Headset Mic Volume", "11"),
];

struct J5 {
    /// which call: an older watcher that still runs stops by itself
    turn: u32,
    on: bool,
    speaker: bool,
    muted: bool,
    level: i32,
}

static J5_NOW: Mutex<J5> = Mutex::new(J5 { turn: 0, on: false, speaker: false, muted: false, level: 4 });

fn j5() -> bool {
    crate::calls::here()
}

fn j5_headset() -> bool {
    Command::new("amixer")
        .args(["-c", "0", "cget", "iface=CARD,name='Headphone Jack'"])
        .output()
        .is_ok_and(|o| String::from_utf8_lossy(&o.stdout).contains("values=on"))
}

/// (what the modem is told, the mixer). A headset goes before the earpiece,
/// the loudspeaker button before both
fn j5_way(speaker: bool, headset: bool) -> (&'static str, &'static [(&'static str, &'static str)]) {
    match (speaker, headset) {
        (true, _) => ("speaker", J5_SPEAKER),
        (_, true) => ("headset", J5_HEADSET),
        _ => ("earpiece", J5_EARPIECE),
    }
}

fn j5_apply(headset: bool) {
    let (path, mixer, muted, level) = {
        let n = J5_NOW.lock().unwrap();
        if !n.on {
            return;
        }
        let (path, mixer) = j5_way(n.speaker, headset);
        (path, mixer, n.muted, n.level)
    };
    cset(0, mixer);
    // muted twice: the modem's own switch, and nothing from the microphone
    cset(0, &[
        ("Main Mic Capture Switch", if muted || path == "headset" { "off" } else { "on" }),
        ("Headset Mic Capture Switch", if !muted && path == "headset" { "on" } else { "off" }),
    ]);
    crate::calls::order(serde_json::json!({"do": "sound", "path": path, "volume": level, "muted": muted}));
}

fn j5_start(speaker: bool) {
    let turn = {
        let mut n = J5_NOW.lock().unwrap();
        n.speaker = speaker;
        if n.on {
            drop(n);
            return j5_apply(j5_headset());
        }
        n.on = true;
        n.muted = false;
        n.turn += 1;
        n.turn
    };
    std::thread::spawn(move || {
        let raw = ["-t", "raw", "-f", "S16_LE", "-r", "48000", "-c", "2"];
        let run = |bin: &str, dev: &str, file: &str| {
            Command::new(bin)
                .args(["-q", "-D", dev])
                .args(raw)
                .arg(file)
                .stdout(std::process::Stdio::null())
                .stderr(std::process::Stdio::null())
                .spawn()
                .ok()
        };
        let (mut out, mut inp): (Option<Child>, Option<Child>) = (None, None);
        let mut headset = j5_headset();
        cset(0, J5_ON);
        j5_apply(headset);
        while { let n = J5_NOW.lock().unwrap(); n.on && n.turn == turn } {
            // the card may still be busy (the ringtone, a video): again
            // a moment later
            if !out.as_mut().is_some_and(|c| matches!(c.try_wait(), Ok(None))) {
                out = run("aplay", "default", "/dev/zero");
            }
            if !inp.as_mut().is_some_and(|c| matches!(c.try_wait(), Ok(None))) {
                inp = run("arecord", "hw:0,0", "/dev/null");
            }
            // a headset plugged in or out during the call
            let h = j5_headset();
            if h != headset {
                headset = h;
                j5_apply(headset);
            }
            for _ in 0..5 {
                std::thread::sleep(std::time::Duration::from_millis(200));
                if !J5_NOW.lock().unwrap().on {
                    break;
                }
            }
        }
        for mut c in [out, inp].into_iter().flatten() {
            let _ = c.kill();
            let _ = c.wait();
        }
        // not if the next call has begun meanwhile
        if !J5_NOW.lock().unwrap().on {
            cset(0, J5_OFF);
        }
    });
}

/// The volume keys during a call (0 to 5). Gives the new level
pub fn louder(dir: i32) -> i32 {
    let level = {
        let mut n = J5_NOW.lock().unwrap();
        n.level = (n.level + dir).clamp(0, 5);
        n.level
    };
    std::thread::spawn(move || crate::calls::order(serde_json::json!({"do": "sound", "volume": level})));
    level
}

/// Call audio on, through the earpiece or the loudspeaker. Safe to call again.
pub fn start(speaker: bool) {
    if j5() {
        return j5_start(speaker);
    }
    let Some((card, dev)) = pcm() else { return };
    let mut h = HOLDER.lock().unwrap();
    if let Some(c) = h.as_mut() {
        if matches!(c.try_wait(), Ok(None)) {
            drop(h);
            route(speaker);
            return;
        }
    }
    if is_sdm_voice(card) {
        cset(card, SDM_COMMON);
        cset(card, if speaker { SDM_SPEAKER_ROUTE } else { SDM_EARPIECE_ROUTE });
    } else {
        cset(card, COMMON);
        cset(card, MIC_ON);
        cset(card, if speaker { EARPIECE_OFF } else { SPEAKER_OFF });
        cset(card, if speaker { SPEAKER_ON } else { EARPIECE_ON });
    }
    let bin = if std::path::Path::new("/usr/libexec/cheip/voice-hold").exists() {
        "/usr/libexec/cheip/voice-hold"
    } else {
        "/usr/libexec/cheip-voice"
    };
    *h = Command::new(bin).arg(format!("hw:{card},{dev}")).spawn().ok();
}

/// Earpiece or loudspeaker during the call
pub fn route(speaker: bool) {
    if j5() {
        J5_NOW.lock().unwrap().speaker = speaker;
        return j5_apply(j5_headset());
    }
    let Some((card, _)) = pcm() else { return };
    if is_sdm_voice(card) {
        cset(card, if speaker { SDM_SPEAKER_ROUTE } else { SDM_EARPIECE_ROUTE });
    } else if speaker {
        cset(card, EARPIECE_OFF);
        cset(card, SPEAKER_ON);
    } else {
        cset(card, SPEAKER_OFF);
        cset(card, EARPIECE_ON);
    }
}

pub fn mute(on: bool) {
    if j5() {
        J5_NOW.lock().unwrap().muted = on;
        return j5_apply(j5_headset());
    }
    let Some((card, _)) = pcm() else { return };
    if is_sdm_voice(card) {
        cset(card, if on { SDM_MIC_OFF } else { SDM_MIC_ON });
    } else {
        cset(card, if on { MIC_OFF } else { MIC_ON });
    }
}

pub fn stop() {
    if j5() {
        // its own thread closes the streams and puts the mixer back
        J5_NOW.lock().unwrap().on = false;
        return;
    }
    if let Some(mut c) = HOLDER.lock().unwrap().take() {
        let _ = c.kill();
        let _ = c.wait();
    }
    let Some((card, _)) = pcm() else { return };
    if is_sdm_voice(card) {
        cset(card, SDM_STOP);
    } else {
        cset(card, STOP);
        cset(card, EARPIECE_OFF);
        cset(card, SPEAKER_OFF);
        cset(card, MIC_OFF);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn finds_voice_pcm() {
        let l = "00-00: MultiMedia1 (*) :  : playback 1\n00-01: MultiMedia2 (*) :  : capture 1\n00-04: CS-Voice (*) :  : playback 1 : capture 1\n";
        assert_eq!(voice_pcm(l), Some((0, 4)));
        assert_eq!(voice_pcm("00-00: MultiMedia1 (*) :  : playback 1\n"), None);
    }

    #[test]
    fn j5_sound_goes_one_way_at_a_time() {
        for (speaker, headset, path, on) in [
            (false, false, "earpiece", "Earpiece Playback Switch"),
            (false, true, "headset", "Headphone Playback Switch"),
            (true, true, "speaker", "Speaker Switch"),
        ] {
            let (p, m) = j5_way(speaker, headset);
            assert_eq!(p, path);
            let open: Vec<&str> = m.iter().filter(|(_, v)| *v == "on").map(|(n, _)| *n).collect();
            assert_eq!(open, [on]);
            assert_eq!(m.iter().filter(|(_, v)| *v == "off").count(), 2);
            // everything a call changes is put back after it
            for (n, _) in m.iter().chain(J5_ON).filter(|(n, _)| *n != "Earpiece Playback Volume" && *n != "Capture Volume" && *n != "DAC Playback Switch") {
                assert!(J5_OFF.iter().any(|(o, _)| o == n), "{n} stays changed");
            }
        }
    }

    #[test]
    fn detects_sdm660_voice_controls_only_when_both_exist() {
        let sdm = "Simple mixer control 'LPI_MI2S_RX_0 Voice Mixer CS-Voice',0\nSimple mixer control 'CS-Voice Capture Mixer LPI_MI2S_TX_3',0\n";
        let lumia = "Simple mixer control 'SLIMBUS_0_RX Voice Mixer CS-Voice',0\nSimple mixer control 'CS-Voice Capture Mixer SLIMBUS_0_TX',0\n";
        let partial = "Simple mixer control 'LPI_MI2S_RX_0 Voice Mixer CS-Voice',0\n";
        assert!(has_sdm660_voice_controls(sdm));
        assert!(!has_sdm660_voice_controls(lumia));
        assert!(!has_sdm660_voice_controls(partial));
    }
}
