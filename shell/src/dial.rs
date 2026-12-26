//! Phone numbers across countries: the country code in front of a number
//! typed as at home, and the same number written in two ways

use std::sync::atomic::{AtomicU32, Ordering};

/// Country calling codes for the new-contact picker
pub const COUNTRIES: &[(&str, &str, &str)] = &[
    ("IT", "Italy", "+39"), ("FR", "France", "+33"), ("DE", "Germany", "+49"), ("ES", "Spain", "+34"),
    ("PT", "Portugal", "+351"), ("GB", "United Kingdom", "+44"), ("IE", "Ireland", "+353"), ("CH", "Switzerland", "+41"),
    ("AT", "Austria", "+43"), ("BE", "Belgium", "+32"), ("NL", "Netherlands", "+31"), ("LU", "Luxembourg", "+352"),
    ("DK", "Denmark", "+45"), ("SE", "Sweden", "+46"), ("NO", "Norway", "+47"), ("FI", "Finland", "+358"),
    ("PL", "Poland", "+48"), ("CZ", "Czechia", "+420"), ("SK", "Slovakia", "+421"), ("HU", "Hungary", "+36"),
    ("RO", "Romania", "+40"), ("BG", "Bulgaria", "+359"), ("GR", "Greece", "+30"), ("HR", "Croatia", "+385"),
    ("SI", "Slovenia", "+386"), ("RS", "Serbia", "+381"), ("AL", "Albania", "+355"), ("MT", "Malta", "+356"),
    ("SM", "San Marino", "+378"), ("VA", "Vatican City", "+39"), ("MC", "Monaco", "+377"), ("UA", "Ukraine", "+380"),
    ("MD", "Moldova", "+373"), ("RU", "Russia", "+7"), ("TR", "Turkey", "+90"), ("TN", "Tunisia", "+216"),
    ("MA", "Morocco", "+212"), ("DZ", "Algeria", "+213"), ("LY", "Libya", "+218"), ("EG", "Egypt", "+20"),
    ("SN", "Senegal", "+221"), ("NG", "Nigeria", "+234"), ("GH", "Ghana", "+233"), ("ZA", "South Africa", "+27"),
    ("US", "United States", "+1"), ("CA", "Canada", "+1"), ("MX", "Mexico", "+52"), ("BR", "Brazil", "+55"),
    ("AR", "Argentina", "+54"), ("CO", "Colombia", "+57"), ("PE", "Peru", "+51"), ("CL", "Chile", "+56"),
    ("CN", "China", "+86"), ("IN", "India", "+91"), ("PK", "Pakistan", "+92"), ("BD", "Bangladesh", "+880"),
    ("LK", "Sri Lanka", "+94"), ("PH", "Philippines", "+63"), ("JP", "Japan", "+81"), ("KR", "South Korea", "+82"),
    ("AU", "Australia", "+61"), ("NZ", "New Zealand", "+64"), ("AE", "United Arab Emirates", "+971"), ("SA", "Saudi Arabia", "+966"),
    ("IL", "Israel", "+972"), ("LB", "Lebanon", "+961"), ("JO", "Jordan", "+962"), ("IR", "Iran", "+98"),
    ("CY", "Cyprus", "+357"),
];

/// Mobile country codes (the first three digits of a SIM's operator) of the
/// countries above; one with two calling zones is there once per code
const MCC: &[(u32, &str)] = &[
    (202, "GR"), (204, "NL"), (206, "BE"), (208, "FR"), (212, "MC"), (214, "ES"), (216, "HU"), (219, "HR"),
    (220, "RS"), (222, "IT"), (225, "VA"), (226, "RO"), (228, "CH"), (230, "CZ"), (231, "SK"), (232, "AT"),
    (234, "GB"), (235, "GB"), (238, "DK"), (240, "SE"), (242, "NO"), (244, "FI"), (250, "RU"), (255, "UA"),
    (259, "MD"), (260, "PL"), (262, "DE"), (268, "PT"), (270, "LU"), (272, "IE"), (276, "AL"), (278, "MT"),
    (280, "CY"), (284, "BG"), (286, "TR"), (292, "SM"), (293, "SI"), (302, "CA"), (310, "US"), (311, "US"),
    (312, "US"), (313, "US"), (314, "US"), (315, "US"), (316, "US"), (334, "MX"), (404, "IN"), (405, "IN"),
    (410, "PK"), (413, "LK"), (415, "LB"), (416, "JO"), (420, "SA"), (424, "AE"), (425, "IL"), (430, "AE"),
    (431, "AE"), (432, "IR"), (440, "JP"), (441, "JP"), (450, "KR"), (460, "CN"), (461, "CN"), (470, "BD"),
    (505, "AU"), (515, "PH"), (530, "NZ"), (602, "EG"), (603, "DZ"), (604, "MA"), (605, "TN"), (606, "LY"),
    (608, "SN"), (620, "GH"), (621, "NG"), (655, "ZA"), (716, "PE"), (722, "AR"), (724, "BR"), (730, "CL"),
    (732, "CO"),
];

