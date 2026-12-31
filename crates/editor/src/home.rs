//! The home screen: every set in the user's folders, and what's being identified now.

use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::time::SystemTime;

use serde_json::{Map, Value, json};

use hindsight_core::model::library::{self, SetEntry, THUMB_EDGE};
use hindsight_core::model::versions::millis;
use hindsight_core::site;

use crate::session::Phase;
use crate::{Editor, Reply, Request};

/// What the system's open panel is asked for.
#[derive(Clone, Debug, PartialEq)]
pub enum Choose {
    Folder,
    Recording,
    /// Where to save a Markdown file, starting from this folder and name.
    SaveMarkdown(PathBuf, String),
}

fn path_in(body: &Map<String, Value>) -> Result<PathBuf, Reply> {
    body.get("path")
        .and_then(Value::as_str)
        .map(PathBuf::from)
        .ok_or_else(|| Reply::error(400, "path must be a file's path"))
}

impl Editor {
    pub(crate) fn home(self: &Arc<Self>) -> Reply {
        let dir = &self.config.config_dir;
        let site = library::website(dir);
        if let Some(site) = &site {
            self.look_at_site(site);
        }
        let cover = |date: &str, venue: &str| self.site.cover(site.as_deref()?, date, venue);
        let sets: Vec<SetEntry> = self.library.scan(dir, millis(SystemTime::now()), &cover);
        let folders: Vec<Value> = library::folders(dir)
            .iter()
            .map(|f| {
                json!({
                    "path": f,
                    "name": f.file_name().unwrap_or(f.as_os_str()).to_string_lossy(),
                    "missing": !f.is_dir(),
                })
            })
            .collect();
        let live = match &self.state().phase {
            Phase::Live(live) => {
                let snap = live.snapshot();
                let (done, left) = (snap.probes.len() as f64, snap.remaining as f64);
                let known = !snap.probes.is_empty();
                Some(json!({
                    "tracklist": live.paths.tracklist,
                    "audio": live.audio,
                    "name": live.audio.file_stem().unwrap_or_default().to_string_lossy(),
                    "tracks": snap.tracklist.tracks.len(),
                    "done": known.then(|| done / (done + left).max(1.0)),
                    "seconds_left": known.then_some(left * self.config.delay.as_secs_f64()),
                    "paused": live.paused(),
                }))
            }
            _ => None,
        };
        let site = site.map(
            |s| json!({"address": s, "shows": self.site.shows(&s), "looking": self.site.looking(), "trouble": self.site.trouble(&s)}),
        );
        Reply::ok(json!({"ok": true, "folders": folders, "sets": sets, "live": live, "site": site}))
    }

    /// Looks for shows' covers on the user's website in the background, when it's time to.
    fn look_at_site(self: &Arc<Self>, site: &str) {
        let now = millis(SystemTime::now());
        if !self.site.due(site, now) {
            return;
        }
        let (editor, site) = (self.clone(), site.to_string());
        std::thread::spawn(move || {
            if let Err(why) = editor.site.look(editor.config.artwork.web(), &site, now) {
                log::warn!("no covers from {site}: {why}");
            }
        });
    }

    /// The user's website, or none.
    pub(crate) fn set_site(&self, body: &Map<String, Value>) -> Result<Value, Reply> {
        let typed = body.get("address").and_then(Value::as_str).unwrap_or("");
        let site = match typed.trim() {
            "" => String::new(),
            typed => match site::tidy(typed) {
                Ok(site) => site,
                Err(why) => return Ok(json!({"ok": false, "error": why})),
            },
        };
        library::set_website(&self.config.config_dir, &site)
            .map_err(|e| Reply::error(500, format!("can't remember that: {e}")))?;
        Ok(json!({"ok": true}))
    }

    pub(crate) fn home_art(&self, req: &Request) -> Reply {
        let thumb = req.param("path").and_then(|p| {
            let set = Path::new(&p);
            self.library.thumb(set).or_else(|| {
                let url = self.library.web_cover(set)?;
                self.site
                    .picture(self.config.artwork.web(), &url, THUMB_EDGE)
            })
        });
        match thumb {
            // The page's URL changes when the picture might have.
            Some(data) => Reply::bytes(200, "image/jpeg", data)
                .with("Cache-Control", "max-age=31536000, immutable".to_string()),
            None => Reply::status(404, "no picture"),
        }
    }

    /// Lists a folder: the one given (dropped on the window), else one the user picks.
    pub(crate) fn add_folder(&self, body: &Map<String, Value>) -> Result<Value, Reply> {
        let folder = match body.contains_key("path") {
            true => path_in(body)?,
            false => match (self.config.choose)(Choose::Folder) {
                Some(folder) => folder,
                None => return Ok(json!({"ok": true, "added": false})),
            },
        };
        if !folder.is_dir() {
            return Ok(json!({"ok": false, "error": "that isn't a folder"}));
        }
        library::set_folder(&self.config.config_dir, &folder, true)
            .map_err(|e| Reply::error(500, format!("can't remember that folder: {e}")))?;
        Ok(json!({"ok": true, "added": true}))
    }

    pub(crate) fn remove_folder(&self, body: &Map<String, Value>) -> Result<Value, Reply> {
        library::set_folder(&self.config.config_dir, &path_in(body)?, false)
            .map_err(|e| Reply::error(500, format!("can't forget that folder: {e}")))?;
        Ok(json!({"ok": true}))
    }

    pub(crate) fn hide_set(&self, body: &Map<String, Value>) -> Result<Value, Reply> {
        let hidden = body.get("hidden").and_then(Value::as_bool).unwrap_or(true);
        library::set_hidden(&self.config.config_dir, &path_in(body)?, hidden)
            .map_err(|e| Reply::error(500, format!("can't remember that: {e}")))?;
        Ok(json!({"ok": true}))
    }

    /// The recording or tracklist the user picks, for the page to open as it would a drop.
    pub(crate) fn choose_recording(&self) -> Value {
        json!({"ok": true, "path": (self.config.choose)(Choose::Recording)})
    }
}
