//! From a text to sound files: the engines, the files kept for words, and the pieces of a longer
//! text.
use super::{
    Failure, Options, Reason,
    engines::{self, Speaker},
    server,
    sound::Sound,
};
use crate::{host, keyfile::create_private_directory, process::Cancellation};
use anyhow::{Context, Result, anyhow};
use sha2::{Digest, Sha256};
use std::{
    io::Write,
    path::{Path, PathBuf},
    process::Command,
    sync::{atomic::Ordering, mpsc},
    thread,
    time::{Duration, SystemTime},
};

/// Texts up to this many characters are words and short phrases. Their sound is kept.
pub const MAX_WORD: usize = 64;
/// The normal speed of espeak-ng in words a minute.
const ESPEAK_SPEED: f64 = 175.0;
const ESPEAK_TIMEOUT: Duration = Duration::from_secs(20);
/// Piper loads its model for every piece, which takes a second or two on an old computer.
const PIPER_TIMEOUT: Duration = Duration::from_secs(90);
/// The space the kept sounds may take: about a thousand words.
const CACHE_BYTES: u64 = 50_000_000;
/// Longer sentences are divided at a comma or a space.
const MAX_PIECE: usize = 300;
/// A shorter sentence is spoken together with the next: often it is only "Dr."
const MIN_PIECE: usize = 24;

/// A sound file ready to play.
#[derive(Debug)]
pub struct Clip {
    pub path: PathBuf,
    pub seconds: f64,
}