/// The country of the SIM, as its mobile country code (0: not read yet)
static SIM_MCC: AtomicU32 = AtomicU32::new(0);

/// The operator code of the SIM ("20205"), as soon as the modem gives it
pub fn set_sim(operator_code: &str) {
    if let Some(mcc) = operator_code.get(..3).and_then(|m| m.parse().ok()) {
        SIM_MCC.store(mcc, Ordering::Relaxed);
    }
}

pub fn sim_known() -> bool {
    SIM_MCC.load(Ordering::Relaxed) != 0
}

/// (country, calling code) for numbers typed without one: the SIM's country,
/// or without a SIM the one of the clock's time zone
pub fn home() -> Option<(&'static str, &'static str)> {
    let mcc = SIM_MCC.load(Ordering::Relaxed);
    let sim = MCC.iter().find(|(m, _)| *m == mcc).map(|(_, cc)| *cc);
    match sim {
        Some(cc) => of(cc),
        None => of(&crate::system::country_code()),
    }
}

fn of(cc: &str) -> Option<(&'static str, &'static str)> {
    COUNTRIES.iter().find(|(c, _, _)| *c == cc).map(|(c, _, d)| (*c, *d))
}

/// The number with the calling code in front. Untouched: one that has its
/// own, codes with * and #, names, and the short numbers (112, the operator's
/// helpline), which exist only as they are
pub fn full(number: &str, cc: &str, code: &str) -> String {
    let n: String = number.chars().filter(|c| !c.is_whitespace()).collect();
    let d = digits(&n);
    if n.starts_with('+') || n.starts_with("00") || d.len() < 7 || n.chars().any(|c| matches!(c, '*' | '#') || c.is_alphabetic()) {
        return n;
    }
    format!("{code}{}", trunk(&d, cc))
}

/// Without the digit dialled only inside the country (07… in the United
/// Kingdom is +44 7…). Italy, San Marino and the Vatican keep the zero
fn trunk<'a>(d: &'a str, cc: &str) -> &'a str {
    match cc {
        "IT" | "SM" | "VA" => d,
        "RU" if d.len() == 11 => d.strip_prefix('8').unwrap_or(d),
        "HU" => d.strip_prefix("06").unwrap_or(d),
        "US" | "CA" if d.len() == 11 => d.strip_prefix('1').unwrap_or(d),
        _ => d.strip_prefix('0').unwrap_or(d),
    }
}

fn digits(s: &str) -> String {
    s.chars().filter(|c| c.is_ascii_digit()).collect()
}

/// Is it a calling code? With one digit, two or three: no code is the
/// beginning of another
fn is_code(s: &str) -> bool {
    const TWO: &[&str] = &[
        "20", "27", "30", "31", "32", "33", "34", "36", "39", "40", "41", "43", "44", "45", "46", "47", "48", "49", "51", "52", "53",
        "54", "55", "56", "57", "58", "60", "61", "62", "63", "64", "65", "66", "81", "82", "84", "86", "90", "91", "92", "93", "94",
        "95", "98",
    ];
    match s.len() {
        1 => s == "1" || s == "7",
        2 => TWO.contains(&s),
        3 => !s.starts_with(['0', '1', '7']) && !TWO.contains(&&s[..2]),
        _ => false,
    }
}

