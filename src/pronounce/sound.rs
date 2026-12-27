//! Sound in memory: reading what engines and servers write, the silence around it, and slower
//! speech at the same pitch.
use crate::modes::dictate::{encode_wav_at, mono_samples, parse_wav};
use anyhow::{Result, bail};

/// Silence before every sound. An output that was asleep swallows its first tenth of a second,
/// and with it the first consonant.
const LEAD: f64 = 0.12;
/// Silence after it, so that a player does not cut off the end.
const TAIL: f64 = 0.08;

/// Sound with one channel and 16 bits a sample.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Sound {
    pub rate: u32,
    pub samples: Vec<i16>,
}
impl Sound {
    /// Reads a WAV file. Servers that send it while they speak do not know its length yet and
    /// write a wrong one, so then everything that is there counts.
    pub fn read(bytes: &[u8]) -> Result<Self> {
        let (format, mut data) = parse_wav(bytes)?;
        if !(4_000..=192_000).contains(&format.rate) {
            bail!("unsupported sample rate");
        }
        // Behind the sound comes another chunk, whose name has readable letters, or nothing.
        if let Some(next) = bytes
            .get(data.end + (data.end & 1)..)
            .and_then(|rest| rest.get(..4))
            && !next.iter().all(|byte| (0x20..0x7F).contains(byte))
        {
            data.end = bytes.len();
        }
        let samples = if (format.format, format.channels, format.bits) == (1, 1, 16) {
            bytes[data]
                .chunks_exact(2)
                .map(|sample| i16::from_le_bytes([sample[0], sample[1]]))
                .collect()
        } else {
            mono_samples(format, &bytes[data], format.rate)?
        };
        Ok(Self {
            rate: format.rate,
            samples,
        })
    }

    pub fn wav(&self) -> Vec<u8> {
        encode_wav_at(self.rate, &self.samples)
    }

    pub fn seconds(&self) -> f64 {
        self.samples.len() as f64 / f64::from(self.rate)
    }

    /// Adds the silence before and after.
    pub fn with_silence(self) -> Self {
        let silence = |seconds: f64| (seconds * f64::from(self.rate)) as usize;
        let mut samples = vec![0; silence(LEAD)];
        samples.extend(&self.samples);
        samples.resize(samples.len() + silence(TAIL), 0);
        Self { samples, ..self }
    }

    /// The same speech at `speed` (0.7 takes 1 / 0.7 times as long), not deeper.
    pub fn slowed(self, speed: f64) -> Self {
        Self {
            samples: stretch(&self.samples, self.rate, speed),
            ..self
        }
    }

    /// The loudness of the loudest 20 milliseconds, from 0 to 1.
    pub fn peak(&self) -> f64 {
        let window = (self.rate as usize / 50).max(1);
        self.samples
            .chunks(window)
            .map(|chunk| {
                let energy: f64 = chunk.iter().map(|s| f64::from(*s).powi(2)).sum();
                (energy / chunk.len() as f64).sqrt() / 32768.0
            })
            .fold(0.0, f64::max)
    }
}

/// Changes the speed of speech and keeps its pitch, by overlapping pieces of it (WSOLA, "waveform
/// similarity overlap-add"): the output is made of pieces of 30 milliseconds. Each is taken from
/// about the right time of the input, but moved a little to the place that continues the piece
/// before it best, so the waves of the voice stay whole.
fn stretch(samples: &[i16], rate: u32, speed: f64) -> Vec<i16> {
    let half = rate as usize * 15 / 1000;
    let search = rate as usize / 100;
    if (speed - 1.0).abs() < 0.001 || speed <= 0.0 || samples.len() < 4 * half {
        return samples.to_vec();
    }
    let piece = 2 * half;
    let margin = piece + search;
    let mut input = vec![0.0f32; margin];
    input.extend(samples.iter().map(|sample| f32::from(*sample)));
    input.resize(input.len() + 2 * margin, 0.0);

    // Two neighbouring windows add up to one.
    let window: Vec<f32> = (0..piece)
        .map(|at| {
            let angle = std::f32::consts::PI * (at as f32 + 0.5) / piece as f32;
            angle.sin().powi(2)
        })
        .collect();
    let length = (samples.len() as f64 / speed).round() as usize;
    let mut output = vec![0.0f32; length + 2 * piece];
    // The first piece begins half a piece before the sound, where the input is silent.
    let mut start = margin - half;
    for number in 0..=length / half + 1 {
        let at = number * half;
        if number > 0 {
            let ideal = margin - half + (at as f64 * speed).round() as usize;
            if ideal + search + piece > input.len() {
                break;
            }
            start = best_start(&input, ideal, &input[start + half..][..piece], search);
        }
        for (index, weight) in window.iter().enumerate() {
            output[at + index] += weight * input[start + index];
        }
    }
    output[half..half + length]
        .iter()
        .map(|sample| sample.round().clamp(-32768.0, 32767.0) as i16)
        .collect()
}

