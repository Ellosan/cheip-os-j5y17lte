//! Contacts to and from a .vcf file (vCard 2.1, 3.0 and 4.0), the format
//! every phone and Google Contacts export.

use crate::store::{Contact, PhoneNumber};

/// Lines as they were before being folded: 3.0 continues on a line that
/// begins with a space, 2.1's quoted-printable after a "=" at the end
fn unfold(s: &str) -> Vec<String> {
    let mut out: Vec<String> = Vec::new();
    let mut soft = false;
    for l in s.lines() {
        let l = l.trim_end_matches('\r');
        match out.last_mut() {
            Some(last) if soft => {
                last.pop();
                last.push_str(l);
            }
            Some(last) if l.starts_with([' ', '\t']) => last.push_str(&l[1..]),
            _ => out.push(l.to_string()),
        }
        soft = out.last().is_some_and(|x| x.ends_with('=') && x.split(':').next().is_some_and(|h| h.to_uppercase().contains("QUOTED-PRINTABLE")));
    }
    out
}

fn quoted(s: &str) -> String {
    let b = s.as_bytes();
    let mut out = Vec::with_capacity(b.len());
    let mut i = 0;
    while i < b.len() {
        let hex = b.get(i + 1..i + 3).and_then(|h| std::str::from_utf8(h).ok()).and_then(|h| u8::from_str_radix(h, 16).ok());
        match (b[i], hex) {
            (b'=', Some(c)) => {
                out.push(c);
                i += 3;
            }
            (c, _) => {
                out.push(c);
                i += 1;
            }
        }
    }
    String::from_utf8_lossy(&out).into_owned()
}

/// The parts between ; with \; \, \\ and \n read
fn parts(v: &str) -> Vec<String> {
    let mut out = vec![String::new()];
    let mut it = v.chars();
    while let Some(c) = it.next() {
        match c {
            '\\' => match it.next() {
                Some('n' | 'N') => out.last_mut().unwrap().push(' '),
                Some(c) => out.last_mut().unwrap().push(c),
                None => {}
            },
            ';' => out.push(String::new()),
            c => out.last_mut().unwrap().push(c),
        }
    }
    out
}

fn tidy(s: &str) -> String {
    s.split_whitespace().collect::<Vec<_>>().join(" ")
}

pub fn read(text: &str) -> Vec<Contact> {
    let mut out = Vec::new();
    let (mut name, mut org, mut spelled): (String, String, String) = Default::default();
    let (mut numbers, mut favorite): (Vec<PhoneNumber>, bool) = (Vec::new(), false);
    for line in unfold(text) {
        let Some((head, value)) = line.split_once(':') else { continue };
        let head = head.to_uppercase();
        let mut h = head.split(';');
        // "item1.TEL" is TEL with a name for its label
        let key = h.next().unwrap_or("").rsplit('.').next().unwrap_or("").trim().to_string();
        let params: Vec<&str> = h.collect();
        let value = if params.iter().any(|p| p.contains("QUOTED-PRINTABLE")) { quoted(value) } else { value.to_string() };
        match key.as_str() {
            "BEGIN" => {
                name.clear();
                org.clear();
                spelled.clear();
                numbers.clear();
                favorite = false;
            }
            "FN" => name = tidy(&parts(&value).join(";")),
            "N" => {
                // family; given; middle; before; after
                let p = parts(&value);
                let at = |i: usize| p.get(i).cloned().unwrap_or_default();
                spelled = tidy(&[at(3), at(1), at(2), at(0), at(4)].join(" "));
            }
            "ORG" => org = tidy(&parts(&value).join(" ")),
            "X-FAVORITE" | "X-STARRED" => favorite = value.trim() == "1",
            "CATEGORIES" => favorite |= value.to_lowercase().contains("starred"),
            "TEL" => {
                let v = value.trim();
                let v = v.strip_prefix("tel:").unwrap_or(v).split(';').next().unwrap_or("");
                let number: String = v.chars().filter(|c| c.is_ascii_digit() || matches!(c, '+' | '*' | '#')).collect();
                let has = |w: &str| params.iter().any(|p| p.contains(w));
                let label = if has("CELL") || has("MOBILE") { "mobile" } else if has("HOME") { "home" } else if has("WORK") { "work" } else if params.is_empty() { "mobile" } else { "other" };
                if !number.is_empty() && !numbers.iter().any(|n: &PhoneNumber| crate::store::same_number(&n.number, &number)) {
                    numbers.push(PhoneNumber::new(&number, label));
                }
            }
            "END" if !numbers.is_empty() => {
                let shown = [&name, &spelled, &org].into_iter().find(|n| !n.is_empty()).cloned().unwrap_or_else(|| numbers[0].number.clone());
                let mut c = Contact::new(&shown, std::mem::take(&mut numbers));
                c.favorite = favorite;
                out.push(c);
            }
            _ => {}
        }
    }
    out
}

fn escape(s: &str) -> String {
    s.replace('\\', "\\\\").replace(';', "\\;").replace(',', "\\,").replace('\n', "\\n")
}

