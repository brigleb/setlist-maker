//! Earlier versions of the open set. The page saves itself after every edit, so what a Save
//! button used to mark is marked here: a version is kept where a stretch of editing starts,
//! when an MP3 is made, and before and after a run writes the tracklist.

use std::path::Path;
use std::time::{Duration, SystemTime};

use serde_json::{Map, Value, json};

use hindsight_core::model::Tracklist;
use hindsight_core::model::episode::{episode_tags_in, save_episode_tags_in};
use hindsight_core::model::save_tracklist;
use hindsight_core::model::uploads::set_episode_cover;
use hindsight_core::model::versions::{self, Change, Contents, Kind, Version, millis};

use crate::session::{OpenSet, Phase};
use crate::{Editor, Reply, Request};

/// An edit after this long without one starts a new version.
pub const GAP: Duration = Duration::from_secs(5 * 60);
/// Editing that never pauses is still marked this often.
const LONGEST: Duration = Duration::from_secs(30 * 60);

fn kind_name(kind: Kind) -> Value {
    serde_json::to_value(kind).expect("a name")
}

fn change_name(change: Change) -> &'static str {
    match change {
        Change::Renamed => "renamed",
        Change::Moved => "moved",
        Change::Added => "added",
        Change::Artwork => "artwork",
    }
}

impl Editor {
    fn contents(&self, tracklist: &Tracklist, path: &Path) -> Contents {
        Contents::of(
            tracklist,
            &episode_tags_in(&self.config.config_dir, path),
            path,
        )
    }

    /// Keeps a version, or says why not: it's a safety net, and never fails what it's for.
    pub(crate) fn keep_version(&self, tracklist: &Tracklist, path: &Path, at: u64, kind: Kind) {
        if let Err(e) = versions::keep(path, at, kind, self.contents(tracklist, path)) {
            log::warn!("can't keep a version of {}: {e}", path.display());
        }
    }

    pub(crate) fn keep_exported(&self, tracklist: &Tracklist, path: &Path) {
        self.keep_version(tracklist, path, millis(SystemTime::now()), Kind::Exported);
    }

    /// Before a save: the set as it stands, if the save starts a new stretch of editing.
    pub(crate) fn version_due(&self, set: &OpenSet) -> Option<Contents> {
        let now = millis(SystemTime::now());
        let since = |at: u64| Duration::from_millis(now.saturating_sub(at));
        let due = set.kept_at == 0
            || since(set.saved_at) >= self.config.version_gap
            || since(set.kept_at) >= LONGEST;
        due.then(|| self.contents(&set.tracklist, &set.tracklist_path))
    }

    /// After that save: keeps what it replaced, unless nothing changed.
    pub(crate) fn keep_before(&self, set: &mut OpenSet, before: Contents) {
        if before == self.contents(&set.tracklist, &set.tracklist_path) {
            return;
        }
        match versions::keep(&set.tracklist_path, set.saved_at, Kind::Edited, before) {
            Ok(()) => set.kept_at = millis(SystemTime::now()),
            Err(e) => log::warn!(
                "can't keep a version of {}: {e}",
                set.tracklist_path.display()
            ),
        }
    }

