//! Earlier versions of a set, for going back to one: `<set>_versions.json` beside the
//! tracklist, so they travel with it. One file, rewritten whole, holding what the set said at
//! each point: its tracks, description, episode tags and which image was the cover.

use std::io;
use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

use serde::{Deserialize, Serialize};

use super::episode::EpisodeTags;
use super::fileio::atomic_write;
use super::track::{Track, Tracklist};
use super::uploads::{artwork_dir_for, cover_path_for, image_ref, keep_image, set_stem};

/// Past this many, the oldest goes; the ones a run wrote stay.
const KEEP: usize = 60;

/// Why a version was kept.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum Kind {
    /// What a run wrote, before any edits. Never dropped.
    Identified,
    /// Where a stretch of editing had got to.
    Edited,
    /// What an MP3 was made from.
    Exported,
    /// What another run was about to write over.
    Replaced,
}

/// What a set says, apart from the audio. Kept tracks only, as in the files themselves.
#[derive(Clone, Debug, Default, PartialEq, Serialize, Deserialize)]
pub struct Contents {
    pub tracks: Vec<Row>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub summary: Option<String>,
    #[serde(default)]
    pub title: String,
    #[serde(default)]
    pub artist: String,
    #[serde(default)]
    pub date: String,
    /// The uploaded episode cover, as an `upload:` reference.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub cover: Option<String>,
}

#[derive(Clone, Debug, Default, PartialEq, Serialize, Deserialize)]
#[serde(default)]
pub struct Row {
    pub timestamp: i64,
    pub artist: String,
    pub title: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub shazam_url: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub album: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub coverart_url: Option<String>,
    #[serde(skip_serializing_if = "std::ops::Not::not")]
    pub artwork_pinned: bool,
    #[serde(skip_serializing_if = "std::ops::Not::not")]
    pub episode_cover: bool,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub confidence: Option<f64>,
}

impl Contents {
    /// The set as its files stand. The cover's image is kept among the set's uploads (it's
    /// there already unless it was put beside the set by hand), or going back couldn't
    /// bring it back once another replaced it.
    pub fn of(tracklist: &Tracklist, tags: &EpisodeTags, tracklist_path: &Path) -> Contents {
        let cover = std::fs::read(cover_path_for(tracklist_path))
            .ok()
            .filter(|data| !data.is_empty())
            .and_then(|data| {
                keep_image(&artwork_dir_for(tracklist_path), &data)
                    .map_err(|e| log::warn!("can't keep the episode cover: {e}"))
                    .ok()
            });
        Contents::with_cover(tracklist, tags, cover)
    }

    /// The same, writing nothing: for only comparing.
    pub fn seen(tracklist: &Tracklist, tags: &EpisodeTags, tracklist_path: &Path) -> Contents {
        let cover = std::fs::read(cover_path_for(tracklist_path)).ok();
        let cover = cover.filter(|data| !data.is_empty());
        Contents::with_cover(tracklist, tags, cover.map(|data| image_ref(&data)))
    }

    fn with_cover(tracklist: &Tracklist, tags: &EpisodeTags, cover: Option<String>) -> Contents {
        Contents {
            tracks: tracklist
                .tracks
                .iter()
                .filter(|t| !t.rejected)
                .map(|t| Row {
                    timestamp: t.timestamp,
                    artist: t.artist.clone(),
                    title: t.title.clone(),
                    shazam_url: t.shazam_url.clone(),
                    album: t.album.clone(),
                    coverart_url: t.coverart_url.clone(),
                    artwork_pinned: t.artwork_pinned,
                    episode_cover: t.is_episode_cover,
                    confidence: t.confidence,
                })
                .collect(),
            summary: tracklist.summary.clone().filter(|s| !s.is_empty()),
            title: tags.title.clone(),
            artist: tags.artist.clone(),
            date: tags.date.clone(),
            cover,
        }
    }

