//! Export: a new MP3 made from the set's recording with FLAME, its chapters, cover and tags in
//! place. It runs in the background from a copy of the set as saved, one at a time, and the page
//! polls `/api/export/job`. A set that's already an MP3 only gets its tags written, by
//! `/api/chapters`, so it's never compressed twice.

use std::fs;
use std::io;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex, MutexGuard};
use std::time::{Duration, Instant, UNIX_EPOCH};

use serde_json::{Map, Value, json};

use hindsight_core::audio::{Decoder, undecoded_seconds};
use hindsight_core::chapters::{self, MAX_CHAPTERS};
use hindsight_core::export::{self, BITRATES, DEFAULT_BITRATE, ExportError};
use hindsight_core::model::Tracklist;
use hindsight_core::model::episode::{EpisodeTags, episode_tags_in};
use hindsight_core::model::fileio::atomic_replace;

use crate::Editor;
use crate::http::{Reply, Request};
use crate::session::{Phase, is_mp3_file};

/// What a new MP3 is worth making from, beside the set's own MP3.
const LOSSLESS: [&str; 4] = ["wav", "aiff", "aif", "flac"];

/// How far apart a recording and the set's MP3 can be and still be the same recording: more,
/// and one was trimmed, so the chapters would land in the wrong places.
const SAME_LENGTH: f64 = 2.0;

/// How long closing the window waits for an export to notice it was cancelled.
const CANCEL_WAIT: Duration = Duration::from_secs(3);

/// Where the one export is.
#[derive(Clone, Debug, Default)]
enum Job {
    #[default]
    None,
    Running {
        name: String,
        /// "reading", "artwork", "encoding" or "writing".
        stage: &'static str,
        done: f64,
    },
    Done(Made),
    Failed {
        name: String,
        why: String,
    },
    Cancelled,
}

#[derive(Clone, Debug)]
struct Made {
    path: PathBuf,
    size: u64,
    chapters: usize,
    images: usize,
    cover: bool,
}

#[derive(Default)]
pub(crate) struct Exports {
    job: Mutex<Job>,
    cancelled: Arc<AtomicBool>,
}

impl Exports {
    fn job(&self) -> MutexGuard<'_, Job> {
        self.job.lock().unwrap_or_else(|e| e.into_inner())
    }

    fn at(&self, now: &'static str, how_far: f64) {
        if let Job::Running { stage, done, .. } = &mut *self.job() {
            (*stage, *done) = (now, how_far);
        }
    }

    /// The MP3 the last export made, if it finished.
    pub(crate) fn made(&self) -> Option<PathBuf> {
        match &*self.job() {
            Job::Done(m) => Some(m.path.clone()),
            _ => None,
        }
    }

    fn running(&self) -> bool {
        matches!(*self.job(), Job::Running { .. })
    }
}

/// Everything one export needs, copied out of the set.
struct Order {
    from: PathBuf,
    to: PathBuf,
    replace: bool,
    kbps: u32,
    tracklist: Tracklist,
    tracklist_path: PathBuf,
    tags: EpisodeTags,
}

pub(crate) fn file_name(path: &Path) -> String {
    path.file_name()
        .unwrap_or_default()
        .to_string_lossy()
        .into_owned()
}

fn has_extension(path: &Path, of: &[&str]) -> bool {
    path.extension()
        .is_some_and(|e| of.iter().any(|x| e.eq_ignore_ascii_case(x)))
}

/// A recording's length: what its header states, read at once, else counted from its packets.
pub(crate) fn length(path: &Path) -> Option<f64> {
    let decoder = Decoder::open(path).ok()?;
    match decoder.stated_frames() {
        Some(n) => Some(n as f64 / f64::from(decoder.rate())),
        None => undecoded_seconds(path).ok(),
    }
}

/// What a new MP3 would be made from: the set's own recording, or, when that's an MP3, the
/// uncompressed one of the same name and length beside it.
fn source(audio: &Path) -> Option<(PathBuf, f64)> {
    if !audio.is_file() {
        return None;
    }
    if !is_mp3_file(audio) {
        return Some((audio.to_path_buf(), length(audio)?));
    }
    let beside = LOSSLESS
        .iter()
        .map(|ext| audio.with_extension(ext))
        .find(|p| p.is_file())?;
    let (theirs, ours) = (length(&beside)?, length(audio)?);
    ((theirs - ours).abs() <= SAME_LENGTH).then_some((beside, theirs))
}

/// `name` as a file beside the recording: one plain name, `.mp3` added when it's missing.
pub(crate) fn target(folder: &Path, name: &str) -> Result<PathBuf, String> {
    let name = name.trim();
    let stem = match name
        .len()
        .checked_sub(4)
        .and_then(|at| name.split_at_checked(at))
    {
        Some((stem, ext)) if ext.eq_ignore_ascii_case(".mp3") => stem.trim_end(),
        _ => name,
    };
    if stem.is_empty() {
        return Err("give the MP3 a name".into());
    }
    if stem.starts_with('.') || stem.contains(['/', ':', '\0']) || stem.len() > 240 {
        return Err("that name can't be used for a file".into());
    }
    Ok(folder.join(format!("{stem}.mp3")))
}

