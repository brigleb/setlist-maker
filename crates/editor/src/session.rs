//! What one window has open: nothing (the home screen), a run still identifying, or a set
//! being edited, and the moves between them. Python's `EditorContext`, `LiveRun` and
//! `WatchSession`, folded into one state behind one lock.

use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex, OnceLock};
use std::thread::JoinHandle;
use std::time::{Duration, Instant};

use serde_json::Value;

use hindsight_core::audio::undecoded_seconds;
use hindsight_core::engine::boundary::{BoundaryEngine, EngineConfig};
use hindsight_core::model::progress::{Ended, load_progress, progress_path_for};
use hindsight_core::model::store::AUDIO_EXTENSIONS;
use hindsight_core::model::versions::{Kind, millis};
use hindsight_core::model::{CorrectionsDb, Probe, Tracklist, find_audio_file, load_tracklist};
use hindsight_core::run::{
    self, Clock, Existing, Listener, Note, Options, Questions, Sampler, SetPaths, StopSignal,
};

use crate::Editor;

/// Click-to-sample's Shazam, opened on the first click (or why it couldn't be).
pub type SamplerSlot = Arc<OnceLock<Result<Sampler<Box<dyn Listener + Send>>, String>>>;

/// A set open for editing.
pub struct OpenSet {
    pub tracklist_path: PathBuf,
    pub audio: Option<PathBuf>,
    pub progress: PathBuf,
    /// The set as saved.
    pub tracklist: Tracklist,
    pub corrections: CorrectionsDb,
    /// The set as the page loaded it, which is what its indices name and what every save is
    /// applied to.
    pub loaded: Loaded,
    /// When the files last changed, and when a version was last kept, as [`millis`]. Zero for
    /// the second until this session keeps one.
    pub saved_at: u64,
    pub kept_at: u64,
    /// A run that stopped early and can carry on, and whether the tracklist was edited since.
    pub unfinished: Option<Unfinished>,
    /// The recording's length from its packets, once asked for.
    pub duration: OnceLock<Option<f64>>,
    /// Click-to-sample, opened on the first click.
    pub sampler: SamplerSlot,
}

/// What a page's saves start from. The page saves itself after every edit, and each save
/// carries everything it shows: applying that to the set as loaded, rather than to the last
/// save, is what lets it send a new row twice, or leave one out after an undo, and end up with
/// exactly what's on screen. Corrections too: only the name a track ends with is learned.
pub struct Loaded {
    pub tracklist: Tracklist,
    pub corrections: CorrectionsDb,
    /// The cover then, once a save has changed it.
    pub cover: Option<Option<String>>,
    /// Whether a save has landed since.
    pub changed: bool,
}

impl OpenSet {
    /// A page is loading the set as it stands: its saves start from here.
    pub fn reload(&mut self) {
        self.loaded = Loaded {
            tracklist: self.tracklist.clone(),
            corrections: self.corrections.clone(),
            cover: None,
            changed: false,
        };
    }

    pub fn duration(&self) -> Option<f64> {
        *self.duration.get_or_init(|| {
            let audio = self.audio.as_ref().filter(|a| a.is_file())?;
            undecoded_seconds(audio).ok()
        })
    }
}

/// How a live run is getting on, as its thread reports it.
#[derive(Clone, Debug, Default)]
pub struct LiveStatus {
    /// Seconds, once the recording has been measured.
    pub duration: Option<f64>,
    /// Shazam is still throttling after the backoff: the run waits for Resume.
    pub paused: Option<String>,
}

/// Where a live run listens next: the timeline's pulsing pin.
#[derive(Clone, Debug, PartialEq, serde::Serialize)]
pub struct NextProbe {
    pub t: f64,
    pub window: f64,
    pub purpose: String,
}

/// A run that stopped early and can carry on (Continue identifying), and whether the
/// tracklist was edited since, which carrying on would replace.
#[derive(Clone, Copy, Debug, PartialEq, serde::Serialize)]
pub struct Unfinished {
    pub ended: Ended,
    pub edited: bool,
}

