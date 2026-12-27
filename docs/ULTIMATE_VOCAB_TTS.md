# Words: hear them, say them, keep them

Select text as always. The small popup now has one more line under the translation:

- the **transcription** of the word, such as `/juːˈbɪkwɪtəs/`;
- **Listen**, and **0.7×** for the same word slowly;
- **Say it**: say the word yourself and see what was understood;
- **Save**: one press keeps the word, and it appears on your other devices.

**Look up a word** (`Ctrl+Alt+W`) opens the popup with a field to type in. For a sentence, **Words…** lets
you pick one word of it. All of this works without an account and without a network.

The [user guide](USER_GUIDE.md#words) has the details, the [design notes](design/words.md) the reasons.

## Set it up

**Settings → Words** shows what is missing. Install only what you want to use.

### A voice

| System | Command |
| --- | --- |
| Arch | `sudo pacman -S espeak-ng` |
| Debian, Ubuntu | `sudo apt install espeak-ng` |
| Fedora | `sudo dnf install espeak-ng` |

espeak-ng is small and fast, and sounds like a robot. It also makes the transcription. English, German,
Spanish, Italian, Polish and Russian are good. **There is no transcription for Ukrainian, Belarusian,
Bulgarian, Slovene, Lithuanian, Latvian, Danish, Icelandic, Korean and Norwegian**: espeak-ng often stresses
the wrong syllable there (in Ukrainian in more than one word of four) or gets the sounds wrong. Listen works
in these languages, but it may stress a word wrongly.

### A natural voice: Piper

[Piper](https://github.com/OHF-Voice/piper1-gpl) runs on your computer too. It takes about 200 MB, and
60–115 MB for each neural voice.

1. Install `piper-tts` without root into `~/.local/opt/piper-tts` and symlink `~/.local/bin/piper-tts`
   (or use `uv tool install piper-tts` / `pipx install piper-tts`).
2. Open **Settings → Words** and download curated high-quality voices in one click (verified HTTPS
   downloads from `rhasspy/piper-voices` saved into `~/.local/share/piper/voices/`), or fetch them manually:

```sh
uv venv --python 3.12 ~/.local/opt/piper-tts
uv pip install --python ~/.local/opt/piper-tts/bin/python piper-tts
ln -sfn ~/.local/opt/piper-tts/bin/piper-tts ~/.local/bin/piper-tts
mkdir -p ~/.local/share/piper/voices && cd ~/.local/share/piper/voices
curl -LO https://huggingface.co/rhasspy/piper-voices/resolve/main/en/en_GB/cori/high/en_GB-cori-high.onnx
curl -LO https://huggingface.co/rhasspy/piper-voices/resolve/main/en/en_GB/cori/high/en_GB-cori-high.onnx.json
```

- [Listen to the voices](https://rhasspy.github.io/piper-samples/) and browse
  [the full list](https://huggingface.co/rhasspy/piper-voices/tree/main). For a language without a Piper voice,
  Ranslator falls back to espeak-ng in Automatic mode.
- Switch between **British (UK)** and **American (US)** right in **Settings → Words** and use **Test voice** /
  **Test 0.7×** to preview before saving.
- **The package called just `piper` is something else**: on Arch Linux `/usr/bin/piper` is the libratbag gaming
  mouse GTK tool. Ranslator validates executables statically (and probes compiled binaries safely with `--help`)
  so it never launches the mouse GUI. Keep only `~/.local/bin/piper-tts` symlinked so `/usr/bin/piper` stays
  untouched.

### A speech server

Only if you want more than Piper: any server with OpenAI's `/audio/speech` interface, on your computer or
online. For example [Kokoro-FastAPI](https://github.com/remsky/Kokoro-FastAPI), a download of 1.5 GB that speaks
English and a few other languages:

```sh
docker run -p 127.0.0.1:8880:8880 ghcr.io/remsky/kokoro-fastapi-cpu:latest
```

In **Settings → Words** choose **Speech server · Cloud / local API** and press the **Kokoro-82M**, **OpenAI TTS**,
or **Custom** preset button. **Kokoro-82M** fills `http://127.0.0.1:8880/v1`, model `kokoro`, and `bf_emma`
(British) or `af_heart` (American).

### Your Study server

1. In Study, open **Settings → Connected**, then **Connect something new** and **Connect Ranslator or the
   phone** (the page **Words** leads there too). Say which device it is and when the key ends, and press
   **Make the key**. Now you see two lines, once:

   ```
   STUDY_VOCAB_URL=https://study.example/api/vocab/sync
   STUDY_VOCAB_TOKEN=study_…
   ```

2. Press **Copy both lines**. In Ranslator, paste them in **Settings → Words → Vocabulary** and press
   **Connect**.

Words you saved before are sent now. Without a server they stay on this computer. When Study does not accept the
key any more, a notification says so, and your words wait here until you paste a new one.

## Keys

| Key | What it does |
| --- | --- |
| `Ctrl+Alt+W` | Look up a word, from any application. Change it in Settings → Shortcuts |
| `Enter` in the lookup field | Say the word and translate it |
| `Ctrl+P`, `Ctrl+Shift+P` | Listen, listen slowly |
| `Ctrl+M` | Say it |
| `Ctrl+S` | Save |
| `Esc` | Close the popup; the sound stops too |

In a terminal, `ranslator --look-up thorough` opens the popup, `ranslator --pronounce [--slow] thorough` prints the
transcription and says the word, and `ranslator --doctor` lists the voices and how many words wait to be sent.

## What "Say it" can tell you

It needs the speech recogniser of [Dictation](USER_GUIDE.md#dictation), on your computer. That program writes
down what it heard, and Ranslator compares it with the word: first the letters, then the sounds. You see
whether you were understood, and which sounds differed.

So it tells you whether a machine understood you. It is not a teacher. It guesses towards real words, so a
small mistake may pass. It may miss a rare word, a name or a very short word such as “hour” that you said well.
It says nothing about your accent. The recording is deleted right after.

## Your files, and what leaves the computer

| File | What is in it |
| --- | --- |
| `~/.local/share/ranslator/vocabulary.sqlite` | Your words, and what still waits to be sent |
| `~/.config/ranslator/vocabulary-key` | The two lines from Study |
| `~/.config/ranslator/speech-key` | The key of a speech server, if it has one |
| `~/.cache/ranslator/speech/` | Sounds of words you listened to. Delete it whenever you like |

Only you can read them. The keys are never in `config.json`, in `--doctor` or in a log. The Flatpak keeps the
same files under `~/.var/app/io.github.ranslator.Ranslator/`, in `data`, `config` and `cache`.

Three things leave the computer:

- a word you translate goes to your translation engine, as every text does;
- if you chose a speech server, what you listen to goes there;
- if you connected Study, the words you **save** go there, with translation, transcription, definition, time and
  the sentence they came from. Settings → Words can leave the sentence out.

## Try this branch beside the AppImage

Only one Ranslator runs at a time: a second one hands its command to the first and ends. So quit the AppImage for
the trial, and give the trial its own settings file. In the folder of this branch:

```sh
cargo build --release --locked -j 6
cp ~/.config/ranslator/config.json ~/.config/ranslator/trial.json
./target/release/ranslator --quit     # quits the AppImage
RANSLATOR_CONFIG=~/.config/ranslator/trial.json ./target/release/ranslator --window
```

The AppImage, its settings and its menu entry are not touched; the translation history is shared. Do not use
`scripts/install.sh` for a trial, because it replaces the installed `ranslator`, and leave **Start at login** alone.

## Go back

Quit the trial with `./target/release/ranslator --quit` and start the AppImage. Everything is as it was.

If you had installed this version over the old one, install the
[older release](https://github.com/ayovu/ranslator-screen-translator/releases) again. It reads the same settings,
ignores the new ones, and drops them when it saves.

**Your saved words are not lost.** An older version does not touch `vocabulary.sqlite`. A newer one finds the words
there again and sends what was still waiting. What was sent is in Study as well.

To remove the rest:

```sh
rm -f ~/.config/ranslator/{trial.json,vocabulary-key,speech-key}
rm -rf ~/.cache/ranslator/speech
```

- In Study, remove the key of this computer under **Settings → Connected**. It ends at once, and the words stay
  on both sides.
- Delete `vocabulary.sqlite` only when Settings → Words says that no word is waiting, or when you do not want the
  words any more.
- On KDE Plasma the entry **Look up a word** may stay in System Settings → Shortcuts. It does nothing without this
  version; you can delete it there.
- `pipx uninstall piper-tts` and `rm -r ~/.local/share/piper-voices` remove Piper and its voices.