/// What's already at `path`: its size and when it changed, for the page to say.
fn already(path: &Path) -> Value {
    let Ok(m) = fs::symlink_metadata(path) else {
        return Value::Null;
    };
    let modified = m
        .modified()
        .ok()
        .and_then(|t| t.duration_since(UNIX_EPOCH).ok())
        .map(|d| d.as_millis() as u64);
    json!({"name": file_name(path), "size": m.len(), "modified": modified})
}

impl Editor {
    pub(crate) fn set_audio(&self) -> Result<PathBuf, Reply> {
        match &self.state().phase {
            Phase::Live(_) => Err(Reply::error(409, "still identifying")),
            Phase::Empty => Err(Reply::error(409, "no set is open")),
            Phase::Editing(set) => set
                .audio
                .clone()
                .ok_or_else(|| Reply::error(400, "the set's recording isn't beside it")),
        }
    }

    /// What the sheet opens with. `?name=` asks only what's already there under that name.
    pub(crate) fn export_info(&self, req: &Request) -> Reply {
        let audio = match self.set_audio() {
            Ok(a) => a,
            Err(refused) => return refused,
        };
        let folder = audio.parent().unwrap_or(Path::new(""));
        if let Some(name) = req.param("name") {
            return match target(folder, &name) {
                Ok(path) => Reply::ok(json!({"ok": true, "already": already(&path)})),
                Err(why) => Reply::ok(json!({"ok": false, "error": why})),
            };
        }
        let from = source(&audio).map(|(path, seconds)| {
            json!({
                "name": file_name(&path),
                "seconds": seconds,
                "lossless": has_extension(&path, &LOSSLESS),
            })
        });
        let stem = audio.file_stem().unwrap_or_default().to_string_lossy();
        Reply::ok(json!({
            "ok": true,
            // The set's own MP3, whose tags can be written without compressing it again.
            "tags": is_mp3_file(&audio).then(|| file_name(&audio)),
            "from": from,
            "folder": file_name(folder),
            "name": stem,
            "bitrates": BITRATES,
            "bitrate": DEFAULT_BITRATE,
        }))
    }

    pub(crate) fn export_job(&self) -> Reply {
        Reply::ok(match &*self.exports.job() {
            Job::None => json!({"state": "none"}),
            Job::Running { name, stage, done } => {
                json!({"state": "running", "name": name, "stage": stage, "done": done})
            }
            Job::Done(m) => json!({
                "state": "done",
                "name": file_name(&m.path),
                "size": m.size,
                "chapters": m.chapters,
                "images": m.images,
                "cover": m.cover,
            }),
            Job::Failed { name, why } => json!({"state": "failed", "name": name, "error": why}),
            Job::Cancelled => json!({"state": "cancelled"}),
        })
    }