pub fn write(list: &[Contact]) -> String {
    let mut s = String::new();
    for c in list {
        let n = escape(&c.name);
        s.push_str(&format!("BEGIN:VCARD\r\nVERSION:3.0\r\nFN:{n}\r\nN:;{n};;;\r\n"));
        for p in &c.numbers {
            let t = match p.label.as_str() {
                "home" => "HOME",
                "work" => "WORK",
                "other" => "OTHER",
                _ => "CELL",
            };
            s.push_str(&format!("TEL;TYPE={t}:{}\r\n", p.number));
        }
        if c.favorite {
            s.push_str("X-FAVORITE:1\r\n");
        }
        s.push_str("END:VCARD\r\n");
    }
    s
}

/// The contacts of a file with those already here: a number known already
/// changes nothing but adds the contact's other numbers. (new, changed)
pub fn merge(have: &mut Vec<Contact>, new: Vec<Contact>) -> (usize, usize) {
    let (mut added, mut changed) = (0, 0);
    for c in new {
        match have.iter_mut().find(|h| c.numbers.iter().any(|n| h.has(&n.number))) {
            Some(h) => {
                let before = h.numbers.len();
                for n in c.numbers {
                    if !h.has(&n.number) {
                        h.numbers.push(n);
                    }
                }
                changed += (h.numbers.len() > before) as usize;
            }
            None => {
                have.push(c);
                added += 1;
            }
        }
    }
    have.sort_by_key(|c| c.name.to_lowercase());
    (added, changed)
}

pub fn is_vcf(name: &str) -> bool {
    let n = name.to_lowercase();
    n.ends_with(".vcf") || n.ends_with(".vcard")
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_samsung_file_with_greek_names() {
        // vCard 2.1 as Android writes it: quoted-printable, folded with "="
        let s = "BEGIN:VCARD\r\nVERSION:2.1\r\nN;CHARSET=UTF-8;ENCODING=QUOTED-PRINTABLE:=CE=A0=CE=B1=CF=80=CE=AC;=CE=\r\n=9C=CE=B1=CF=81=CE=AF=CE=B1;;;\r\nTEL;CELL;PREF:+30 694 123 4567\r\nTEL;HOME:210-1234567\r\nEND:VCARD\r\n";
        let v = read(s);
        assert_eq!(v.len(), 1);
        assert_eq!(v[0].name, "Μαρία Παπά");
        assert_eq!((v[0].numbers[0].number.as_str(), v[0].numbers[0].label.as_str()), ("+306941234567", "mobile"));
        assert_eq!((v[0].numbers[1].number.as_str(), v[0].numbers[1].label.as_str()), ("2101234567", "home"));
    }

    #[test]
    fn a_google_file() {
        let s = "BEGIN:VCARD\nVERSION:3.0\nFN:Γιώργος Κ.\nN:Κ.;Γιώργος;;;\nitem1.TEL;TYPE=WORK:2310 000\n 000\nitem1.X-ABLabel:Office\nPHOTO;ENCODING=b;TYPE=JPEG:/9j/4AAQ\n SkZJRg\nCATEGORIES:myContacts,starred\nEND:VCARD\nBEGIN:VCARD\nVERSION:3.0\nFN:No number\nEND:VCARD\nBEGIN:VCARD\nVERSION:4.0\nORG:Pizza\\, Pasta\nTEL;VALUE=uri;TYPE=\"voice,cell\":tel:+30-21-0000\nEND:VCARD\n";
        let v = read(s);
        assert_eq!(v.len(), 2);
        assert_eq!((v[0].name.as_str(), v[0].favorite, v[0].numbers[0].number.as_str(), v[0].numbers[0].label.as_str()), ("Γιώργος Κ.", true, "2310000000", "work"));
        assert_eq!((v[1].name.as_str(), v[1].numbers[0].number.as_str()), ("Pizza, Pasta", "+30210000"));
    }

    #[test]
    fn out_and_back() {
        let mut c = Contact::new("Νίκος; \\ ο, φίλος", vec![PhoneNumber::new("+306900000001", "mobile"), PhoneNumber::new("2100000002", "work")]);
        c.favorite = true;
        let v = read(&write(&[c.clone()]));
        assert_eq!((v[0].name.as_str(), v[0].favorite, v[0].numbers.len()), (c.name.as_str(), true, 2));
        assert_eq!(v[0].numbers[1].label, "work");
    }

    #[test]
    fn twice_the_same_file() {
        let file = "BEGIN:VCARD\nFN:A\nTEL:6900000001\nTEL:6900000002\nEND:VCARD\nBEGIN:VCARD\nFN:B\nTEL:6900000003\nEND:VCARD\n";
        let mut have = vec![Contact::new("Mine", vec![PhoneNumber::new("+306900000001", "mobile")])];
        assert_eq!(merge(&mut have, read(file)), (1, 1));
        assert_eq!(merge(&mut have, read(file)), (0, 0));
        assert_eq!((have.len(), have[1].name.as_str(), have[1].numbers.len()), (2, "Mine", 2));
    }

    #[test]
    fn nonsense_is_nothing() {
        assert!(read("").is_empty());
        assert!(read("END:VCARD\nTEL:=\n:::\n=\nBEGIN:VCARD\nTEL;X:abc\nEND:VCARD").is_empty());
    }
}