/// What to speak and how.
#[derive(Clone, Copy)]
pub struct Order<'a> {
    pub options: &'a Options,
    pub speaker: &'a Speaker,
    pub slow: bool,
}
impl Order<'_> {
    fn speed(&self) -> f64 {
        if self.slow { self.options.slow } else { 1.0 }
    }

    /// The sound of a word: the kept one, or a new one that is kept. `workspace` takes the file
    /// when it cannot be kept.
    pub fn word(
        &self,
        text: &str,
        cache: Option<&Cache>,
        workspace: &Path,
        cancel: &Cancellation,
    ) -> Result<Clip, Failure> {
        let key = self.key(text);
        if let Some(clip) = cache.and_then(|cache| cache.get(&key)) {
            return Ok(clip);
        }
        let sound = if *self.speaker == Speaker::Server {
            self.word_from_server(text, cache, cancel)?
        } else {
            self.speak(text, workspace, cancel)?.with_silence()
        };
        if let Some(Ok(clip)) = cache.map(|cache| cache.put(&key, &sound)) {
            return Ok(clip);
        }
        write(&workspace.join("word.wav"), &sound)
    }

    /// The server is asked once for a word, at normal speed; the slow version is made from
    /// that. The request goes on when the person has stopped waiting, and its sound is kept.
    fn word_from_server(
        &self,
        text: &str,
        cache: Option<&Cache>,
        cancel: &Cancellation,
    ) -> Result<Sound, Failure> {
        let normal = Self {
            slow: false,
            ..*self
        };
        let key = normal.key(text);
        let sound = match cache.and_then(|cache| cache.read(&key)) {
            Some(sound) => sound,
            None => {
                let cache = cache.cloned();
                self.ask_server(text, cancel, move |sound| {
                    let sound = sound.with_silence();
                    if let Some(cache) = cache {
                        let _ = cache.put(&key, &sound);
                    }
                    sound
                })?
            }
        };
        Ok(if self.slow {
            sound.slowed(self.speed())
        } else {
            sound
        })
    }

    /// A piece of a longer text, in a file of its own in `workspace`.
    pub fn piece(
        &self,
        number: usize,
        text: &str,
        workspace: &Path,
        cancel: &Cancellation,
    ) -> Result<Clip, Failure> {
        let sound = if *self.speaker == Speaker::Server {
            let normal = self.ask_server(text, cancel, |sound| sound)?;
            if self.slow {
                normal.slowed(self.speed())
            } else {
                normal
            }
        } else {
            self.speak(text, workspace, cancel)?
        };
        write(
            &workspace.join(format!("{number}.wav")),
            &sound.with_silence(),
        )
    }

    /// Lets a program on this computer make the sound.
    fn speak(&self, text: &str, workspace: &Path, cancel: &Cancellation) -> Result<Sound, Failure> {
        let file = workspace.join("speech.wav");
        let _ = std::fs::remove_file(&file);
        let failed = match self.speaker {
            Speaker::Espeak { .. } => {
                anyhow!("espeak-ng could not speak this text. Try it in a terminal.")
            }
            _ => anyhow!("Piper could not speak this text. Check its voice in Settings → Words."),
        };
        let (mut command, input, timeout) = match self.speaker {
            Speaker::Espeak { program, voice } => {
                let speed = (ESPEAK_SPEED * self.speed()).round();
                let mut command = Command::new(program);
                command
                    .args(["--stdin", "-v", voice, "-s", &speed.to_string(), "-w"])
                    .arg(&file);
                (command, engines::espeak_input(text), ESPEAK_TIMEOUT)
            }
            Speaker::Piper { program, voice } => {
                let scale = voice.length_scale / self.speed();
                let mut command = Command::new(program);
                command
                    .arg("--model")
                    .arg(&voice.model)
                    .arg("--output_file")
                    .arg(&file)
                    .args(["--length_scale", &format!("{scale:.3}")]);
                // Every line of the input is a text of its own.
                let mut line = text.split_whitespace().collect::<Vec<_>>().join(" ");
                // The voices learned from whole sentences. A word alone is clearer as one: with a
                // full stop a recogniser understood more words from six of nine voices.
                if line.ends_with(char::is_alphabetic) {
                    line.push('.');
                }
                (command, format!("{line}\n").into_bytes(), PIPER_TIMEOUT)
            }
            Speaker::Dispatcher { .. } | Speaker::Server => {
                return Err(Failure::Because(Reason::Failed, failed));
            }
        };
        // Piper looks for voices in the folder it is started in.
        command.current_dir(workspace);
        // The program's own message may quote the text, so it is not passed on.
        let sound = host::run(&mut command, input, timeout, cancel)
            .and_then(|_| Sound::read(&std::fs::read(&file)?));
        let _ = std::fs::remove_file(&file);
        match sound {
            Ok(sound) if !sound.samples.is_empty() => Ok(sound),
            _ if cancel.load(Ordering::Relaxed) => Err(Failure::Stopped),
            _ => Err(Failure::Because(Reason::Failed, failed)),
        }
    }

    /// Asks the server in a thread of its own, because a request cannot be interrupted: after a
    /// cancellation nobody waits for it. `keep` runs in that thread too.
    fn ask_server(
        &self,
        text: &str,
        cancel: &Cancellation,
        keep: impl FnOnce(Sound) -> Sound + Send + 'static,
    ) -> Result<Sound, Failure> {
        let (sender, receiver) = mpsc::channel();
        let (options, text) = (self.options.clone(), text.to_owned());
        thread::spawn(move || {
            let answer = server::speak(&options, &text, &Default::default()).map(keep);
            let _ = sender.send(answer);
        });
        loop {
            match receiver.recv_timeout(Duration::from_millis(20)) {
                Ok(answer) => {
                    return answer.map_err(|error| Failure::Because(Reason::Server, error));
                }
                Err(mpsc::RecvTimeoutError::Timeout) if !cancel.load(Ordering::Relaxed) => (),
                Err(_) => return Err(Failure::Stopped),
            }
        }
    }

    /// Names the kept file: everything the sound depends on.
    fn key(&self, text: &str) -> String {
        let voice = match self.speaker {
            Speaker::Espeak { voice, .. } => voice.clone(),
            Speaker::Piper { voice, .. } => {
                // Another voice may take the same name.
                let size = std::fs::metadata(&voice.model).map_or(0, |file| file.len());
                format!("{} {size}", voice.model.display())
            }
            Speaker::Dispatcher { language, .. } => language.clone(),
            Speaker::Server => {
                let options = self.options;
                [
                    options.server_url.trim(),
                    options.server_model.trim(),
                    options.server_voice.trim(),
                ]
                .join("\n")
            }
        };
        let mut hash = Sha256::new();
        for part in [
            "1",
            self.speaker.engine().id(),
            &voice,
            &self.speed().to_string(),
            text,
        ] {
            hash.update((part.len() as u64).to_le_bytes());
            hash.update(part.as_bytes());
        }
        format!("{:x}", hash.finalize())
    }
}

