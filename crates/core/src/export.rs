//! Makes an MP3 of a recording with FLAME, at the bitrate the user picked: what Export does for
//! a WAV, AIFF or FLAC. The recording is only read. Its chapters and tags go in afterwards,
//! through [`crate::chapters::embed`].

use std::fmt;
use std::fs::File;
use std::io::{self, BufWriter, Seek, SeekFrom, Write};
use std::path::Path;
use std::sync::atomic::{AtomicBool, Ordering};

use hindsight_flame::{Encoder, FlameError, Settings, own_gain};

use crate::audio::{AudioError, Decoder, verify_decode_complete};

/// The bitrates offered, in kbps.
pub const BITRATES: [u32; 6] = [96, 128, 160, 192, 256, 320];
/// Ray's pick, by ear, from a set encoded at 96, 128 and 192 (2026-12-27).
pub const DEFAULT_BITRATE: u32 = 128;

/// The loudest peak LAME's own gain leaves at the bitrates where it turns the level down most.
/// A recording that peaks below this keeps its level; a louder one is turned down to it, and
/// never by more than LAME would.
const CEILING: f32 = 0.95;

#[derive(Debug)]
pub enum ExportError {
    Cancelled,
    Audio(AudioError),
    Encoder(FlameError),
    Io(io::Error),
}

impl fmt::Display for ExportError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            ExportError::Cancelled => write!(f, "cancelled"),
            ExportError::Audio(e) => write!(f, "{e}"),
            ExportError::Encoder(e) => write!(f, "{e}"),
            ExportError::Io(e) => write!(f, "{e}"),
        }
    }
}

impl std::error::Error for ExportError {}

impl From<AudioError> for ExportError {
    fn from(e: AudioError) -> Self {
        ExportError::Audio(e)
    }
}
impl From<FlameError> for ExportError {
    fn from(e: FlameError) -> Self {
        ExportError::Encoder(e)
    }
}
impl From<io::Error> for ExportError {
    fn from(e: io::Error) -> Self {
        ExportError::Io(e)
    }
}

/// What reading a recording through once finds.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Scan {
    pub rate: u32,
    pub channels: usize,
    pub frames: u64,
    /// The loudest sample, where 1.0 is full scale.
    pub peak: f32,
}

impl Scan {
    pub fn seconds(&self) -> f64 {
        self.frames as f64 / self.rate as f64
    }
}

/// Reads all of `audio`, calling `each` with every stretch of samples and `progress` with how
/// many frames are done.
fn read(
    audio: &Path,
    cancelled: &AtomicBool,
    mut each: impl FnMut(&[i32]) -> Result<(), ExportError>,
    progress: &mut dyn FnMut(u64),
) -> Result<Scan, ExportError> {
    let mut decoder = Decoder::open(audio)?;
    let (rate, stated) = (decoder.rate(), decoder.stated_frames());
    let (mut samples, mut buf, mut peak) = (0u64, Vec::new(), 0u32);
    while decoder.next_samples(&mut buf)? {
        if cancelled.load(Ordering::Relaxed) {
            return Err(ExportError::Cancelled);
        }
        peak = buf.iter().fold(peak, |p, s| p.max(s.unsigned_abs()));
        each(&buf)?;
        samples += buf.len() as u64;
        progress(samples / decoder.channels().max(1) as u64);
    }
    let channels = decoder.channels().max(1);
    let frames = samples / channels as u64;
    let seconds = |n: u64| n as f64 / rate as f64;
    verify_decode_complete(seconds(frames), stated.map(seconds))?;
    if frames == 0 {
        return Err(AudioError::Unreadable("it holds no audio".into()).into());
    }
    Ok(Scan {
        rate,
        channels,
        frames,
        peak: (f64::from(peak) / 2f64.powi(31)) as f32,
    })
}

/// Reads the recording through: its length, whether all of it is there (a file still
/// downloading isn't), and how loud it gets.
pub fn scan(audio: &Path, cancelled: &AtomicBool) -> Result<Scan, ExportError> {
    read(audio, cancelled, |_| Ok(()), &mut |_| {})
}

/// The gain that keeps a recording's own level, unless it peaks so near full scale that the MP3
/// could clip. `own` is what LAME would have used.
fn gain(peak: f32, own: f32) -> f32 {
    if peak <= CEILING {
        1.0
    } else {
        (CEILING / peak).clamp(own.min(1.0), 1.0)
    }
}