/// The unfinished run beside `audio`, if there is one.
pub fn unfinished_run(audio: Option<&Path>) -> Option<Unfinished> {
    match run::existing(&SetPaths::new(audio?, None)) {
        Existing::Unfinished { ended, edited } => Some(Unfinished { ended, edited }),
        _ => None,
    }
}

/// An MP3 that's there: what the chapters embed writes into.
pub fn is_mp3_file(path: &Path) -> bool {
    path.is_file()
        && path
            .extension()
            .is_some_and(|e| e.eq_ignore_ascii_case("mp3"))
}

/// What the page draws while a run is live: the progress file replayed through a fresh engine,
/// which is the run's own state, since resume is replay.
#[derive(Clone)]
pub struct Snapshot {
    pub tracklist: Tracklist,
    pub next: Option<NextProbe>,
    /// About how many more times the run will listen.
    pub remaining: u64,
    pub probes: Vec<Probe>,
    pub duration: Option<f64>,
}

/// The progress file's mtime (ns) and size, and the recording's length once known.
type SnapshotKey = (i128, u64, Option<u64>);

/// A run still identifying.
pub struct Live {
    pub id: u64,
    pub paths: SetPaths,
    pub audio: PathBuf,
    pub source_file: String,
    pub stop: Arc<StopSignal>,
    pub questions: Arc<Questions>,
    pub status: Arc<Mutex<LiveStatus>>,
    /// Stop rather than finish: leave without writing the tracklist (the progress stays).
    pub abort: Arc<AtomicBool>,
    pub thread: Option<JoinHandle<()>>,
    cache: Mutex<Option<(SnapshotKey, Snapshot)>>,
}

impl Live {
    fn status(&self) -> std::sync::MutexGuard<'_, LiveStatus> {
        self.status.lock().unwrap_or_else(|e| e.into_inner())
    }

    /// The recording's length, once the run has measured it.
    pub fn duration(&self) -> Option<f64> {
        self.status().duration
    }

    /// Why the run is paused (Shazam throttling), if it is.
    pub fn paused(&self) -> Option<String> {
        self.status().paused.clone()
    }

    /// The replay, cached on the progress file's mtime and size, so polling costs a `stat`
    /// until the run records another probe.
    pub fn snapshot(&self) -> Snapshot {
        let duration = self.duration();
        let key = std::fs::metadata(&self.paths.progress)
            .ok()
            .map(|m| {
                use std::os::unix::fs::MetadataExt;
                (
                    i128::from(m.mtime()) * 1_000_000_000 + i128::from(m.mtime_nsec()),
                    m.len(),
                )
            })
            .unwrap_or_default();
        // The length is part of the key: the replay before the recording is measured has none.
        let key = (key.0, key.1, duration.map(f64::to_bits));
        let mut cache = self.cache.lock().unwrap_or_else(|e| e.into_inner());
        if let Some((k, snap)) = cache.as_ref()
            && *k == key
        {
            return snap.clone();
        }
        let snap = replay(&self.paths.progress, &self.source_file, duration)
            .or_else(|| cache.as_ref().map(|(_, s)| s.clone()))
            .unwrap_or_else(|| Snapshot {
                tracklist: Tracklist {
                    source_file: self.source_file.clone(),
                    ..Tracklist::default()
                },
                next: None,
                remaining: 0,
                probes: Vec::new(),
                duration,
            });
        *cache = Some((key, snap.clone()));
        snap
    }
}