/// Where within `search` samples of `ideal` the input is most like `wanted`.
fn best_start(input: &[f32], ideal: usize, wanted: &[f32], search: usize) -> usize {
    let likeness = |start: usize, step: usize| {
        let (mut product, mut energy) = (0.0f32, 1.0f32);
        for (a, b) in input[start..][..wanted.len()]
            .iter()
            .zip(wanted)
            .step_by(step)
        {
            product += a * b;
            energy += a * a;
        }
        product / energy.sqrt()
    };
    let best = |candidates: &mut dyn Iterator<Item = usize>, from: usize, step: usize| {
        let first = (from, likeness(from, step));
        candidates
            .map(|start| (start, likeness(start, step)))
            // Only what is really better: in silence the piece stays where it is.
            .fold(
                first,
                |best, next| if next.1 > best.1 { next } else { best },
            )
            .0
    };
    // Every fourth place first, then the places around the best one.
    let around = |centre: usize, distance: usize| {
        (centre.saturating_sub(distance).max(ideal - search))
            ..=(centre + distance).min(ideal + search)
    };
    let rough = best(&mut around(ideal, search).step_by(4), ideal, 4);
    best(&mut around(rough, 3), rough, 1)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn tone(frequency: f64, rate: u32, seconds: f64) -> Vec<i16> {
        (0..(f64::from(rate) * seconds) as usize)
            .map(|at| {
                let angle = std::f64::consts::TAU * frequency * at as f64 / f64::from(rate);
                (angle.sin() * 12_000.0) as i16
            })
            .collect()
    }
    /// Waves a second, counted where the signal rises through zero.
    fn frequency(samples: &[i16], rate: u32) -> f64 {
        let rises = samples.windows(2).filter(|w| w[0] < 0 && w[1] >= 0).count();
        rises as f64 * f64::from(rate) / samples.len() as f64
    }
    fn loudness(samples: &[i16]) -> f64 {
        let energy: f64 = samples.iter().map(|s| f64::from(*s).powi(2)).sum();
        (energy / samples.len() as f64).sqrt()
    }

    #[test]
    fn slower_speech_is_longer_and_not_deeper() {
        // From a deep man's voice to a child's, at the rates engines and servers use.
        for (pitch, rate) in [
            (85.0, 22_050),
            (120.0, 24_000),
            (210.0, 16_000),
            (330.0, 48_000),
        ] {
            let normal = tone(pitch, rate, 1.0);
            for speed in [0.5, 0.7, 0.9] {
                let slow = stretch(&normal, rate, speed);
                let expected = (normal.len() as f64 / speed).round() as usize;
                assert_eq!(slow.len(), expected);
                // Without the edges, where the tone begins and ends at once.
                let middle = &slow[slow.len() / 8..slow.len() * 7 / 8];
                let heard = frequency(middle, rate);
                assert!(
                    (heard - pitch).abs() < pitch * 0.03,
                    "{pitch} Hz became {heard} Hz at {speed}"
                );
                // The pieces fit together: they neither cancel nor add up.
                let ratio = loudness(middle) / loudness(&normal);
                assert!(
                    (0.95..1.05).contains(&ratio),
                    "{pitch} Hz at {speed}: {ratio}"
                );
            }
        }
    }

    #[test]
    fn slower_speech_keeps_its_order_and_its_pauses() {
        // Silence, a high tone, silence, a low tone.
        let rate = 24_000;
        let mut normal = vec![0; 6_000];
        normal.extend(tone(400.0, rate, 0.25));
        normal.extend([0; 6_000]);
        normal.extend(tone(150.0, rate, 0.25));
        let slow = stretch(&normal, rate, 0.5);
        assert_eq!(slow.len(), 48_000);
        let part = |from: usize, to: usize| &slow[from..to];
        assert!(part(0, 11_000).iter().all(|sample| *sample == 0));
        assert!((frequency(part(13_500, 22_500), rate) - 400.0).abs() < 15.0);
        assert!(loudness(part(25_500, 34_500)) < 50.0);
        assert!((frequency(part(37_500, 46_500), rate) - 150.0).abs() < 15.0);
    }

    #[test]
    fn a_sound_too_short_to_stretch_stays_as_it_is() {
        assert!(stretch(&[], 24_000, 0.7).is_empty());
        assert_eq!(stretch(&[5; 100], 24_000, 0.7), [5; 100]);
        let normal = tone(200.0, 24_000, 0.5);
        assert_eq!(stretch(&normal, 24_000, 1.0), normal);
    }

    #[test]
    fn silence_goes_before_and_after() {
        let sound = Sound {
            rate: 10_000,
            samples: vec![7; 100],
        };
        let padded = sound.with_silence();
        assert_eq!(padded.samples.len(), 1_200 + 100 + 800);
        assert!(padded.samples[..1_200].iter().all(|sample| *sample == 0));
        assert_eq!(padded.samples[1_200..1_300], [7; 100]);
        assert!(padded.samples[1_300..].iter().all(|sample| *sample == 0));
    }

    #[test]
    fn a_wav_file_is_read_whatever_length_it_claims() {
        let sound = Sound {
            rate: 24_000,
            samples: tone(200.0, 24_000, 0.1),
        };
        let wav = sound.wav();
        assert_eq!(Sound::read(&wav).unwrap(), sound);
        // Written before the length was known: nothing, the most possible, only the first piece.
        for length in [0u32, u32::MAX, 0x7FFF_FFFF, 960] {
            let mut streamed = wav.clone();
            streamed[4..8].copy_from_slice(&length.to_le_bytes());
            streamed[40..44].copy_from_slice(&length.to_le_bytes());
            assert_eq!(Sound::read(&streamed).unwrap(), sound, "{length:x}");
        }
        // A chunk behind the sound is not sound.
        let mut tagged = wav.clone();
        tagged.extend(b"LIST\x04\x00\x00\x00INFO");
        assert_eq!(Sound::read(&tagged).unwrap(), sound);
        for bytes in [
            &b"ID3\x04 an mp3 file, not a wav"[..],
            b"{\"error\": 1}",
            b"",
            &wav[..30],
        ] {
            assert!(Sound::read(bytes).is_err());
        }
    }

    #[test]
    fn two_channels_and_other_sample_sizes_become_one_channel() {
        // Two channels of 32-bit floating point numbers.
        let mut wav = b"RIFF\0\0\0\0WAVEfmt \x10\0\0\0\x03\0\x02\0".to_vec();
        wav.extend(44_100u32.to_le_bytes());
        wav.extend((44_100u32 * 8).to_le_bytes());
        wav.extend([8, 0, 32, 0]);
        wav.extend(b"data\x10\0\0\0");
        for sample in [0.5f32, 0.0, -1.0, -1.0] {
            wav.extend(sample.to_le_bytes());
        }
        let sound = Sound::read(&wav).unwrap();
        assert_eq!(sound.rate, 44_100);
        assert_eq!(sound.samples, [8_192, -32_767]);
    }

    #[test]
    fn the_peak_tells_speech_from_silence() {
        let of = |samples: Vec<i16>| {
            Sound {
                rate: 16_000,
                samples,
            }
            .peak()
        };
        assert_eq!(of(vec![0; 16_000]), 0.0);
        assert_eq!(of(vec![]), 0.0);
        let mut word = vec![0; 16_000];
        word.extend(tone(200.0, 16_000, 0.1));
        assert!((0.2..0.3).contains(&of(word)));
    }
}
