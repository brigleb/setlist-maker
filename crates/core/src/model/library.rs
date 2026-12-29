//! The sets in the user's folders, for the home screen: what each is and what it still needs,
//! read from the files themselves, so there's no database to fall out of step with them.
//!
//! Folders of sets are often in iCloud, with most recordings not downloaded. Reading any byte
//! of one of those downloads all of it, so a file is only opened once its flags say it's here
//! ([`in_cloud`]); a name, a date and a size need no reading.

use std::collections::{HashMap, HashSet};
use std::fs::{self, Metadata};
use std::io;
use std::path::{Path, PathBuf};
use std::sync::{LazyLock, Mutex, MutexGuard};
use std::time::Duration;

use regex::Regex;
use serde::Serialize;
use serde_json::Value;

use super::episode::{
    config_path_in, default_date, default_title, episode_path_for, episode_tags_in, read_object,
    write_object,
};
use super::progress::{Ended, load_progress};
use super::store::{AUDIO_EXTENSIONS, load_tracklist};
use super::uploads::{cover_path_for, normalize_image};
use super::versions::{self, Kind, millis, versions_path_for};
use crate::audio::stated_seconds;
use crate::run::SetPaths;

/// How far below a folder sets are looked for.
const DEPTH: usize = 3;
/// A recording with no tracklist is listed from this size: about ten minutes at 128 kbps, which
/// leaves out samples and sound effects.
const SMALLEST: u64 = 10_000_000;
/// A recording this fresh (two weeks) with no tracklist is one waiting to be identified.
const FRESH: Duration = Duration::from_secs(14 * 24 * 60 * 60);
/// A tracklist saved this much after its MP3 was made has changed since.
const SLACK: u64 = 2_000;
const THUMB_EDGE: u32 = 360;

const FOLDERS: &str = "set_folders";
const HIDDEN: &str = "hidden_sets";

/// What a set needs next.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize)]
#[serde(rename_all = "lowercase")]
pub enum Stage {
    /// A recent recording, not identified.
    New,
    /// A run that stopped, with no tracklist written.
    Started,
    /// A tracklist from a run that stopped early.
    Partial,
    /// Identified, and no MP3 made from it.
    Review,
    /// Edited since its MP3 was made.
    Changed,
    /// Its MP3 has everything.
    Exported,
    /// An older recording with no tracklist.
    Recording,
}

#[derive(Clone, Debug, PartialEq, Serialize)]
pub struct SetEntry {
    /// What opens it: its tracklist, or its recording when it has none.
    pub path: PathBuf,
    /// Its recording, when that's a different file.
    pub audio: Option<PathBuf>,
    pub name: String,
    pub title: String,
    /// `YYYY-MM-DD`, from its details or name, else when the file was made.
    pub date: String,
    /// Whether that date is the set's own.
    pub dated: bool,
    pub venue: String,
    pub stage: Stage,
    /// "Artist Title" for each track, for searching.
    pub tracks: Vec<String>,
    pub seconds: Option<f64>,
    pub bytes: u64,
    /// The recording is in iCloud and not on this Mac.
    pub cloud: bool,
    /// Changes when its picture might have; `None` when it can't have one.
    pub art: Option<u64>,
    pub hidden: bool,
}

/// What reading a set's files says, kept until one of them changes.
#[derive(Clone, Default)]
struct Read {
    tracks: Vec<String>,
    seconds: Option<f64>,
    partial: bool,
    probed: bool,
    /// An MP3 with a picture in it: finished once, whatever became of its tracklist.
    finished: bool,
    exported_at: u64,
}

type Stamp = Vec<(u64, u64)>;
/// A small JPEG, or that there's no picture to make one from.
type Thumb = Option<Vec<u8>>;

#[derive(Default)]
pub struct Library {
    read: Mutex<HashMap<PathBuf, (Stamp, Read)>>,
    thumbs: Mutex<HashMap<PathBuf, (u64, Thumb)>>,
    /// Where the last scan found each set's picture might be.
    art: Mutex<HashMap<PathBuf, Vec<PathBuf>>>,
}

struct Found {
    path: PathBuf,
    stem: String,
    at: u64,
    bytes: u64,
    cloud: bool,
}