fn write(path: &Path, sound: &Sound) -> Result<Clip, Failure> {
    std::fs::write(path, sound.wav())
        .map(|()| Clip {
            path: path.to_owned(),
            seconds: sound.seconds(),
        })
        .map_err(|_| {
            Failure::Because(
                Reason::Failed,
                anyhow!("The sound could not be stored. Check the free disk space."),
            )
        })
}

/// The sounds of words, kept so that hearing a word again is immediate and a server is asked
/// once. The files are named by a hash, so their names do not show the words.
#[derive(Clone, Debug)]
pub struct Cache {
    folder: PathBuf,
    limit: u64,
}
impl Cache {
    /// `$XDG_CACHE_HOME/ranslator/speech`, or the platform's cache directory. The path is the
    /// same inside Flatpak and on its host.
    pub fn standard() -> Option<Self> {
        let folder = std::env::var_os("XDG_CACHE_HOME")
            .map(PathBuf::from)
            .filter(|path| path.is_absolute())
            .or_else(|| {
                let home = PathBuf::from(std::env::var_os("HOME")?);
                Some(home.join(if cfg!(target_os = "macos") {
                    "Library/Caches"
                } else {
                    ".cache"
                }))
            })?;
        Some(Self {
            folder: folder.join("ranslator/speech"),
            limit: CACHE_BYTES,
        })
    }

    fn path(&self, key: &str) -> PathBuf {
        self.folder.join(format!("{key}.wav"))
    }

    /// A kept sound, or `None` when there is none or its file is damaged.
    fn read(&self, key: &str) -> Option<Sound> {
        let path = self.path(key);
        let sound = Sound::read(&std::fs::read(&path).ok()?).ok()?;
        // Used now, so it is not among the oldest any more.
        if let Ok(file) = std::fs::File::options().append(true).open(&path) {
            let _ = file.set_modified(SystemTime::now());
        }
        (!sound.samples.is_empty()).then_some(sound)
    }

    fn get(&self, key: &str) -> Option<Clip> {
        self.read(key).map(|sound| Clip {
            path: self.path(key),
            seconds: sound.seconds(),
        })
    }

    fn put(&self, key: &str, sound: &Sound) -> Result<Clip> {
        create_private_directory(&self.folder).context("Could not create the cache folder")?;
        // Created for its owner only, and in place only when it is complete.
        let mut file = tempfile::NamedTempFile::new_in(&self.folder)?;
        file.write_all(&sound.wav())?;
        let path = self.path(key);
        file.persist(&path)?;
        self.trim(&path);
        Ok(Clip {
            path,
            seconds: sound.seconds(),
        })
    }

    /// Removes the files used longest ago until the rest fits, but never `newest`.
    fn trim(&self, newest: &Path) {
        let Ok(files) = std::fs::read_dir(&self.folder) else {
            return;
        };
        let mut files: Vec<(SystemTime, u64, PathBuf)> = files
            .flatten()
            .filter_map(|file| {
                let metadata = file.metadata().ok().filter(|metadata| metadata.is_file())?;
                Some((metadata.modified().ok()?, metadata.len(), file.path()))
            })
            .collect();
        let mut size: u64 = files.iter().map(|(_, size, _)| size).sum();
        files.sort();
        for (_, bytes, path) in files {
            if size <= self.limit {
                break;
            }
            if path != newest && std::fs::remove_file(&path).is_ok() {
                size -= bytes;
            }
        }
    }
}