/// The same phone, written as at home or with a country code ("+30 691…",
/// "0030691…", "691…")
pub fn same(a: &str, b: &str) -> bool {
    let intl = |s: &str| {
        let d = digits(s);
        if s.trim_start().starts_with('+') {
            return (true, d);
        }
        match d.strip_prefix("00") {
            Some(r) => (true, r.to_string()),
            None => (false, d),
        }
    };
    let ((ai, x), (bi, y)) = (intl(a), intl(b));
    // senders written in letters (a bank, the operator) have no digits: the
    // same name is the same sender, or each text made its own conversation
    if x.is_empty() && y.is_empty() {
        let (a, b) = (a.trim(), b.trim());
        return !a.is_empty() && a.eq_ignore_ascii_case(b);
    }
    if x.is_empty() || y.is_empty() {
        return false;
    }
    if x == y {
        return true;
    }
    if ai && bi {
        return false;
    }
    let tail = |long: &str, short: &str, least: usize| short.len() >= least && long.strip_suffix(short).is_some_and(is_code);
    // `whole` has its country code, `n` is as dialled at home
    let at_home = |whole: &str, n: &str| {
        tail(whole, n, 7)
            || n.strip_prefix('0').is_some_and(|n| tail(whole, n, 7))
            // Hungary dials 06, Russia 8
            || n.strip_prefix("06").is_some_and(|n| n.len() >= 7 && whole.strip_suffix(n) == Some("36"))
            || (n.len() == 11 && n.strip_prefix('8').is_some_and(|n| whole.strip_suffix(n) == Some("7")))
    };
    match (ai, bi) {
        (true, _) => at_home(&x, &y),
        (_, true) => at_home(&y, &x),
        // some networks give the code without its +: only sure on a long number
        _ => tail(&x, &y, 9) || tail(&y, &x, 9),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_number_typed_as_at_home() {
        assert_eq!(full("691 234 5678", "GR", "+30"), "+306912345678");
        assert_eq!(full("210 1234567", "GR", "+30"), "+302101234567");
        assert_eq!(full("07700 900123", "GB", "+44"), "+447700900123");
        assert_eq!(full("02 1234 5678", "IT", "+39"), "+390212345678");
        assert_eq!(full("06 20 123 4567", "HU", "+36"), "+36201234567");
        assert_eq!(full("+49 151 2345678", "GR", "+30"), "+491512345678");
        assert_eq!(full("0049 151 2345678", "GR", "+30"), "00491512345678");
        // emergencies, helplines and network codes stay as they are
        for n in ["112", "166", "13888", "*100#", ""] {
            assert_eq!(full(n, "GR", "+30"), n);
        }
    }

    #[test]
    fn the_same_number_in_every_country() {
        for (a, b) in [
            ("+30 691 234 5678", "6912345678"),
            ("0030 6912345678", "691-2345678"),
            ("306912345678", "6912345678"),
            ("+30 6912345678", "306912345678"),
            ("+44 7700 900123", "07700900123"),
            ("+39 02 1234567", "021234567"),
            ("+36 20 123 4567", "06201234567"),
            ("+7 912 345 67 89", "89123456789"),
            ("+1 212 555 1234", "2125551234"),
            ("+357 99 123456", "99123456"),
            ("Vodafone", "VODAFONE"),
        ] {
            assert!(same(a, b) && same(b, a), "{a} {b}");
        }
        for (a, b) in [
            ("+30 6912345678", "+39 6912345678"),
            ("6912345678", "6912345679"),
            ("+30 6912345678", "2345678"),
            ("112", "+30112"),
            ("Vodafone", "13888"),
            ("Vodafone", "Cosmote"),
            ("", ""),
        ] {
            assert!(!same(a, b) && !same(b, a), "{a} {b}");
        }
    }

    #[test]
    fn the_country_of_the_sim() {
        set_sim("20205");
        assert_eq!(home(), Some(("GR", "+30")));
        set_sim("");
        assert_eq!(home(), Some(("GR", "+30")));
        for (_, cc) in MCC {
            assert!(of(cc).is_some(), "{cc} not in the list");
        }
        for (cc, _, d) in COUNTRIES {
            assert!(is_code(&d[1..]), "{cc} {d}");
            assert!(MCC.iter().any(|(_, c)| c == cc), "{cc} without its SIM code");
        }
    }
}