    /// Starts an export of the set as saved (the page saves first).
    pub(crate) fn export(self: &Arc<Self>, body: &Map<String, Value>) -> Result<Value, Reply> {
        let kbps = body
            .get("bitrate")
            .and_then(Value::as_u64)
            .and_then(|k| BITRATES.into_iter().find(|b| u64::from(*b) == k))
            .ok_or_else(|| Reply::error(400, "bitrate must be one of the choices"))?;
        let name = body.get("name").and_then(Value::as_str).unwrap_or_default();
        let replace = body.get("replace").and_then(Value::as_bool) == Some(true);
        let audio = self.set_audio()?;
        let (from, _) = source(&audio)
            .ok_or_else(|| Reply::error(400, "there's no recording to make an MP3 from"))?;
        let to = target(audio.parent().unwrap_or(Path::new("")), name)
            .map_err(|why| Reply::error(400, why))?;
        if !already(&to).is_null() && !replace {
            return Err(Reply::error(
                409,
                format!("{} is already there", file_name(&to)),
            ));
        }
        let (tracklist, tracklist_path) = match &self.state().phase {
            Phase::Editing(set) => (set.tracklist.clone(), set.tracklist_path.clone()),
            _ => return Err(Reply::error(409, "no set is open")),
        };
        // Known now, rather than after two minutes of encoding.
        match tracklist.tracks.iter().filter(|t| !t.rejected).count() {
            0 => return Err(Reply::error(400, "there are no tracks to mark")),
            n if n > MAX_CHAPTERS => {
                let why = format!("an MP3 can list {MAX_CHAPTERS} chapters, and this set has {n}");
                return Err(Reply::error(400, why));
            }
            _ => {}
        }
        let order = Order {
            tags: episode_tags_in(&self.config.config_dir, &tracklist_path),
            from,
            to,
            replace,
            kbps,
            tracklist,
            tracklist_path,
        };
        {
            let mut job = self.exports.job();
            if matches!(*job, Job::Running { .. }) {
                return Err(Reply::error(409, "already exporting"));
            }
            self.exports.cancelled.store(false, Ordering::SeqCst);
            *job = Job::Running {
                name: file_name(&order.to),
                stage: "reading",
                done: 0.0,
            };
        }
        let editor = self.clone();
        std::thread::Builder::new()
            .name("hindsight-export".into())
            .spawn(move || {
                // A panic would otherwise leave it running forever, and refuse every other.
                let made =
                    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| editor.make(&order)))
                        .unwrap_or_else(|_| Err(io::Error::other("the export crashed").into()));
                *editor.exports.job() = match made {
                    Ok(made) => Job::Done(made),
                    Err(ExportError::Cancelled) => Job::Cancelled,
                    Err(e) => {
                        log::warn!("exporting {}: {e}", order.to.display());
                        Job::Failed {
                            name: file_name(&order.to),
                            why: e.to_string(),
                        }
                    }
                };
            })
            .expect("spawn the export thread");
        Ok(json!({"ok": true}))
    }

    /// The export itself. The MP3 is made in the system's temporary folder, so a half-made one
    /// never sits beside the set (or syncs to iCloud), and only a finished one is put there.
    fn make(&self, order: &Order) -> Result<Made, ExportError> {
        let cancelled = &*self.exports.cancelled;
        let stop = || match cancelled.load(Ordering::SeqCst) {
            true => Err(ExportError::Cancelled),
            false => Ok(()),
        };
        let scan = export::scan(&order.from, cancelled)?;
        self.exports.at("artwork", 0.0);
        let prepared = chapters::prepare(
            &order.tracklist,
            &order.tracklist_path,
            (scan.seconds() * 1000.0) as u32,
            &order.tags,
            None,
            true,
            &self.config.artwork,
            &mut |_| {},
        );
        stop()?;
        self.exports.at("encoding", 0.0);
        let mut made = tempfile::Builder::new()
            .prefix("hindsight-export-")
            .suffix(".mp3")
            .tempfile()?;
        export::encode(
            &order.from,
            &scan,
            order.kbps,
            made.as_file_mut(),
            cancelled,
            &mut |done| self.exports.at("encoding", done),
        )?;
        self.exports.at("writing", 1.0);
        chapters::embed(made.path(), &prepared.episode, &prepared.chapters)
            .map_err(io::Error::other)?;
        // Not while an embed or a save writes the set's files.
        let _writing = self.writing.lock().unwrap_or_else(|e| e.into_inner());
        stop()?;
        if !order.replace && !already(&order.to).is_null() {
            let why = format!("{} is already there", file_name(&order.to));
            return Err(io::Error::new(io::ErrorKind::AlreadyExists, why).into());
        }
        // By path: the embed renamed a new file over the one the handle has open.
        let mut finished = fs::File::open(made.path())?;
        atomic_replace(&order.to, |out| io::copy(&mut finished, out).map(|_| ()))?;
        self.keep_exported(&order.tracklist, &order.tracklist_path);
        Ok(Made {
            size: fs::metadata(&order.to)?.len(),
            path: order.to.clone(),
            chapters: prepared.chapters.len(),
            images: prepared.images(),
            cover: prepared.cover_from.is_some(),
        })
    }

    /// Stops an export, leaving nothing behind, and waits a moment for it to clean up: before
    /// the window closes, and when the app quits.
    pub fn cancel_export(&self) {
        self.exports.cancelled.store(true, Ordering::SeqCst);
        let since = Instant::now();
        while self.exports.running() && since.elapsed() < CANCEL_WAIT {
            std::thread::sleep(Duration::from_millis(20));
        }
    }

    pub(crate) fn stop_export(&self) -> Value {
        self.exports.cancelled.store(true, Ordering::SeqCst);
        json!({"ok": true})
    }

    /// Shows the finished MP3 in Finder.
    pub(crate) fn reveal_export(&self) -> Result<Value, Reply> {
        let path = match &*self.exports.job() {
            Job::Done(m) if m.path.exists() => m.path.clone(),
            _ => return Err(Reply::error(409, "the MP3 isn't there any more")),
        };
        (self.config.reveal)(&path);
        Ok(json!({"ok": true}))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_name_is_one_file_beside_the_recording() {
        let to = |name| target(Path::new("/sets"), name).map(|p| p.display().to_string());
        assert_eq!(to("Keys").unwrap(), "/sets/Keys.mp3");
        assert_eq!(to(" Keys.MP3 ").unwrap(), "/sets/Keys.mp3");
        assert_eq!(to("v1.2 🎧").unwrap(), "/sets/v1.2 🎧.mp3");
        for bad in ["", "  ", ".mp3", "../x", "a/b", ".hidden", "a:b"] {
            assert!(to(bad).is_err(), "{bad:?}");
        }
        assert!(to(&"x".repeat(300)).is_err());
    }
}
