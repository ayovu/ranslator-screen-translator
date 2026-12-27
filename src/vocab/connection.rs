//! The connection to the vocabulary server: its address and a key for this computer, the two lines
//! that the server shows once. They are kept in a file of their own that only its owner can read;
//! variables of the same names win over it.
//!
//! Nothing here can be printed. The key is in no message, no error and no log.
use super::{TOKEN_VARIABLE, URL_VARIABLE};
use crate::{keyfile::KeyFile, provider};
use anyhow::{Context, Result, bail};
use ureq::http::{HeaderValue, Uri};
use zeroize::Zeroizing;

/// Where the server listens, for an address that was entered without a path.
const PATH: &str = "/api/vocab/sync";
/// How the keys of Study begin, to find one that was pasted without its name.
const KEY_START: &str = "study_";
/// What a value may be wrapped in when it is copied out of a shell file or a message.
const QUOTES: [char; 8] = ['"', '\'', '`', '“', '”', '„', '‘', '’'];

/// An address and its key. It has no `Debug`, so that no log and no panic can show the key.
#[derive(Clone)]
pub struct Connection {
    pub address: String,
    key: Zeroizing<String>,
}
impl PartialEq for Connection {
    fn eq(&self, other: &Self) -> bool {
        self.address == other.address && *self.key == *other.key
    }
}

impl Connection {
    pub fn new(address: &str, key: &str) -> Result<Self> {
        let key = key.trim();
        if !(8..=512).contains(&key.len()) || !key.bytes().all(|byte| byte.is_ascii_graphic()) {
            bail!("The key is not complete. Copy both lines from your Study server again.");
        }
        Ok(Self {
            address: clean_address(address)?,
            key: Zeroizing::new(key.to_owned()),
        })
    }

    /// The header that opens the server. Marked as a secret for whoever prints headers.
    pub fn authorization(&self) -> Result<HeaderValue> {
        let line = Zeroizing::new(format!("Bearer {}", *self.key));
        let mut value = HeaderValue::from_str(&line)
            .ok()
            .context("The key is not complete. Copy both lines from your Study server again.")?;
        value.set_sensitive(true);
        Ok(value)
    }

    /// The name of the server without the rest of the address, for `--doctor`.
    pub fn host(&self) -> String {
        self.address
            .parse::<Uri>()
            .ok()
            .and_then(|uri| uri.host().map(str::to_owned))
            .unwrap_or_default()
    }

    pub fn save(&self, file: &KeyFile) -> Result<()> {
        file.write(&Zeroizing::new(format!(
            "{URL_VARIABLE}={}\n{TOKEN_VARIABLE}={}",
            self.address, *self.key
        )))
    }
}

/// What was found in a text that a person pasted. One of the two may be missing.
#[derive(Default)]
pub struct Pasted {
    pub address: Option<String>,
    key: Option<Zeroizing<String>>,
}
impl Pasted {
    /// A complete connection; a key alone belongs to the address that is known already.
    pub fn complete(self, known: Option<String>) -> Result<Connection> {
        match (self.address.or(known), self.key) {
            (_, None) => {
                bail!("The key is missing. Paste the two lines that your Study server shows.")
            }
            (None, _) => {
                bail!("The address is missing. Paste both lines that your Study server shows.")
            }
            (Some(address), Some(key)) => Connection::new(&address, &key),
        }
    }
}

/// Finds the address and the key in a text: both lines in any order, with `export`, quotes or
/// spaces instead of a line break, or just the values.
pub fn read(text: &str) -> Pasted {
    let bare = |start: &[&str]| {
        text.split_whitespace()
            .map(unwrapped)
            .find(|part| start.iter().any(|start| part.starts_with(start)))
    };
    Pasted {
        address: named(text, URL_VARIABLE)
            .or_else(|| bare(&["https://", "http://"]))
            .map(str::to_owned),
        key: named(text, TOKEN_VARIABLE)
            .or_else(|| bare(&[KEY_START]))
            .map(|key| Zeroizing::new(key.to_owned())),
    }
}