/// Python's `adaptive.live_snapshot`. `None` when the file won't read (the last good answer
/// is kept: the next probe rewrites it).
fn replay(progress: &Path, source_file: &str, duration_hint: Option<f64>) -> Option<Snapshot> {
    let saved = if progress.exists() {
        load_progress(progress).ok()?
    } else {
        Default::default()
    };
    let duration = saved.audio_duration.filter(|d| *d > 0.0).or(duration_hint);
    let empty = Tracklist {
        source_file: source_file.to_string(),
        ..Tracklist::default()
    };
    let Some(d) = duration.filter(|_| !saved.probes.is_empty()) else {
        return Some(Snapshot {
            tracklist: empty,
            next: None,
            remaining: 0,
            probes: saved.probes,
            duration,
        });
    };
    let mut engine = BoundaryEngine::new(d, EngineConfig::default());
    for probe in &saved.probes {
        engine.add_probe(probe.clone());
    }
    let (segments, _) = engine.segments();
    let tracklist = run::segments_to_tracklist(&segments, source_file, None, String::new());
    let next = engine.next_probe().map(|p| NextProbe {
        t: p.t,
        window: p.window,
        purpose: p.purpose.as_str().to_string(),
    });
    Some(Snapshot {
        tracklist: Tracklist {
            generated_on: None,
            ..tracklist
        },
        next,
        remaining: engine.estimated_probes_remaining(),
        probes: saved.probes,
        duration,
    })
}

pub enum Phase {
    Empty,
    Live(Box<Live>),
    Editing(Box<OpenSet>),
}

/// How a live run ends when something else needs the window.
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum EndRun {
    /// Write the tracklist from what was heard (Finish now).
    Finish,
    /// Leave without writing it; the progress file is kept, so opening the set again resumes.
    Stop,
}

impl EndRun {
    pub fn parse(v: Option<&Value>) -> Option<EndRun> {
        match v.and_then(Value::as_str) {
            Some("finish") => Some(EndRun::Finish),
            Some("stop") => Some(EndRun::Stop),
            _ => None,
        }
    }
}

/// What a path dropped on the window, or the Dock icon, would open.
#[derive(Debug, PartialEq)]
pub enum Opening {
    /// A tracklist (and the audio beside it, if any): the editor.
    Edit {
        tracklist: PathBuf,
        audio: Option<PathBuf>,
    },
    /// A recording with no finished tracklist: identify it, resuming any saved probes.
    Identify(PathBuf),
}

/// The inventory's "what a drop opens".
pub fn classify(path: &Path) -> Result<Opening, String> {
    let ext = path
        .extension()
        .map(|e| format!(".{}", e.to_string_lossy().to_lowercase()))
        .unwrap_or_default();
    if !path.is_file() {
        return Err(format!("{} isn't a file", path.display()));
    }
    if ext == ".md" {
        // A notes file isn't a set: what the tracklist reader finds no tracks in.
        if load_tracklist(path).map_or(true, |p| p.tracklist.tracks.is_empty()) {
            return Err(format!(
                "{} isn't a tracklist",
                path.file_name().unwrap_or_default().to_string_lossy()
            ));
        }
        return Ok(Opening::Edit {
            tracklist: path.to_path_buf(),
            audio: find_audio_file(path),
        });
    }
    if !AUDIO_EXTENSIONS.contains(&ext.as_str()) {
        return Err(format!(
            "Hindsight opens a set's recording or its _tracklist.md, not {}",
            path.file_name().unwrap_or_default().to_string_lossy()
        ));
    }
    let paths = SetPaths::new(path, None);
    Ok(match run::existing(&paths) {
        Existing::Nothing => Opening::Identify(path.to_path_buf()),
        Existing::Finished(_) | Existing::Unfinished { .. } => Opening::Edit {
            tracklist: paths.tracklist,
            audio: Some(path.to_path_buf()),
        },
    })
}

impl Editor {
    pub(crate) fn corrections(&self) -> CorrectionsDb {
        CorrectionsDb::open(self.config.config_dir.join("corrections.json"))
    }

