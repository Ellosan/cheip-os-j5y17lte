//! Letters as people look for them: Άννα is under Α, and "ελενη" finds Ελένη.

/// Greek without accents and with one sigma; everything else as it is
fn greek(c: char) -> char {
    match c {
        'ά' => 'α',
        'έ' => 'ε',
        'ή' => 'η',
        'ί' | 'ϊ' | 'ΐ' => 'ι',
        'ό' => 'ο',
        'ύ' | 'ϋ' | 'ΰ' => 'υ',
        'ώ' => 'ω',
        'ς' => 'σ',
        c => c,
    }
}

fn latin(c: char) -> char {
    match c {
        'á' | 'à' | 'â' | 'ã' | 'ä' | 'å' => 'a',
        'é' | 'è' | 'ê' | 'ë' => 'e',
        'í' | 'ì' | 'î' | 'ï' => 'i',
        'ó' | 'ò' | 'ô' | 'õ' | 'ö' | 'ő' => 'o',
        'ú' | 'ù' | 'û' | 'ü' | 'ű' => 'u',
        'ý' | 'ÿ' => 'y',
        'ç' => 'c',
        'ñ' => 'n',
        c => c,
    }
}

/// To put names in order
pub fn order(s: &str) -> String {
    s.to_lowercase().chars().map(greek).collect()
}

/// To look for a text: no capitals, no accents
pub fn search(s: &str) -> String {
    s.to_lowercase().chars().map(|c| latin(greek(c))).collect()
}

/// The keypad's digit for a letter, Latin or Greek
pub fn digit(c: char) -> Option<char> {
    const KEYS: [(char, &str); 8] =
        [('2', "abcαβγ"), ('3', "defδεζ"), ('4', "ghiηθι"), ('5', "jklκλμ"), ('6', "mnoνξο"), ('7', "pqrsπρσ"), ('8', "tuvτυφ"), ('9', "wxyzχψω")];
    KEYS.iter().find(|(_, l)| l.contains(c)).map(|(d, _)| *d)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn greek_names_in_order() {
        let mut v = vec!["Έλενα", "Γιώργος", "Άννα", "Αλέξης", "Βασίλης", "Ωραία", "Όλγα"];
        v.sort_by_key(|n| order(n));
        assert_eq!(v, ["Αλέξης", "Άννα", "Βασίλης", "Γιώργος", "Έλενα", "Όλγα", "Ωραία"]);
    }

    #[test]
    fn found_without_accents() {
        assert!(search("Ελένη Παπαδοπούλου").contains(&search("ΕΛΕΝΗ")));
        assert!(search("Γιώργος").contains(&search("γιωργοσ")));
        assert!(search("José Müller").contains("jose muller"));
    }

    #[test]
    fn letters_of_the_keypad() {
        let t9 = |s: &str| search(s).chars().filter_map(digit).collect::<String>();
        assert_eq!((t9("Anna"), t9("Άννα")), ("2662".into(), "2662".into()));
        assert_eq!(t9("Γιώργος"), "2497267");
        assert_eq!(digit('1'), None);
    }
}