/// The value after `name`, up to the end of its line or word.
fn named<'a>(text: &'a str, name: &str) -> Option<&'a str> {
    let after = text.split_once(name)?.1;
    let after = after.trim_start_matches([' ', '\t', '=', ':']);
    let value = after.split(char::is_whitespace).next()?;
    // A field for one line may have swallowed the line break.
    let value = value.split("STUDY_VOCAB_").next()?;
    Some(unwrapped(value)).filter(|value| !value.is_empty())
}
fn unwrapped(value: &str) -> &str {
    value.trim_matches(|c| QUOTES.contains(&c) || matches!(c, ';' | ','))
}

fn clean_address(address: &str) -> Result<String> {
    let address = address.trim().trim_end_matches('/');
    let uri = address
        .parse::<Uri>()
        .ok()
        .filter(|uri| {
            provider::validate_endpoint(address).is_ok()
                && uri.query().is_none()
                && !address.contains('#')
                && address.len() <= 1000
        })
        .context("This is not the address of a vocabulary server. It begins with https:// and ends with /api/vocab/sync.")?;
    let server = format!(
        "{}://{}",
        uri.scheme_str().unwrap_or("https"),
        uri.authority().map_or("", |name| name.as_str())
    );
    // The name of a server is the same in capitals; its paths are not.
    let path = match uri.path() {
        "" | "/" => PATH,
        path => path,
    };
    Ok(server.to_lowercase() + path)
}