    /// The versions, newest first, each with what it changed from the one before it; or, with
    /// `?at=`, one of them in full, marked with how it differs from the set now.
    pub(crate) fn versions(&self, req: &Request) -> Reply {
        let (now, saved_at, all) = {
            let state = self.state();
            let Phase::Editing(set) = &state.phase else {
                return Reply::error(409, "no set is open for editing");
            };
            let now = self.contents(&set.tracklist, &set.tracklist_path);
            match versions::load(&set.tracklist_path) {
                Ok(all) => (now, set.saved_at, all),
                Err(e) => return Reply::error(500, format!("can't read the versions: {e}")),
            }
        };
        if let Some(at) = req.param("at") {
            let Some(v) = all.iter().find(|v| v.at.to_string() == at) else {
                return Reply::error(404, "that version isn't there any more");
            };
            let (changes, gone) = versions::compare(&now, &v.contents);
            let tracks: Vec<Value> = v
                .contents
                .to_tracks()
                .iter()
                .zip(changes)
                .map(|(t, change)| {
                    json!({
                        "time": t.time_str(),
                        "artist": t.artist,
                        "title": t.title,
                        "change": change.map(change_name),
                    })
                })
                .collect();
            return Reply::ok(json!({
                "ok": true,
                "at": v.at,
                "kind": kind_name(v.kind),
                "tracks": tracks,
                "gone": gone,
                "summary": v.contents.summary,
                "same": v.contents == now,
            }));
        }
        let changed = |i: usize, c: &Contents| match i.checked_sub(1) {
            Some(before) => versions::describe(&all[before].contents, c),
            None => String::new(),
        };
        // A version that says what the set does now is the set now.
        let latest = all.last().is_some_and(|v| v.contents == now);
        let listed: Vec<Value> = all
            .iter()
            .enumerate()
            .rev()
            .skip(usize::from(latest))
            .map(|(i, v)| {
                json!({
                    "at": v.at,
                    "kind": kind_name(v.kind),
                    "tracks": v.contents.tracks.len(),
                    "changes": changed(i, &v.contents),
                })
            })
            .collect();
        let shown = all.len() - usize::from(latest);
        Reply::ok(json!({
            "ok": true,
            "now": {
                "at": saved_at,
                "kind": all.last().filter(|_| latest).map(|v| kind_name(v.kind)),
                "tracks": now.tracks.len(),
                "changes": changed(shown, &now),
            },
            "versions": listed,
        }))
    }

    /// Goes back to a version, keeping the set as it stands as one first.
    pub(crate) fn restore(&self, body: &Map<String, Value>) -> Result<Value, Reply> {
        let _writing = self.writing.lock().unwrap_or_else(|e| e.into_inner());
        let mut state = self.state();
        let Phase::Editing(set) = &mut state.phase else {
            return Err(Reply::error(409, "no set is open for editing"));
        };
        let path = set.tracklist_path.clone();
        let failed = |e: String| Reply::error(500, format!("can't go back: {e}"));
        let at = body.get("at").and_then(Value::as_u64);
        let found = versions::load(&path)
            .map_err(|e| failed(e.to_string()))?
            .into_iter()
            .find(|v| Some(v.at) == at);
        let Some(Version { contents, .. }) = found else {
            return Err(Reply::error(404, "that version isn't there any more"));
        };
        // Refused if it can't be kept: this is the one thing going back could lose.
        let now = self.contents(&set.tracklist, &path);
        versions::keep(&path, set.saved_at, Kind::Edited, now)
            .map_err(|e| failed(e.to_string()))?;

        let tracklist = Tracklist {
            tracks: contents.to_tracks(),
            summary: contents.summary.clone(),
            ..set.tracklist.clone()
        };
        let mut corrections = set.corrections.clone();
        for t in &tracklist.tracks {
            corrections.forget(&t.artist, &t.title);
        }
        // The cover first: an image that has gone missing stops this before anything changes.
        set_episode_cover(&path, contents.cover.as_deref()).map_err(|e| failed(e.to_string()))?;
        save_tracklist(&tracklist, &path, Some(&corrections)).map_err(|e| failed(e.to_string()))?;
        save_episode_tags_in(
            &self.config.config_dir,
            &path,
            &contents.title,
            &contents.artist,
            Some(&contents.date),
        )
        .map_err(|e| failed(e.to_string()))?;
        set.tracklist = tracklist;
        set.corrections = corrections;
        set.saved_at = millis(SystemTime::now());
        set.kept_at = 0; // the next edit starts a stretch of its own
        set.reload();
        state.revision += 1;
        Ok(json!({"ok": true}))
    }
}