fn lock<T>(m: &Mutex<T>) -> MutexGuard<'_, T> {
    m.lock().unwrap_or_else(|e| e.into_inner())
}

/// Whether a file's contents are only in iCloud, so that reading it would download it.
#[cfg(target_os = "macos")]
fn in_cloud(meta: &Metadata) -> bool {
    use std::os::macos::fs::MetadataExt;
    const SF_DATALESS: u32 = 0x4000_0000;
    meta.st_flags() & SF_DATALESS != 0
}
#[cfg(not(target_os = "macos"))]
fn in_cloud(_: &Metadata) -> bool {
    false
}

fn modified(meta: &Metadata) -> u64 {
    meta.modified().map_or(0, millis)
}

/// A file that's here to be read.
fn local(path: &Path) -> Option<Metadata> {
    fs::metadata(path)
        .ok()
        .filter(|m| m.is_file() && !in_cloud(m))
}

fn is_mp3(path: &Path) -> bool {
    path.extension()
        .is_some_and(|e| e.eq_ignore_ascii_case("mp3"))
}

fn walk(dir: &Path, depth: usize, tracklists: &mut Vec<Found>, audio: &mut Vec<Found>) {
    let Ok(entries) = fs::read_dir(dir) else {
        return;
    };
    for entry in entries.flatten() {
        let name = entry.file_name().to_string_lossy().into_owned();
        let path = entry.path();
        if name.starts_with('.') {
            continue;
        }
        // Follows links, but not into folders: a linked folder could hold this one.
        let Ok(meta) = fs::metadata(&path) else {
            continue;
        };
        if meta.is_dir() {
            let linked = entry.file_type().is_ok_and(|t| t.is_symlink());
            if depth > 0 && !linked && !name.ends_with("_artwork") {
                walk(&path, depth - 1, tracklists, audio);
            }
            continue;
        }
        let found = |stem: &str| Found {
            path: path.clone(),
            stem: stem.to_string(),
            at: modified(&meta),
            bytes: meta.len(),
            cloud: in_cloud(&meta),
        };
        if let Some(stem) = name.strip_suffix("_tracklist.md") {
            tracklists.push(found(stem));
        } else if let Some((stem, ext)) = name.rsplit_once('.')
            && AUDIO_EXTENSIONS.contains(&format!(".{}", ext.to_lowercase()).as_str())
        {
            audio.push(found(stem));
        }
    }
}

/// The place a set's name says it was, after its date: `2026-12-23-Keys-Lounge` → "Keys Lounge".
/// Blank when what follows is a time, a number or a letter.
fn venue(name: &str) -> String {
    static AFTER: LazyLock<Regex> =
        LazyLock::new(|| Regex::new(r"^\d{4}-\d{2}-\d{2}(?:[a-z]\b)?[\s_\d-]*(.*)$").unwrap());
    static HUMP: LazyLock<Regex> = LazyLock::new(|| Regex::new(r"(\p{Ll})(\p{Lu})").unwrap());
    let Some(rest) = AFTER.captures(name) else {
        return String::new();
    };
    let spaced = HUMP.replace_all(&rest[1], "$1 $2").replace(['-', '_'], " ");
    let words = spaced.split_whitespace().collect::<Vec<_>>().join(" ");
    if words.chars().filter(|c| c.is_alphabetic()).count() < 4 {
        return String::new();
    }
    words
}

fn list(config_dir: &Path, key: &str) -> Vec<PathBuf> {
    match read_object(&config_path_in(config_dir)).get(key) {
        Some(Value::Array(all)) => all
            .iter()
            .filter_map(Value::as_str)
            .map(Into::into)
            .collect(),
        _ => Vec::new(),
    }
}

fn keep_list(config_dir: &Path, key: &str, all: &[PathBuf]) -> io::Result<()> {
    let path = config_path_in(config_dir);
    let mut config = read_object(&path);
    let all = all.iter().map(|p| p.to_string_lossy().into_owned().into());
    config.insert(key.into(), Value::Array(all.collect()));
    write_object(&path, &config)
}