    pub fn to_tracks(&self) -> Vec<Track> {
        self.tracks
            .iter()
            .map(|r| Track {
                shazam_url: r.shazam_url.clone(),
                album: r.album.clone(),
                coverart_url: r.coverart_url.clone(),
                artwork_pinned: r.artwork_pinned,
                is_episode_cover: r.episode_cover,
                confidence: r.confidence,
                ..Track::new(r.timestamp, r.artist.clone(), r.title.clone())
            })
            .collect()
    }
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct Version {
    /// Milliseconds since 1970: when the set last said this. Also its name, so unique.
    pub at: u64,
    pub kind: Kind,
    #[serde(flatten)]
    pub contents: Contents,
}

pub fn versions_path_for(tracklist_path: &Path) -> PathBuf {
    tracklist_path.with_file_name(format!("{}_versions.json", set_stem(tracklist_path)))
}

/// Milliseconds since 1970.
pub fn millis(t: SystemTime) -> u64 {
    t.duration_since(UNIX_EPOCH)
        .map_or(0, |d| d.as_millis() as u64)
}

/// A set's versions, oldest first. No file is no versions; one that won't read is an error,
/// so nothing writes over it.
pub fn load(tracklist_path: &Path) -> io::Result<Vec<Version>> {
    match std::fs::read(versions_path_for(tracklist_path)) {
        Ok(data) => serde_json::from_slice(&data).map_err(io::Error::other),
        Err(e) if e.kind() == io::ErrorKind::NotFound => Ok(Vec::new()),
        Err(e) => Err(e),
    }
}

/// Keeps a version. One that says what the newest already does isn't kept twice: an export
/// marks the newest as exported instead, unless it's what a run wrote.
pub fn keep(tracklist_path: &Path, at: u64, kind: Kind, contents: Contents) -> io::Result<()> {
    let mut all = load(tracklist_path)?;
    match all.last_mut().filter(|last| last.contents == contents) {
        Some(last) if kind == Kind::Exported && last.kind == Kind::Edited => {
            last.kind = kind;
            last.at = at.max(last.at);
        }
        Some(last) if kind != Kind::Exported || last.kind == Kind::Exported => return Ok(()),
        _ => {
            let at = all.last().map_or(at, |last| at.max(last.at + 1));
            all.push(Version { at, kind, contents });
        }
    }
    while all.len() > KEEP {
        match all.iter().position(|v| v.kind != Kind::Identified) {
            Some(oldest) => drop(all.remove(oldest)),
            None => break,
        }
    }
    let data = serde_json::to_vec(&all).expect("versions always serialize");
    atomic_write(&versions_path_for(tracklist_path), &data)
}

/// What became of one track between two versions.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Change {
    Renamed,
    Moved,
    Added,
    Artwork,
}

/// How each of `new`'s tracks differs from `old`, and how many of `old`'s are gone. A track is
/// the one with the same start, or failing that the same names.
pub fn compare(old: &Contents, new: &Contents) -> (Vec<Option<Change>>, usize) {
    let mut left: Vec<&Row> = old.tracks.iter().collect();
    let same_name = |a: &Row, b: &Row| a.artist == b.artist && a.title == b.title;
    let mut changes: Vec<Option<Option<Change>>> = new
        .tracks
        .iter()
        .map(|row| {
            let i = left.iter().position(|o| o.timestamp == row.timestamp)?;
            let was = left.remove(i);
            Some(if !same_name(was, row) {
                Some(Change::Renamed)
            } else if was.coverart_url != row.coverart_url {
                Some(Change::Artwork)
            } else {
                None
            })
        })
        .collect();
    for (row, change) in new.tracks.iter().zip(&mut changes) {
        if change.is_none() {
            let was = left.iter().position(|o| same_name(o, row));
            *change = Some(Some(match was {
                Some(i) => {
                    left.remove(i);
                    Change::Moved
                }
                None => Change::Added,
            }));
        }
    }
    (
        changes.into_iter().map(Option::flatten).collect(),
        left.len(),
    )
}