/// Divides a text into pieces that are spoken one after the other, so that the first sound comes
/// soon: sentences, and very long ones at a comma or a space. Together they have at most `limit`
/// characters.
pub fn pieces(text: &str, limit: usize) -> Vec<String> {
    let mut pieces = Vec::new();
    let mut total = 0;
    // A single line break is one of a narrow column; an empty line ends a paragraph.
    let paragraphs = text.replace("\r\n", "\n");
    for paragraph in paragraphs.split("\n\n") {
        let words: Vec<&str> = paragraph.split_whitespace().collect();
        let mut rest = &*words.join(" ");
        while !rest.is_empty() {
            let length = piece_length(rest);
            let (piece, after) = rest.split_at(length);
            total += piece.chars().count();
            if total > limit && !pieces.is_empty() {
                return pieces;
            }
            if piece.chars().any(char::is_alphanumeric) {
                pieces.push(piece.trim().to_owned());
            }
            rest = after.trim_start();
        }
    }
    pieces
}

/// How many bytes of `text` the next piece takes.
fn piece_length(text: &str) -> usize {
    let mut space = None;
    let mut comma = None;
    let mut characters = text.char_indices().enumerate().peekable();
    while let Some((count, (at, c))) = characters.next() {
        let end = at + c.len_utf8();
        let before_space = characters
            .peek()
            .is_none_or(|(_, (_, next))| next.is_whitespace());
        let ends_sentence = matches!(c, '。' | '！' | '？')
            || (before_space && matches!(c, '.' | '!' | '?' | '…' | '؟' | '।'));
        if ends_sentence && count + 1 >= MIN_PIECE {
            return end;
        }
        if count + 1 >= MAX_PIECE {
            return comma.or(space).unwrap_or(end);
        }
        if before_space && matches!(c, ',' | ';' | ':' | '–' | '—') || matches!(c, '、' | '，')
        {
            comma = Some(end);
        }
        if c.is_whitespace() {
            space = Some(at);
        }
    }
    text.len()
}

#[cfg(test)]
mod tests {
    use super::*;

    fn sound(milliseconds: usize) -> Sound {
        Sound {
            rate: 10_000,
            samples: vec![9; milliseconds * 10],
        }
    }

    #[test]
    fn a_long_text_is_divided_into_sentences() {
        let text = "Dr. Jones sold the house in May. It was old! Was it worth\nthe money? \
            Nobody knows.\n\nA new paragraph begins here.";
        assert_eq!(
            pieces(text, 4000),
            [
                "Dr. Jones sold the house in May.",
                "It was old! Was it worth the money?",
                "Nobody knows.",
                "A new paragraph begins here.",
            ]
        );
        // Version numbers and addresses end no sentence.
        assert_eq!(
            pieces("Version 6.7.2 is at example.org since today", 4000).len(),
            1
        );
        assert_eq!(pieces(" … \n\n *** ", 4000), Vec::<String>::new());
    }

    #[test]
    fn a_very_long_sentence_is_divided_where_one_can_breathe() {
        let clause = "word ".repeat(40).trim().to_owned();
        let text = format!("{clause}, {clause}, {clause}.");
        let divided = pieces(&text, 4000);
        assert_eq!(divided.len(), 3);
        assert!(divided[0].ends_with("word,"));
        assert_eq!(divided.join(" "), text);
        // No comma: at a space. Not even a space: anywhere.
        assert!(pieces(&"word ".repeat(200), 4000).iter().all(|piece| {
            piece.chars().count() <= MAX_PIECE && piece.split(' ').all(|word| word == "word")
        }));
        let endless = "я".repeat(700);
        assert_eq!(pieces(&endless, 4000).concat(), endless);
        // Sentences without spaces between them.
        let chinese = "今天天气很好我们一起去公园散步好不好呢你说呢好的。".repeat(3);
        assert_eq!(pieces(&chinese, 4000).len(), 3);
    }