/// Encodes `audio` into `out` at `kbps`, calling `progress` with how far along it is, from 0
/// to 1. `scan` is [`scan`]'s answer for the same file.
pub fn encode(
    audio: &Path,
    scan: &Scan,
    kbps: u32,
    out: &mut File,
    cancelled: &AtomicBool,
    progress: &mut dyn FnMut(f64),
) -> Result<(), ExportError> {
    let settings = Settings {
        rate: scan.rate,
        channels: scan.channels,
        kbps,
        frames: scan.frames,
    };
    let mut encoder = Encoder::new(settings, gain(scan.peak, own_gain(settings)?))?;
    let mut writer = BufWriter::with_capacity(1 << 20, &mut *out);
    let mut mp3 = Vec::new();
    let again = read(
        audio,
        cancelled,
        |samples| {
            mp3.clear();
            encoder.encode(samples, &mut mp3)?;
            Ok(writer.write_all(&mp3)?)
        },
        &mut |frames| progress(frames as f64 / scan.frames as f64),
    )?;
    if again.frames != scan.frames {
        return Err(AudioError::Unreadable("it changed while it was being read".into()).into());
    }
    let end = encoder.finish()?;
    writer.write_all(&end.tail)?;
    writer.flush()?;
    drop(writer);
    out.seek(SeekFrom::Start(0))?;
    out.write_all(&end.header)?;
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    const RATE: u32 = 48_000;

    /// A tone in 24-bit stereo, left louder than right, as a WAV or an AIFF.
    fn recording(path: &Path, seconds: u32, level: f64, aiff: bool) {
        let frames = RATE * seconds;
        let mut data: Vec<u8> = Vec::new();
        for i in 0..frames {
            let x = (f64::from(i) * 440.0 * std::f64::consts::TAU / f64::from(RATE)).sin();
            for v in [x * level, x * level * 0.5] {
                let s = (v * 8_388_607.0) as i32;
                if aiff {
                    data.extend(&s.to_be_bytes()[1..]);
                } else {
                    data.extend(&s.to_le_bytes()[..3]);
                }
            }
        }
        let size = data.len() as u32;
        let mut b = Vec::new();
        if aiff {
            b.extend(b"FORM");
            b.extend((4 + 26 + 16 + size).to_be_bytes());
            b.extend(b"AIFFCOMM");
            b.extend(18u32.to_be_bytes());
            b.extend(2u16.to_be_bytes());
            b.extend(frames.to_be_bytes());
            b.extend(24u16.to_be_bytes());
            // 48000 as an 80-bit float.
            b.extend([0x40, 0x0E, 0xBB, 0x80, 0, 0, 0, 0, 0, 0]);
            b.extend(b"SSND");
            b.extend((8 + size).to_be_bytes());
            b.extend([0; 8]);
        } else {
            b.extend(b"RIFF");
            b.extend((36 + size).to_le_bytes());
            b.extend(b"WAVEfmt ");
            b.extend(16u32.to_le_bytes());
            b.extend(1u16.to_le_bytes());
            b.extend(2u16.to_le_bytes());
            b.extend(RATE.to_le_bytes());
            b.extend((RATE * 6).to_le_bytes());
            b.extend(6u16.to_le_bytes());
            b.extend(24u16.to_le_bytes());
            b.extend(b"data");
            b.extend(size.to_le_bytes());
        }
        b.extend(data);
        std::fs::write(path, b).unwrap();
    }

    fn go(audio: &Path, out: &Path, kbps: u32) -> Scan {
        let no = AtomicBool::new(false);
        let found = scan(audio, &no).unwrap();
        let mut last = 0.0;
        encode(
            audio,
            &found,
            kbps,
            &mut File::create(out).unwrap(),
            &no,
            &mut |p| {
                assert!(p >= last && p <= 1.0);
                last = p;
            },
        )
        .unwrap();
        assert_eq!(last, 1.0);
        found
    }

    #[test]
    fn an_uncompressed_recording_becomes_an_mp3_of_the_same_length_and_level() {
        let dir = tempfile::tempdir().unwrap();
        for (name, aiff) in [("set.wav", false), ("set.aiff", true), ("set.aif", true)] {
            let (audio, mp3) = (dir.path().join(name), dir.path().join("out.mp3"));
            recording(&audio, 3, 0.5, aiff);
            let before = std::fs::read(&audio).unwrap();
            let found = go(&audio, &mp3, 128);
            assert_eq!((found.channels, found.frames), (2, 144_000), "{name}");
            assert!((found.peak - 0.5).abs() < 1e-4, "{name}: {}", found.peak);
            assert_eq!(std::fs::read(&audio).unwrap(), before, "only read");

            // Gapless: exactly as long, so the chapters line up. LAME alone would be at 0.475.
            let made = scan(&mp3, &AtomicBool::new(false)).unwrap();
            assert_eq!((made.rate, made.frames), (RATE, found.frames), "{name}");
            assert!((made.peak - 0.5).abs() < 0.01, "{name}: {}", made.peak);
        }
    }

    #[test]
    fn only_a_recording_near_full_scale_is_turned_down() {
        assert_eq!(gain(0.5, 0.95), 1.0);
        assert_eq!(gain(0.95, 0.95), 1.0);
        assert!((gain(1.0, 0.95) - 0.95).abs() < 1e-6);
        assert!((gain(0.97, 0.95) - 0.95 / 0.97).abs() < 1e-6);
        // Never further than LAME would have.
        assert!((gain(1.0, 0.97) - 0.97).abs() < 1e-6);
        assert_eq!(gain(1.0, 1.0), 1.0);
    }

    #[test]
    fn a_cancelled_or_cut_short_recording_makes_nothing() {
        let dir = tempfile::tempdir().unwrap();
        let audio = dir.path().join("set.wav");
        recording(&audio, 10, 0.5, false);
        let cancelled = scan(&audio, &AtomicBool::new(true));
        assert!(matches!(cancelled, Err(ExportError::Cancelled)));

        // Still downloading: the header states ten seconds, and four are there.
        let bytes = std::fs::read(&audio).unwrap();
        std::fs::write(&audio, &bytes[..bytes.len() * 4 / 10]).unwrap();
        assert!(scan(&audio, &AtomicBool::new(false)).is_err());
    }

    #[test]
    fn the_default_is_one_of_the_choices() {
        assert!(BITRATES.contains(&DEFAULT_BITRATE));
    }
}
