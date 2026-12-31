//! The set as Markdown for the user's website: the description and the numbered tracks, on the
//! clipboard or in a file.

use std::io::{self, Write};
use std::process::{Command, Stdio};

use serde_json::{Map, Value, json};

use hindsight_core::model::fileio::atomic_write;

use crate::home::Choose;
use crate::{Editor, Reply};

/// Through `pbcopy`, which reads UTF-8 only when told to.
pub(crate) fn copy(text: &str) -> io::Result<()> {
    let mut pbcopy = Command::new("pbcopy")
        .env("LC_CTYPE", "UTF-8")
        .stdin(Stdio::piped())
        .spawn()?;
    // Dropped at the end of the statement, which ends what it reads.
    let sent = match pbcopy.stdin.take() {
        Some(mut to) => to.write_all(text.as_bytes()),
        None => Ok(()),
    };
    let ended = pbcopy.wait()?;
    sent?;
    match ended.success() {
        true => Ok(()),
        false => Err(io::Error::other("pbcopy failed")),
    }
}

impl Editor {
    /// The set as saved, for a page on the web.
    fn page_markdown(&self) -> Result<String, Reply> {
        let set = self.current();
        let set = set.ok_or_else(|| Reply::error(409, "no set is open"))?;
        Ok(set.tracklist.to_page_markdown())
    }

    /// Copies the text given, or the set's Markdown when there's none.
    pub(crate) fn copy_text(&self, body: &Map<String, Value>) -> Result<Value, Reply> {
        let text = match body.get("text").and_then(Value::as_str) {
            Some(text) => text.to_string(),
            None => self.page_markdown()?,
        };
        (self.config.copy)(&text).map_err(|e| Reply::error(500, format!("can't copy: {e}")))?;
        Ok(json!({"ok": true}))
    }

    /// Saves the set's Markdown where the user says.
    pub(crate) fn save_markdown(&self) -> Result<Value, Reply> {
        let text = self.page_markdown()?;
        let set = self.current();
        let path = set.map(|s| s.tracklist_path).unwrap_or_default();
        let name = path.file_name().unwrap_or_default().to_string_lossy();
        let name = name.strip_suffix("_tracklist.md").unwrap_or("Tracklist");
        let folder = path.parent().map(Into::into).unwrap_or_default();
        let Some(to) = (self.config.choose)(Choose::SaveMarkdown(folder, format!("{name}.md")))
        else {
            return Ok(json!({"ok": true, "saved": null}));
        };
        let saved = to.file_name().unwrap_or_default().to_string_lossy();
        // A set's own file holds more than this does, and is how it's opened again.
        if saved.ends_with("_tracklist.md") {
            let why = "that name is for Hindsight's own file. Choose another";
            return Ok(json!({"ok": false, "error": why}));
        }
        atomic_write(&to, text.as_bytes())
            .map_err(|e| Reply::error(500, format!("can't save it: {e}")))?;
        Ok(json!({"ok": true, "saved": saved}))
    }
}