/// The connection that was kept, with the variables winning over the file. `None` without one.
pub fn load(
    file: &KeyFile,
    variable: &dyn Fn(&str) -> Option<String>,
) -> Result<Option<Connection>> {
    let set = |name: &str| variable(name).filter(|value| !value.trim().is_empty());
    let (address, key) = (set(URL_VARIABLE), set(TOKEN_VARIABLE).map(Zeroizing::new));
    let kept = if address.is_some() && key.is_some() {
        Pasted::default()
    } else {
        file.read()?.map(|text| read(&text)).unwrap_or_default()
    };
    match (address.or(kept.address), key.or(kept.key)) {
        (Some(address), Some(key)) => Connection::new(&address, &key).map(Some),
        (None, None) => Ok(None),
        _ => bail!("The connection to your Study server is not complete. Paste both lines again."),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const ADDRESS: &str = "https://study.example/api/vocab/sync";
    const KEY: &str = "study_AbC-123_xyz";

    fn found(text: &str) -> (Option<String>, Option<String>) {
        let pasted = read(text);
        (
            pasted.address,
            pasted.key.map(|key| key.as_str().to_owned()),
        )
    }

    #[test]
    fn both_lines_are_found_however_they_were_copied() {
        for text in [
            format!("STUDY_VOCAB_URL={ADDRESS}\nSTUDY_VOCAB_TOKEN={KEY}"),
            format!("STUDY_VOCAB_TOKEN={KEY}\r\nSTUDY_VOCAB_URL={ADDRESS}\r\n"),
            format!("  export STUDY_VOCAB_URL=\"{ADDRESS}\";\n export STUDY_VOCAB_TOKEN='{KEY}'"),
            format!("STUDY_VOCAB_URL={ADDRESS} STUDY_VOCAB_TOKEN={KEY}"),
            format!("STUDY_VOCAB_URL={ADDRESS}STUDY_VOCAB_TOKEN={KEY}"),
            format!("STUDY_VOCAB_URL = {ADDRESS}\nSTUDY_VOCAB_TOKEN: “{KEY}”"),
            format!("set -x STUDY_VOCAB_URL {ADDRESS}\nset -x STUDY_VOCAB_TOKEN {KEY}"),
            format!("{ADDRESS}\n{KEY}"),
            format!("`{KEY}`, {ADDRESS}"),
        ] {
            assert_eq!(
                found(&text),
                (Some(ADDRESS.into()), Some(KEY.into())),
                "{text}"
            );
        }
        assert_eq!(found(KEY), (None, Some(KEY.into())));
        assert_eq!(found(ADDRESS), (Some(ADDRESS.into()), None));
        assert_eq!(found("STUDY_VOCAB_URL=\nSTUDY_VOCAB_TOKEN="), (None, None));
        assert_eq!(found("something else"), (None, None));
        // A key with its name may look like anything.
        assert_eq!(
            found("STUDY_VOCAB_TOKEN=0123456789").1.as_deref(),
            Some("0123456789")
        );
    }

    #[test]
    fn an_address_is_checked_and_completed() {
        for (given, kept) in [
            (ADDRESS, Some(ADDRESS)),
            ("https://study.example", Some(ADDRESS)),
            ("https://Study.Example/", Some(ADDRESS)),
            ("https://study.example/api/vocab/sync/", Some(ADDRESS)),
            (
                "https://study.example:8443/Own/Path",
                Some("https://study.example:8443/Own/Path"),
            ),
            (
                "http://127.0.0.1:3000/api/vocab/sync",
                Some("http://127.0.0.1:3000/api/vocab/sync"),
            ),
            ("http://study.example/api/vocab/sync", None),
            ("ftp://study.example/", None),
            ("https://somebody@study.example/api/vocab/sync", None),
            ("https://study.example/api/vocab/sync?key=1", None),
            ("https://study.example/api#sync", None),
            ("study.example", None),
            ("https://", None),
        ] {
            assert_eq!(clean_address(given).ok().as_deref(), kept, "{given}");
        }
    }

    #[test]
    fn what_is_missing_is_said_without_quoting_anything() {
        let text = |result: Result<Connection>| result.err().unwrap().to_string();
        assert!(text(read(ADDRESS).complete(None)).contains("key is missing"));
        assert!(text(read(KEY).complete(None)).contains("address is missing"));
        assert!(
            read(KEY)
                .complete(Some(ADDRESS.into()))
                .is_ok_and(|connection| connection.address == ADDRESS)
        );
        for broken in ["study_…", "study_1", "study_кл\u{44e}ч"] {
            let error = text(Connection::new(ADDRESS, broken));
            assert!(error.contains("not complete") && !error.contains("study_"));
        }
        let error = text(Connection::new("http://private.example", KEY));
        assert!(!error.contains("private") && !error.contains(KEY));
    }

    #[test]
    fn variables_win_over_the_file_one_by_one() {
        let folder = tempfile::tempdir().unwrap();
        let file = KeyFile::at(folder.path().join("vocabulary-key"));
        let none = |_: &str| None;
        assert!(load(&file, &none).unwrap().is_none());
        let kept = Connection::new(ADDRESS, KEY).unwrap();
        kept.save(&file).unwrap();
        assert_eq!(
            std::fs::read_to_string(file.path()).unwrap(),
            format!("STUDY_VOCAB_URL={ADDRESS}\nSTUDY_VOCAB_TOKEN={KEY}\n")
        );
        assert!(load(&file, &none).unwrap() == Some(kept.clone()));
        let other = "study_from-the-environment";
        let key = |name: &str| (name == TOKEN_VARIABLE).then(|| other.to_owned());
        let loaded = load(&file, &key).unwrap().unwrap();
        assert!(loaded.address == ADDRESS && *loaded.key == other);
        let both = |name: &str| match name {
            URL_VARIABLE => Some("https://other.example".to_owned()),
            _ => Some(other.to_owned()),
        };
        // The file is not even read when it is not needed.
        std::fs::remove_file(file.path()).unwrap();
        std::fs::create_dir(file.path()).unwrap();
        assert_eq!(
            load(&file, &both).unwrap().unwrap().address,
            "https://other.example/api/vocab/sync"
        );
        assert!(load(&file, &none).is_err());
        std::fs::remove_dir(file.path()).unwrap();
        let error = load(&file, &key).err().unwrap().to_string();
        assert!(error.contains("not complete") && !error.contains(other));
    }

    #[test]
    fn the_header_is_marked_as_a_secret() {
        let connection = Connection::new(ADDRESS, KEY).unwrap();
        let header = connection.authorization().unwrap();
        assert_eq!(header.to_str().unwrap(), format!("Bearer {KEY}"));
        assert!(!format!("{header:?}").contains(KEY));
        assert_eq!(connection.host(), "study.example");
    }
}