fn change(config_dir: &Path, key: &str, path: &Path, member: bool) -> io::Result<()> {
    let mut all = list(config_dir, key);
    if all.iter().any(|p| p == path) == member {
        return Ok(());
    }
    if member {
        all.push(path.to_path_buf());
    } else {
        all.retain(|p| p != path);
    }
    keep_list(config_dir, key, &all)
}

/// The folders the user keeps sets in.
pub fn folders(config_dir: &Path) -> Vec<PathBuf> {
    list(config_dir, FOLDERS)
}

pub fn set_folder(config_dir: &Path, folder: &Path, listed: bool) -> io::Result<()> {
    change(config_dir, FOLDERS, folder, listed)
}

/// Leaves a set out of the home screen, or puts it back. Its files aren't touched.
pub fn set_hidden(config_dir: &Path, set: &Path, hidden: bool) -> io::Result<()> {
    change(config_dir, HIDDEN, set, hidden)
}

impl Library {
    /// Every set in the user's folders, newest first.
    pub fn scan(&self, config_dir: &Path, now: u64) -> Vec<SetEntry> {
        let hidden: HashSet<PathBuf> = list(config_dir, HIDDEN).into_iter().collect();
        let (mut entries, mut art) = (Vec::new(), HashMap::new());
        let mut seen = HashSet::new();
        for folder in folders(config_dir) {
            let (mut tracklists, mut audio) = (Vec::new(), Vec::new());
            walk(&folder, DEPTH, &mut tracklists, &mut audio);
            // One folder inside another lists its sets once.
            tracklists.retain(|f| seen.insert(f.path.clone()));
            audio.retain(|f| seen.insert(f.path.clone()));
            for (tracklist, files) in group(tracklists, audio) {
                let Some((entry, pictures)) = self.entry(config_dir, tracklist, files, now) else {
                    continue;
                };
                art.insert(entry.path.clone(), pictures);
                let hidden = hidden.contains(&entry.path);
                entries.push(SetEntry { hidden, ..entry });
            }
        }
        lock(&self.read).retain(|path, _| art.contains_key(path));
        lock(&self.thumbs).retain(|path, _| art.contains_key(path));
        *lock(&self.art) = art;
        entries.sort_by(|a, b| (&b.date, &b.name).cmp(&(&a.date, &a.name)));
        entries
    }

    fn entry(
        &self,
        config_dir: &Path,
        tracklist: Option<Found>,
        mut files: Vec<Found>,
        now: u64,
    ) -> Option<(SetEntry, Vec<PathBuf>)> {
        // The recording: beside the tracklist, and what a finished MP3 was made from first.
        let home = tracklist.as_ref().and_then(|t| t.path.parent());
        files.sort_by_key(|f| (home != f.path.parent(), is_mp3(&f.path), f.path.clone()));
        let source = files.first();
        let made = files.iter().skip(1).filter(|f| is_mp3(&f.path));
        let made_at = made.map(|f| f.at).max().unwrap_or(0);

        let (path, stem, at) = match (&tracklist, source) {
            (Some(t), _) => (t.path.clone(), t.stem.clone(), t.at),
            (None, Some(s)) => (s.path.clone(), s.stem.clone(), s.at),
            (None, None) => return None,
        };
        let paths = source.map(|s| SetPaths::new(&s.path, None));
        let read = self.read(&path, tracklist.is_some(), source, paths.as_ref());
        if tracklist.is_none() && !read.probed && source.is_none_or(|s| s.bytes < SMALLEST) {
            return None;
        }
        let exported_at = made_at.max(read.exported_at);
        let stage = match &tracklist {
            Some(_) if read.partial => Stage::Partial,
            Some(_) if exported_at == 0 => Stage::Review,
            Some(t) if t.at > exported_at + SLACK => Stage::Changed,
            Some(_) => Stage::Exported,
            None if read.probed => Stage::Started,
            None if !read.finished && now.saturating_sub(at) < FRESH.as_millis() as u64 => {
                Stage::New
            }
            None => Stage::Recording,
        };

        let (mut title, mut date) = (default_title(&path), default_date(&path));
        if tracklist.is_some() && local(&episode_path_for(&path)).is_some() {
            let tags = episode_tags_in(config_dir, &path);
            title = tags.title;
            date = tags.date;
        }
        let dated = !date.is_empty();
        if !dated {
            let made: chrono::DateTime<chrono::Local> =
                (std::time::UNIX_EPOCH + Duration::from_millis(at)).into();
            date = made.format("%Y-%m-%d").to_string();
        }
        let cover = cover_path_for(&path);
        let pictures: Vec<(PathBuf, u64)> = local(&cover)
            .map(|m| (cover, modified(&m)))
            .into_iter()
            .chain(
                files
                    .iter()
                    .filter(|f| is_mp3(&f.path) && !f.cloud)
                    .map(|f| (f.path.clone(), f.at)),
            )
            .collect();
        let entry = SetEntry {
            title: if title.is_empty() {
                stem.clone()
            } else {
                title
            },
            venue: venue(&stem),
            name: stem,
            date,
            dated,
            stage,
            tracks: read.tracks,
            seconds: read.seconds,
            bytes: source.map_or(0, |s| s.bytes),
            cloud: source.is_some_and(|s| s.cloud),
            art: pictures.iter().map(|(_, at)| *at).max(),
            audio: source.map(|s| s.path.clone()).filter(|a| *a != path),
            hidden: false,
            path,
        };
        Some((entry, pictures.into_iter().map(|(p, _)| p).collect()))
    }

