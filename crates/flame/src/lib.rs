//! Constant-bitrate MP3 encoding with FLAME (`vendor/README.md`), behind a small safe interface.
//!
//! Every setting is FLAME's own default for the bitrate, except the level: LAME turns the input
//! down a little at lower bitrates (5% up to 160 kbps) to leave the decoder headroom, and
//! [`Encoder::new`] takes the gain the caller wants instead.

use std::ffi::{c_float, c_int, c_uchar, c_ulong, c_void};
use std::fmt;
use std::ptr::{NonNull, null_mut};

/// `lame_global_flags`, which only the library looks inside.
type Lame = c_void;

const JOINT_STEREO: c_int = 1;
const MONO: c_int = 3;
const VBR_OFF: c_int = 0;

unsafe extern "C" {
    fn lame_init() -> *mut Lame;
    fn lame_close(gfp: *mut Lame) -> c_int;
    fn lame_set_num_samples(gfp: *mut Lame, n: c_ulong) -> c_int;
    fn lame_set_in_samplerate(gfp: *mut Lame, hz: c_int) -> c_int;
    fn lame_set_num_channels(gfp: *mut Lame, n: c_int) -> c_int;
    fn lame_set_mode(gfp: *mut Lame, mode: c_int) -> c_int;
    fn lame_set_VBR(gfp: *mut Lame, mode: c_int) -> c_int;
    fn lame_set_brate(gfp: *mut Lame, kbps: c_int) -> c_int;
    fn lame_set_scale(gfp: *mut Lame, scale: c_float) -> c_int;
    fn lame_get_scale(gfp: *const Lame) -> c_float;
    fn lame_set_write_id3tag_automatic(gfp: *mut Lame, on: c_int);
    fn lame_init_params(gfp: *mut Lame) -> c_int;
    fn lame_encode_buffer_int(
        gfp: *mut Lame,
        left: *const c_int,
        right: *const c_int,
        frames: c_int,
        out: *mut c_uchar,
        size: c_int,
    ) -> c_int;
    fn lame_encode_buffer_interleaved_int(
        gfp: *mut Lame,
        pcm: *const c_int,
        frames: c_int,
        out: *mut c_uchar,
        size: c_int,
    ) -> c_int;
    fn lame_encode_flush(gfp: *mut Lame, out: *mut c_uchar, size: c_int) -> c_int;
    fn lame_get_lametag_frame(gfp: *const Lame, out: *mut c_uchar, size: usize) -> usize;
}

/// What the recording holds and what to make of it.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Settings {
    /// The recording's sample rate. Above 48 kHz it's resampled to 48 or 44.1.
    pub rate: u32,
    /// 1 or 2.
    pub channels: usize,
    pub kbps: u32,
    /// The recording's length in frames, for the header players read it from.
    pub frames: u64,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum FlameError {
    /// FLAME doesn't take these settings.
    Settings(String),
    /// Its error code from an encoding call.
    Encoding(i32),
}

impl fmt::Display for FlameError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            FlameError::Settings(why) => write!(f, "can't make an MP3 of this: {why}"),
            FlameError::Encoding(code) => write!(f, "the MP3 encoder failed (code {code})"),
        }
    }
}

impl std::error::Error for FlameError {}

/// Owns one `lame_global_flags`.
struct Handle(NonNull<Lame>);

// The library keeps an encoder's state in its handle, so one can move between threads.
unsafe impl Send for Handle {}

impl Drop for Handle {
    fn drop(&mut self) {
        unsafe { lame_close(self.0.as_ptr()) };
    }
}

impl Handle {
    fn open(s: &Settings, scale: f32) -> Result<Handle, FlameError> {
        if !(1..=2).contains(&s.channels) {
            return Err(FlameError::Settings(format!("{} channels", s.channels)));
        }
        let number = |n: u32| {
            c_int::try_from(n).map_err(|_| FlameError::Settings("a number too large".into()))
        };
        let (rate, kbps) = (number(s.rate)?, number(s.kbps)?);
        let handle = Handle(
            NonNull::new(unsafe { lame_init() })
                .ok_or_else(|| FlameError::Settings("out of memory".into()))?,
        );
        let g = handle.0.as_ptr();
        let mode = if s.channels == 1 { MONO } else { JOINT_STEREO };
        let ok = unsafe {
            lame_set_write_id3tag_automatic(g, 0);
            [
                lame_set_num_samples(g, s.frames as c_ulong),
                lame_set_in_samplerate(g, rate),
                lame_set_num_channels(g, s.channels as c_int),
                lame_set_mode(g, mode),
                lame_set_VBR(g, VBR_OFF),
                lame_set_brate(g, kbps),
                lame_set_scale(g, scale),
                lame_init_params(g),
            ]
        };
        if ok.iter().any(|&r| r < 0) {
            return Err(FlameError::Settings(format!(
                "{} Hz at {} kbps",
                s.rate, s.kbps
            )));
        }
        Ok(handle)
    }
}

/// An MP3 being made. Its first frame is a placeholder until [`Encoder::finish`] gives the real
/// one, which holds the length and the gapless trim.
pub struct Encoder {
    handle: Handle,
    channels: usize,
}

/// The end of an MP3.
pub struct Finished {
    /// The last bytes, to append.
    pub tail: Vec<u8>,
    /// The header frame, to write over the start of what was encoded.
    pub header: Vec<u8>,
}