    /// The editor on a set, with learned corrections applied as Python's `run_web_editor` did.
    pub(crate) fn open_set(
        &self,
        tracklist_path: &Path,
        audio: Option<PathBuf>,
    ) -> Result<OpenSet, String> {
        let parsed = load_tracklist(tracklist_path)
            .map_err(|e| format!("can't read {}: {e}", tracklist_path.display()))?;
        for warning in &parsed.warnings {
            log::warn!("{}: {warning}", tracklist_path.display());
        }
        let mut tracklist = parsed.tracklist;
        let corrections = self.corrections();
        corrections.apply_corrections(&mut tracklist);
        let audio = audio.filter(|a| a.exists());
        let progress = progress_path_for(tracklist_path, audio.as_deref());
        let unfinished = unfinished_run(audio.as_deref());
        let saved_at = std::fs::metadata(tracklist_path)
            .and_then(|m| m.modified())
            .map_or(0, millis);
        Ok(OpenSet {
            loaded: Loaded {
                tracklist: tracklist.clone(),
                corrections: corrections.clone(),
                cover: None,
                changed: false,
            },
            saved_at,
            kept_at: 0,
            tracklist_path: tracklist_path.to_path_buf(),
            audio,
            progress,
            tracklist,
            corrections,
            unfinished,
            duration: OnceLock::new(),
            sampler: Arc::new(OnceLock::new()),
        })
    }

    /// Opens `path` in this window, ending whatever was open first: a live run as `end` says
    /// (the page asked the user), a set being edited without saving (the page asked that too).
    pub fn open(self: &Arc<Self>, path: &Path, end: EndRun) -> Result<(), String> {
        let opening = classify(path)?;
        self.end_live(end);
        match opening {
            Opening::Edit { tracklist, audio } => {
                let set = self.open_set(&tracklist, audio)?;
                let mut state = self.state();
                state.phase = Phase::Editing(Box::new(set));
                state.revision += 1;
                state.notice = None;
            }
            Opening::Identify(audio) => self.start_live(&audio),
        }
        Ok(())
    }

    /// Back to the home screen.
    pub fn close_set(&self, end: EndRun) {
        self.end_live(end);
        let mut state = self.state();
        state.phase = Phase::Empty;
        state.revision += 1;
    }

    /// Starts identifying `audio` in the background, resuming its saved probes.
    pub(crate) fn start_live(self: &Arc<Self>, audio: &Path) {
        let paths = SetPaths::new(audio, None);
        let mut state = self.state();
        state.live_runs += 1;
        let live = Live {
            id: state.live_runs,
            paths: paths.clone(),
            audio: audio.to_path_buf(),
            source_file: audio
                .file_name()
                .unwrap_or_default()
                .to_string_lossy()
                .into_owned(),
            stop: StopSignal::new(),
            questions: Questions::new(),
            status: Arc::new(Mutex::new(LiveStatus::default())),
            abort: Arc::new(AtomicBool::new(false)),
            thread: None,
            cache: Mutex::new(None),
        };
        let job = Job {
            id: live.id,
            audio: live.audio.clone(),
            paths,
            source_file: live.source_file.clone(),
            stop: live.stop.clone(),
            questions: live.questions.clone(),
            status: live.status.clone(),
            abort: live.abort.clone(),
        };
        let editor = self.clone();
        let thread = std::thread::Builder::new()
            .name("hindsight-run".into())
            .spawn(move || editor.run_live(job))
            .expect("spawn the run thread");
        state.phase = Phase::Live(Box::new(Live {
            thread: Some(thread),
            ..live
        }));
        state.revision += 1;
        state.notice = None;
    }

    /// Ends a live run, if there is one, and waits for its thread: Finish writes the
    /// tracklist and leaves the set open for editing; Stop leaves it unwritten. Waiting can
    /// take as long as the Shazam call in flight.
    pub fn end_live(&self, end: EndRun) {
        let thread = {
            let mut state = self.state();
            let Phase::Live(live) = &mut state.phase else {
                return;
            };
            if end == EndRun::Stop {
                live.abort.store(true, Ordering::SeqCst);
            }
            live.stop.request();
            live.thread.take()
        };
        if let Some(thread) = thread {
            let _ = thread.join();
        }
    }

    fn run_live(self: Arc<Self>, job: Job) {
        let result = self.identify(&job);
        let mut state = self.state();
        // A run that was replaced (another open) leaves the window to whatever replaced it.
        if !matches!(&state.phase, Phase::Live(l) if l.id == job.id) {
            return;
        }
        state.revision += 1; // every index the page held named a live guess
        match result {
            Ok(Some(set)) => state.phase = Phase::Editing(Box::new(set)),
            Ok(None) => state.phase = Phase::Empty,
            Err(why) => {
                log::warn!("{}: {why}", job.audio.display());
                state.notice = Some(why);
                state.phase = Phase::Empty;
            }
        }
    }

