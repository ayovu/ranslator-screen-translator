# Words: hear them, check them, keep them

Status: implemented. This note records the decisions.

## Goal

Three questions about a word, answered where the translation already is:

1. **How is it pronounced?** Its transcription (IPA), the sound at normal speed and slowly.
2. **Do I say it right?** Say it, and see which sounds were understood differently.
3. **Keep it.** One press saves the word; it appears on the owner's other devices by itself.

Everything works on this computer and without a network. Two things leave it, each only after the
person set it up: a word goes to a speech server when that engine was chosen, and saved words go
to the vocabulary server whose key was entered.

## Where it is

- **The word row** (`native/words.*`) is one line about the original text: transcription, Listen,
  0.7×, Say it, Save. The quick popup shows it under the translation. The translator shows it in
  the footer of the original, in place of the character count, when the original is a word or
  short phrase, or when a word is selected inside a longer text: so the window keeps its height.
- For a sentence in the popup the row offers Listen, 0.7×, Save for the whole of it (up to the 200
  characters a card can have) and **Words…**: the words of the sentence as chips. Choosing one turns
  the row to that word, with its translation, and keeps the sentence as its context.
- **Look up a word** (`Ctrl+Alt+W`, the tray, `ranslator --look-up [WORD]`) opens the popup with a
  field to type in. The transcription follows the typing, because it is made here in
  milliseconds; the translation waits for Enter, so half-typed words are never sent to a
  translation service. Enter also says the word. An open translator already has a field: the
  action focuses it instead.
- **Settings → Words** holds the voice, the accent, the slow speed, and the connection to the
  vocabulary server.

A row that cannot do something does not offer it: without a program that speaks there are no
Listen buttons, without a speech recogniser there is no Say it. Settings → Words says what is
missing and how to get it.

## Hearing a word (`src/pronounce`)

| Engine | Sound | Needs |
| --- | --- | --- |
| Piper | natural | the `piper` program and a voice file for the language |
| espeak-ng | clear, robotic | the `espeak-ng` package |
| speech-dispatcher | whatever it is set up with | `spd-say` |
| Speech server | natural | an OpenAI-compatible `/audio/speech`, on this computer or online |

- **Automatic** takes a Piper voice for the language, then espeak-ng, then speech-dispatcher. It
  never picks the server, because that sends text away.
- `/usr/bin/piper` is not always Piper: the settings program for gaming mice has the same name. A
  program is only run after its file was recognised as the speech program.
- Piper's voices learned from whole sentences and swallow parts of a word that stands alone. So a
  text without punctuation gets a full stop. With it Whisper understood six of nine English voices
  better in 46 single words and one the same; in 68 other words all five that were tried again. In
  ten languages the full stop does not change the sounds that espeak-ng finds for a word.
- The slow version is made by the engine itself where it can (espeak-ng, Piper), so it stays clear.
  A server is asked once, at normal speed; the slow version is stretched here without changing the
  pitch. One word is one request, ever.
- Sound files of words are kept in `$XDG_CACHE_HOME/ranslator/speech` (folder 0700, files 0600,
  named by a hash, oldest removed first beyond a fixed size). Longer texts are not kept.
- Every file starts with a short silence: sound outputs that were asleep swallow the first tenth
  of a second, which is the first consonant.
- A new sound stops the one before. Closing the popup stops it too.

## Transcription

- espeak-ng makes it, also when another engine speaks. Its rules are good for the languages offered
  and wrong for some names and rare words, so Settings says where it comes from.
- espeak-ng writes the stress before the vowel (`juːbˈɪkwɪtəs`). Dictionaries write it before the
  syllable (`juːˈbɪkwɪtəs`), and so does Ranslator.
- No transcription is better than a wrong one. There is none for languages where espeak-ng's output
  is not a transcription a reader could use: tone numbers, unvocalised Arabic, characters read as
  "Chinese letter".
- There is none for Ukrainian, Belarusian, Bulgarian, Slovene and Lithuanian either: espeak-ng
  stresses the wrong syllable in a quarter to a half of common words (Ukrainian: 31 of 122 and, in
  a second list, 13 of 37; Russian: none). Latvian, Danish and Icelandic have wrong sounds; so
  have Korean, in half of 1500 words, and Norwegian, in a fifth of them.
  The voice follows the same rules, so in these languages Listen says that it may stress a word
  wrongly.