impl Encoder {
    /// `gain` is what the recording's level is multiplied by: 1.0 keeps it.
    pub fn new(settings: Settings, gain: f32) -> Result<Encoder, FlameError> {
        // LAME multiplies the scale it's given by its own, so divide that out first.
        let own = own_gain(settings)?;
        Ok(Encoder {
            handle: Handle::open(&settings, gain / own)?,
            channels: settings.channels,
        })
    }

    /// Encodes interleaved samples at full 32-bit scale, appending what's ready to `out`.
    pub fn encode(&mut self, pcm: &[i32], out: &mut Vec<u8>) -> Result<(), FlameError> {
        // Short enough that every count fits the library's ints.
        for part in pcm.chunks(self.channels * 65536) {
            let frames = part.len() / self.channels;
            // lame.h's worst case for one call, 1.25 bytes a frame and 7200, with room for a low
            // rate it resamples up (8 to 48 kHz at most).
            let room = frames * 8 + 7200;
            let at = out.len();
            out.resize(at + room, 0);
            let (g, src, dst) = (
                self.handle.0.as_ptr(),
                part.as_ptr(),
                out[at..].as_mut_ptr(),
            );
            let n = unsafe {
                if self.channels == 1 {
                    lame_encode_buffer_int(g, src, src, frames as c_int, dst, room as c_int)
                } else {
                    lame_encode_buffer_interleaved_int(g, src, frames as c_int, dst, room as c_int)
                }
            };
            out.truncate(at + n.max(0) as usize);
            if n < 0 {
                return Err(FlameError::Encoding(n));
            }
        }
        Ok(())
    }

    pub fn finish(self) -> Result<Finished, FlameError> {
        let g = self.handle.0.as_ptr();
        // Far past LAME_FLAME_FLUSH_BUFFER_SIZE, whatever its lookahead.
        let mut tail = vec![0; 1 << 18];
        let n = unsafe { lame_encode_flush(g, tail.as_mut_ptr(), tail.len() as c_int) };
        if n < 0 {
            return Err(FlameError::Encoding(n));
        }
        tail.truncate(n as usize);
        let size = unsafe { lame_get_lametag_frame(g, null_mut(), 0) };
        let mut header = vec![0; size];
        let written = unsafe { lame_get_lametag_frame(g, header.as_mut_ptr(), header.len()) };
        header.truncate(if written <= size { written } else { 0 });
        Ok(Finished { tail, header })
    }
}

/// What LAME would multiply the level by at these settings: 0.95 up to 160 kbps, rising to 1.
pub fn own_gain(settings: Settings) -> Result<f32, FlameError> {
    let probe = Handle::open(&settings, 1.0)?;
    let own = unsafe { lame_get_scale(probe.0.as_ptr()) };
    Ok(if own > 0.0 { own } else { 1.0 })
}

#[cfg(test)]
mod tests {
    use super::*;

    fn settings(channels: usize, kbps: u32) -> Settings {
        Settings {
            rate: 48_000,
            channels,
            kbps,
            frames: 96_000,
        }
    }

    fn encode(s: Settings) -> Vec<u8> {
        let mut enc = Encoder::new(s, 1.0).unwrap();
        let mut pcm = Vec::new();
        for i in 0..s.frames {
            let x = (i as f64 * 440.0 * std::f64::consts::TAU / s.rate as f64).sin() * 0.5;
            pcm.extend(std::iter::repeat_n(
                (x * i32::MAX as f64) as i32,
                s.channels,
            ));
        }
        let mut out = Vec::new();
        for part in pcm.chunks(1000 * s.channels) {
            enc.encode(part, &mut out).unwrap();
        }
        let end = enc.finish().unwrap();
        out.extend(&end.tail);
        assert!(!end.header.is_empty());
        out[..end.header.len()].copy_from_slice(&end.header);
        out
    }

    #[test]
    fn lame_turns_the_level_down_at_lower_bitrates() {
        assert!((own_gain(settings(2, 128)).unwrap() - 0.95).abs() < 1e-6);
        assert!((own_gain(settings(2, 192)).unwrap() - 0.97).abs() < 1e-6);
        assert!((own_gain(settings(2, 320)).unwrap() - 1.0).abs() < 1e-6);
    }

    #[test]
    fn two_seconds_are_two_seconds_of_constant_bitrate() {
        for (channels, kbps) in [(2, 96), (2, 128), (2, 320), (1, 64)] {
            let mp3 = encode(settings(channels, kbps));
            assert_eq!((mp3[0], mp3[1] & 0xE0), (0xFF, 0xE0), "starts on a frame");
            assert!(
                mp3.windows(4).take(400).any(|w| w == b"Info"),
                "CBR's header"
            );
            // 84 to 86 frames of 24ms: two seconds, the encoder's delay, and the header.
            let expect = (kbps * 1000 / 8 * 2) as f64;
            let ratio = mp3.len() as f64 / expect;
            assert!((1.0..1.05).contains(&ratio), "{kbps} kbps: {ratio}");
        }
    }

    #[test]
    fn what_it_cannot_encode_is_refused() {
        assert!(Encoder::new(settings(6, 128), 1.0).is_err());
        assert!(Encoder::new(settings(0, 128), 1.0).is_err());
    }
}