    /// The run itself: `Ok(None)` when stopped without finishing.
    fn identify(&self, job: &Job) -> Result<Option<OpenSet>, String> {
        let name = job.audio.display();
        let (mut listener, duration) = (self.config.listener)(&job.audio, ListenFor::Run)?;
        job.status
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .duration = Some(duration);
        let resume = run::saved_probes(&job.paths, false)
            .map_err(|e| format!("can't read {}: {e}", job.paths.progress.display()))?;
        let options = Options {
            delay: self.config.delay,
            backoff: self.config.backoff.clone(),
            questions: Some(job.questions.clone()),
            pause_when_throttled: true,
            ..Options::default()
        };
        let status = job.status.clone();
        let outcome = run::identify(
            duration,
            resume,
            &mut listener,
            &mut Clock::new(job.stop.clone()),
            &options,
            &job.paths,
            &mut |note| {
                let mut s = status.lock().unwrap_or_else(|e| e.into_inner());
                match note {
                    Note::Paused(why) => s.paused = Some(why.to_string()),
                    Note::Unpaused => s.paused = None,
                    _ => {}
                }
            },
        )
        .map_err(|e| format!("identifying {name} failed: {e}"));
        // The run's last call, so the editor's first click waits its turn.
        *self.last_shazam() = Some(Instant::now());
        let outcome = outcome?;
        if job.abort.load(Ordering::SeqCst) {
            return Ok(None);
        }
        let corrections = self.corrections();
        let tracklist = run::segments_to_tracklist(
            &outcome.segments,
            &job.source_file,
            Some(&corrections),
            run::now_stamp(),
        );
        // A run carried on, or done again, writes over the edits made since.
        if let Ok(old) = load_tracklist(&job.paths.tracklist) {
            let at = std::fs::metadata(&job.paths.tracklist).and_then(|m| m.modified());
            self.keep_version(
                &old.tracklist,
                &job.paths.tracklist,
                at.map_or(0, millis),
                Kind::Replaced,
            );
        }
        run::finalize(&tracklist, &outcome, &job.paths)
            .map_err(|e| format!("can't save {}: {e}", job.paths.tracklist.display()))?;
        let set = self.open_set(&job.paths.tracklist, Some(job.audio.clone()))?;
        self.keep_version(
            &set.tracklist,
            &set.tracklist_path,
            set.saved_at,
            Kind::Identified,
        );
        Ok(Some(set))
    }
}

struct Job {
    id: u64,
    audio: PathBuf,
    paths: SetPaths,
    source_file: String,
    stop: Arc<StopSignal>,
    questions: Arc<Questions>,
    status: Arc<Mutex<LiveStatus>>,
    abort: Arc<AtomicBool>,
}

/// What a listener is opened for: a run measures the whole recording (and refuses one still
/// syncing); click-to-sample needs it at once.
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum ListenFor {
    Run,
    Sample,
}

/// Opens a listener on a recording: the listener and the recording's length in seconds.
pub type OpenListener =
    dyn Fn(&Path, ListenFor) -> Result<(Box<dyn Listener + Send>, f64), String> + Send + Sync;

/// Shazam, on the real recording.
pub fn shazam_listener(
    audio: &Path,
    why: ListenFor,
) -> Result<(Box<dyn Listener + Send>, f64), String> {
    use hindsight_core::audio::Recording;
    let recording = match why {
        ListenFor::Run => Recording::open(audio, false),
        ListenFor::Sample => Recording::open_undecoded(audio),
    }
    .map_err(|e| format!("{}: {e}", audio.display()))?;
    let duration = recording.duration();
    let listener = run::ShazamListener::new(recording).map_err(|e| e.to_string())?;
    Ok((Box::new(listener), duration))
}

/// The default spacing between Shazam calls, re-exported for configs.
pub const DELAY: Duration = run::DELAY;