/// What changed from `old` to `new`, in words: "Renamed 3 tracks, moved 2 starts".
pub fn describe(old: &Contents, new: &Contents) -> String {
    let (changes, gone) = compare(old, new);
    let count = |c| changes.iter().filter(|x| **x == Some(c)).count();
    let mut said = Vec::new();
    let mut say = |n: usize, verb: &str, one: &str| {
        if n > 0 {
            said.push(format!("{verb} {n} {one}{}", if n == 1 { "" } else { "s" }));
        }
    };
    say(count(Change::Renamed), "renamed", "track");
    say(count(Change::Moved), "moved", "start");
    say(count(Change::Added), "added", "track");
    say(gone, "merged", "track");
    say(count(Change::Artwork), "changed artwork on", "track");
    let star = |c: &Contents| {
        let t = c.tracks.iter().find(|t| t.episode_cover);
        t.map(|t| (t.artist.clone(), t.title.clone()))
    };
    if old.cover != new.cover || star(old) != star(new) {
        said.push("changed the cover".into());
    }
    match (&old.summary, &new.summary) {
        (None, Some(_)) => said.push("added the description".into()),
        (Some(_), None) => said.push("removed the description".into()),
        (was, is) if was != is => said.push("changed the description".into()),
        _ => {}
    }
    if (&old.title, &old.artist, &old.date) != (&new.title, &new.artist, &new.date) {
        said.push("changed the title, artist or date".into());
    }
    let mut text = said.join(", ");
    if let Some(first) = text.get(..1).map(str::to_uppercase) {
        text.replace_range(..1, &first);
    }
    text
}

#[cfg(test)]
mod tests {
    use super::*;

    fn contents(rows: &[(i64, &str, &str)]) -> Contents {
        Contents {
            tracks: rows
                .iter()
                .map(|(t, a, b)| Row {
                    timestamp: *t,
                    artist: a.to_string(),
                    title: b.to_string(),
                    ..Row::default()
                })
                .collect(),
            ..Contents::default()
        }
    }

    #[test]
    fn changes_are_told_apart_and_said_in_words() {
        let old = contents(&[
            (0, "A", "a"),
            (60, "B", "b"),
            (120, "C", "c"),
            (180, "D", "d"),
        ]);
        let mut new = contents(&[
            (0, "A", "a!"),
            (70, "B", "b"),
            (120, "C", "c"),
            (300, "E", "e"),
        ]);
        new.summary = Some("A set.".into());
        let (changes, gone) = compare(&old, &new);
        assert_eq!(
            changes,
            [
                Some(Change::Renamed),
                Some(Change::Moved),
                None,
                Some(Change::Added)
            ]
        );
        assert_eq!(gone, 1);
        assert_eq!(
            describe(&old, &new),
            "Renamed 1 track, moved 1 start, added 1 track, merged 1 track, added the description"
        );
        assert_eq!(describe(&old, &old), "");
    }

    #[test]
    fn versions_are_kept_once_in_order_and_the_oldest_edit_goes_first() {
        let dir = tempfile::tempdir().unwrap();
        let md = dir.path().join("set_tracklist.md");
        assert!(load(&md).unwrap().is_empty());
        let first = contents(&[(0, "A", "a")]);
        keep(&md, 5, Kind::Identified, first.clone()).unwrap();
        keep(&md, 6, Kind::Edited, first.clone()).unwrap();
        assert_eq!(load(&md).unwrap().len(), 1, "it says the same");
        keep(&md, 7, Kind::Exported, first).unwrap();
        for i in 0..KEEP as i64 + 5 {
            // The clock can stand still or go back; the order and the names can't.
            keep(&md, 7, Kind::Edited, contents(&[(i, "B", "b")])).unwrap();
        }
        let all = load(&md).unwrap();
        assert_eq!(all.len(), KEEP);
        assert_eq!(all[0].kind, Kind::Identified);
        assert!(all.windows(2).all(|w| w[0].at < w[1].at));
        // An export of what was just kept marks it.
        let last = all.last().unwrap().contents.clone();
        keep(&md, 9, Kind::Exported, last).unwrap();
        let marked = load(&md).unwrap();
        assert_eq!(marked.len(), KEEP);
        assert_eq!(marked.last().unwrap().kind, Kind::Exported);
    }

    #[test]
    fn a_file_that_wont_read_is_left_alone() {
        let dir = tempfile::tempdir().unwrap();
        let md = dir.path().join("set_tracklist.md");
        std::fs::write(versions_path_for(&md), "half a fi").unwrap();
        assert!(keep(&md, 1, Kind::Edited, contents(&[(0, "A", "a")])).is_err());
        assert_eq!(std::fs::read(versions_path_for(&md)).unwrap(), b"half a fi");
    }
}