    fn read(
        &self,
        path: &Path,
        has_tracklist: bool,
        source: Option<&Found>,
        paths: Option<&SetPaths>,
    ) -> Read {
        let progress = paths.map(|p| p.progress.clone());
        let versions = versions_path_for(path);
        let files = [Some(path), progress.as_deref(), Some(&versions)];
        let stamp: Stamp = files
            .into_iter()
            .flatten()
            .chain(source.map(|s| s.path.as_path()))
            // One still in iCloud is a different answer from the same one downloaded.
            .map(|p| local(p).map_or((0, 0), |m| (modified(&m), m.len())))
            .collect();
        if let Some((was, read)) = lock(&self.read).get(path)
            && *was == stamp
        {
            return read.clone();
        }
        let mut read = Read::default();
        if let Some(saved) = progress
            .filter(|p| local(p).is_some())
            .and_then(|p| load_progress(&p).ok())
        {
            read.seconds = saved.audio_duration;
            read.probed = !saved.probes.is_empty();
            read.partial = saved.ended.is_some_and(|e| e != Ended::Converged);
        }
        if has_tracklist && local(path).is_some() {
            if let Ok(parsed) = load_tracklist(path) {
                read.tracks = parsed
                    .tracklist
                    .tracks
                    .iter()
                    .map(|t| format!("{} {}", t.artist, t.title).trim().to_string())
                    .collect();
            }
            if local(&versions).is_some() {
                read.exported_at = versions::load(path)
                    .unwrap_or_default()
                    .iter()
                    .filter(|v| v.kind == Kind::Exported)
                    .map(|v| v.at)
                    .max()
                    .unwrap_or(0);
            }
        }
        if !has_tracklist && let Some(mp3) = source.filter(|s| is_mp3(&s.path) && !s.cloud) {
            read.finished = id3::Tag::read_from_path(&mp3.path)
                .is_ok_and(|t| id3::TagLike::get(&t, "APIC").is_some());
        }
        if read.seconds.is_none() {
            read.seconds = source
                .filter(|s| !s.cloud)
                .and_then(|s| stated_seconds(&s.path));
        }
        lock(&self.read).insert(path.to_path_buf(), (stamp, read.clone()));
        read
    }

    /// A set's picture, small: its cover, else the one in its MP3. Only for a set the last
    /// scan listed, so a request can't name any other file.
    pub fn thumb(&self, set: &Path) -> Option<Vec<u8>> {
        let pictures = lock(&self.art).get(set)?.clone();
        let stamp = pictures
            .iter()
            .filter_map(|p| local(p))
            .map(|m| modified(&m))
            .max()?;
        if let Some((was, thumb)) = lock(&self.thumbs).get(set)
            && *was == stamp
        {
            return thumb.clone();
        }
        let thumb = pictures
            .iter()
            .filter(|p| local(p).is_some())
            .find_map(|p| {
                let data = if is_mp3(p) {
                    let tag = id3::Tag::read_from_path(p).ok()?;
                    tag.pictures().next()?.data.clone()
                } else {
                    fs::read(p).ok()?
                };
                normalize_image(&data, THUMB_EDGE).ok()
            });
        lock(&self.thumbs).insert(set.to_path_buf(), (stamp, thumb.clone()));
        thumb
    }
}