- English without a region is British unless Settings says American. A source language with a region
  (`en-us`) decides for itself.

## Saying it

The microphone button records one word: it stops after a short silence, or after six seconds. The
speech recogniser of Dictation (Voxtype, whisper.cpp or a custom command) writes down what it
understood, on this computer. Both words are compared as text and then as sounds, so homophones
count as the same word. The answer is one of *understood*, *close*, *something else* and *nothing
heard*, with the differing sounds marked in the transcription.

It is a recogniser's opinion, not a teacher's: it corrects towards real words, and it does not
judge an accent. The interface says "understood as", never "correct".

Very short words ("air", "hour", "it") are often not heard at all, whoever says them, and playing
the recording to the recogniser twice does not help. So the answer to silence does not blame the
speaker alone.

The recording ends when the window closes: nothing on the screen would say that the microphone is
open.

## Keeping a word (`src/vocab`)

- One press on **Save** writes the word, its translation, both languages, the transcription, the
  part of speech, a definition, the sentence it came from and the time to a database on this
  computer: `$XDG_DATA_HOME/ranslator/vocabulary.sqlite` (0600). That is all a press waits for.
- Nothing is saved by itself.
- What becomes known later is added to a word that was just saved, and only where it has nothing. If
  the popup closes while the translation is on its way, the core asks for it once more and adds it.
- Only a language that somebody named is saved: the person, or the translation. The guess from the
  letters is good enough to speak a word and wrong too often to learn from ("Handy" looks English).
  Until then the word has the language `und` and no transcription.
- A translation reaches the row only while the row is about the text that was translated.
- The database is also the outbox. Every change is a row that stays until the server has answered
  for exactly that change. Ranslator may be closed, killed or offline in between.
- Without a server the words simply stay here. A server connected later gets all of them.

### The connection

The server shows two lines once, and Settings → Words takes them as they are:

```
STUDY_VOCAB_URL=https://…/api/vocab/sync
STUDY_VOCAB_TOKEN=study_…
```

They are kept in `vocabulary-key` beside `config.json`, mode 0600, not in the settings file: a
settings file is copied, shown and attached to bug reports. The same names work as environment
variables and win. The key goes to the core once and never returns to the interface, to
`--doctor`, to an error text or to a log. The server shows it once, so it must not get lost here: a
key that is still in its field is an unsaved change, and the dialog's Save connects with it. The
address must be `https`, or a server on this computer. Redirects are not followed, so the key
reaches only the address that was entered.

### Sending and receiving

The client half of `VOCAB_SYNC_CONTRACT.md` v1:

- One address, `POST …/api/vocab/sync`, sends what waits (at most 100 words at a time) and brings
  what changed on other devices since the last `cursor`.
- A word has an id made here, so a repeat after a lost answer is harmless.
- An edit sends only what changed, each with its own time; the newest wins on the server, field by
  field.
- *Merged*: another device had saved the same word first. Its id stays, this row takes it over.
- **Undo** takes back one press and sends the removal for the id that press made. **Remove** removes
  the word and uses the word's own id. After a merge these are different: an Undo here never
  takes away a word that was saved, and learned, on another device.
- Words are stored before the cursor. A crash between the two only repeats a request.
- It runs two seconds after a change, when the network returns, every fifteen minutes otherwise,
  and briefly when Ranslator quits. After a failure it waits 30 seconds, 1, 2, 5 and 15 minutes,
  then an hour.
- A refused key (401) stops the sending and keeps everything. Settings → Words asks for a new one,
  and a notification says so once, because Save goes on working and nobody would notice.

### Messages

`src/pronounce/mod.rs` and `src/vocab/mod.rs` list the messages between the interface and the core.
Every request of the row has a number that comes back with the answer, so a late answer for an
earlier word is ignored.

## Going back

An older version ignores the new settings and the new files, and drops the settings when it saves.
`vocabulary.sqlite`, `vocabulary-key`, `speech-key` and the cache folder can be deleted by hand.