    #[test]
    fn a_text_is_spoken_up_to_the_limit() {
        let text = "This sentence has forty characters or so. ".repeat(20);
        let divided = pieces(&text, 100);
        assert_eq!(divided.len(), 2);
        // The first piece is spoken in any case.
        assert_eq!(pieces(&text, 10).len(), 1);
    }

    #[cfg(unix)]
    #[test]
    fn kept_sounds_are_private_and_the_oldest_go_first() {
        use std::os::unix::fs::PermissionsExt;
        let root = tempfile::tempdir().unwrap();
        // Room for three sounds of 0.1 seconds.
        let cache = Cache {
            folder: root.path().join("ranslator/speech"),
            limit: 3 * (2_000 + 44),
        };
        assert!(cache.get("a").is_none());
        let age = |key: &str, seconds: u64| {
            let file = std::fs::File::options()
                .append(true)
                .open(cache.path(key))
                .unwrap();
            file.set_modified(SystemTime::now() - Duration::from_secs(seconds))
                .unwrap();
        };
        for (key, seconds) in [("a", 300), ("b", 200), ("c", 100)] {
            let clip = cache.put(key, &sound(100)).unwrap();
            assert_eq!(clip.path, cache.path(key));
            assert!((clip.seconds - 0.1).abs() < 1e-9);
            age(key, seconds);
        }
        let mode = |path: &Path| std::fs::metadata(path).unwrap().permissions().mode() & 0o777;
        assert_eq!(mode(&cache.folder), 0o700);
        assert_eq!(mode(&cache.path("a")), 0o600);
        // Hearing the oldest again makes it the newest.
        assert_eq!(cache.read("a").unwrap(), sound(100));
        cache.put("d", &sound(100)).unwrap();
        let kept = |key: &str| cache.path(key).exists();
        assert!(kept("a") && !kept("b") && kept("c") && kept("d"));
        // Larger than all the space: it is kept until the next one.
        cache.put("e", &sound(1000)).unwrap();
        assert!(kept("e") && !kept("a") && !kept("c") && !kept("d"));
        // A damaged file counts as none.
        std::fs::write(cache.path("e"), b"RIFF").unwrap();
        assert!(cache.get("e").is_none());
    }

    #[test]
    fn everything_a_sound_depends_on_changes_its_name() {
        let espeak = |voice: &str| Speaker::Espeak {
            program: "/bin/espeak-ng".into(),
            voice: voice.into(),
        };
        let options = Options::default();
        let slower = Options {
            slow: 0.6,
            ..Options::default()
        };
        let other_server = Options {
            server_voice: "echo".into(),
            ..Options::default()
        };
        let key = |options: &Options, speaker: &Speaker, slow: bool, text: &str| {
            Order {
                options,
                speaker,
                slow,
            }
            .key(text)
        };
        let british = espeak("en-gb");
        let mut names = vec![
            key(&options, &british, false, "water"),
            key(&options, &british, false, "Water"),
            key(&options, &british, true, "water"),
            key(&slower, &british, true, "water"),
            key(&options, &espeak("en-us"), false, "water"),
            key(&options, &Speaker::Server, false, "water"),
            key(&other_server, &Speaker::Server, false, "water"),
        ];
        // The slow speed does not matter at normal speed, nor does the program's place.
        assert_eq!(names[0], key(&slower, &british, false, "water"));
        assert!(
            names
                .iter()
                .all(|name| name.len() == 64 && !name.contains("water"))
        );
        names.sort();
        names.dedup();
        assert_eq!(names.len(), 7);
    }
}