/// Puts files with one name together: with the tracklist beside them, else with the only
/// tracklist of that name in the folder, so an MP3 in `Exports` goes with its set.
fn group(tracklists: Vec<Found>, audio: Vec<Found>) -> Vec<(Option<Found>, Vec<Found>)> {
    let mut by_name: HashMap<String, Vec<usize>> = HashMap::new();
    let mut sets: Vec<(Option<Found>, Vec<Found>)> = Vec::new();
    for t in tracklists {
        by_name.entry(t.stem.clone()).or_default().push(sets.len());
        sets.push((Some(t), Vec::new()));
    }
    for a in audio {
        let named = by_name.get(&a.stem).cloned().unwrap_or_default();
        let beside = named.iter().find(|i| {
            let t = sets[**i].0.as_ref();
            t.is_some_and(|t| t.path.parent() == a.path.parent())
        });
        match beside.or(if named.len() == 1 {
            named.first()
        } else {
            None
        }) {
            Some(i) => sets[*i].1.push(a),
            None => {
                by_name.entry(a.stem.clone()).or_default().push(sets.len());
                sets.push((None, vec![a]));
            }
        }
    }
    sets
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::model::{Track, Tracklist, save_tracklist};
    use std::time::{SystemTime, UNIX_EPOCH};

    const DAY: u64 = 24 * 60 * 60 * 1000;

    struct Folder {
        dir: tempfile::TempDir,
        now: u64,
        library: Library,
    }

    impl Folder {
        fn new() -> Folder {
            let f = Folder {
                dir: tempfile::tempdir().unwrap(),
                now: millis(SystemTime::now()),
                library: Library::default(),
            };
            fs::create_dir_all(f.sets().join("Exports")).unwrap();
            set_folder(&f.config(), &f.sets(), true).unwrap();
            f
        }
        fn config(&self) -> PathBuf {
            self.dir.path().join("config")
        }
        fn sets(&self) -> PathBuf {
            self.dir.path().join("sets")
        }
        /// An empty file that says it's big, changed `days` ago.
        fn audio(&self, name: &str, bytes: u64, days: u64) {
            let file = fs::File::create(self.sets().join(name)).unwrap();
            file.set_len(bytes).unwrap();
            self.age(name, days * DAY);
        }
        fn tracklist(&self, name: &str) {
            let set = Tracklist {
                tracks: vec![Track::new(0, "Moby", "Porcelain")],
                ..Tracklist::default()
            };
            save_tracklist(&set, &self.sets().join(name), None).unwrap();
        }
        fn age(&self, name: &str, ms: u64) {
            let file = fs::File::options()
                .write(true)
                .open(self.sets().join(name))
                .unwrap();
            file.set_modified(UNIX_EPOCH + Duration::from_millis(self.now - ms))
                .unwrap();
        }
        fn scan(&self) -> Vec<SetEntry> {
            self.library.scan(&self.config(), self.now)
        }
    }

    #[test]
    fn a_set_is_its_files_and_says_what_it_needs() {
        let f = Folder::new();
        f.audio("2026-12-23-Keys-Lounge.wav", 20_000_000, 6);
        f.audio("TASCAM_0170.wav", 20_000_000, 1);
        f.audio("gong.wav", 90_000, 1);
        f.audio("Exports/2020-07-28-Disarray.mp3", 20_000_000, 900);
        let found = |f: &Folder| -> Vec<(String, Stage)> {
            f.scan().into_iter().map(|s| (s.name, s.stage)).collect()
        };
        let all = found(&f);
        assert_eq!(all.len(), 3, "a sound effect isn't a set: {all:?}");
        assert!(all.contains(&("TASCAM_0170".into(), Stage::New)));
        assert!(all.contains(&("2026-12-23-Keys-Lounge".into(), Stage::New)));
        assert!(all.contains(&("2020-07-28-Disarray".into(), Stage::Recording)));

        f.tracklist("2026-12-23-Keys-Lounge_tracklist.md");
        let keys = |f: &Folder| {
            let all = f.scan();
            assert_eq!(all.len(), 3);
            all.into_iter().find(|s| s.venue == "Keys Lounge").unwrap()
        };
        let set = keys(&f);
        assert_eq!(set.stage, Stage::Review);
        assert_eq!(set.title, "December 23, 2026");
        assert_eq!(set.tracks, ["Moby Porcelain"]);
        assert!(set.audio.unwrap().ends_with("2026-12-23-Keys-Lounge.wav"));

        // Its MP3 can be in another of the folder's folders; it's still one set.
        f.audio("Exports/2026-12-23-Keys-Lounge.mp3", 9_000, 0);
        assert_eq!(keys(&f).stage, Stage::Exported);
        f.age("Exports/2026-12-23-Keys-Lounge.mp3", DAY);
        assert_eq!(keys(&f).stage, Stage::Changed);
    }

    #[test]
    fn folders_and_hidden_sets_are_remembered_beside_the_other_settings() {
        let f = Folder::new();
        super::super::episode::remember_artist_in(&f.config(), "DJ");
        f.audio("TASCAM_0170.wav", 20_000_000, 1);
        let set = f.scan().remove(0);
        set_hidden(&f.config(), &set.path, true).unwrap();
        assert!(f.scan()[0].hidden);
        set_hidden(&f.config(), &set.path, false).unwrap();
        assert!(!f.scan()[0].hidden);
        // The same sets through a folder inside another are listed once.
        set_folder(&f.config(), &f.sets().join("Exports"), true).unwrap();
        f.audio("Exports/old.mp3", 20_000_000, 90);
        assert_eq!(f.scan().len(), 2);
        set_folder(&f.config(), &f.sets(), false).unwrap();
        assert_eq!(f.scan().len(), 1);
        assert_eq!(
            super::super::episode::remembered_artist_in(&f.config()),
            "DJ"
        );
    }

    #[test]
    fn a_picture_is_only_given_for_a_listed_set() {
        let f = Folder::new();
        f.tracklist("a_tracklist.md");
        let img = image::RgbImage::from_pixel(900, 900, image::Rgb([200, 30, 30]));
        let cover = f.sets().join("a_cover.jpg");
        img.save(&cover).unwrap();
        let set = f.scan().remove(0);
        assert!(set.art.is_some());
        let thumb = f.library.thumb(&set.path).unwrap();
        assert_eq!(image::load_from_memory(&thumb).unwrap().width(), THUMB_EDGE);
        assert_eq!(f.library.thumb(&cover), None);

        // An MP3 with a cover in it was finished once, however new the file is.
        f.audio("b.mp3", 20_000_000, 1);
        let stage = |f: &Folder| f.scan().iter().find(|s| s.name == "b").unwrap().stage;
        assert_eq!(stage(&f), Stage::New);
        let mut tag = id3::Tag::new();
        id3::TagLike::add_frame(
            &mut tag,
            id3::frame::Picture {
                mime_type: "image/jpeg".into(),
                picture_type: id3::frame::PictureType::CoverFront,
                description: "Episode Cover".into(),
                data: fs::read(&cover).unwrap(),
            },
        );
        tag.write_to_path(f.sets().join("b.mp3"), id3::Version::Id3v23)
            .unwrap();
        assert_eq!(stage(&f), Stage::Recording);
    }

    #[test]
    fn venues_come_from_names() {
        for (name, is) in [
            ("2026-12-23-Keys-Lounge", "Keys Lounge"),
            ("2022-04-05-DoubleDragon", "Double Dragon"),
            ("2021-07-07 Double Dragon", "Double Dragon"),
            ("2023-08-01a-Practice", "Practice"),
            ("2023-08-17a", ""),
            ("2023-10-09-19-04", ""),
            ("2023-08-23-128bpm", ""),
            ("TASCAM_0170", ""),
        ] {
            assert_eq!(venue(name), is, "{name}");
        }
    }
}
