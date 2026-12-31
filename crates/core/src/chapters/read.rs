//! What a finished MP3 says, read back from the file itself.

use std::path::Path;

use id3::{Tag, TagLike};

/// The details and chapters in an MP3.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct InFile {
    pub title: String,
    pub artist: String,
    pub dated: bool,
    pub described: bool,
    pub cover: bool,
    /// Where each chapter starts, in milliseconds, and its title, in the file's own order.
    pub chapters: Vec<(u32, String)>,
}

pub fn read_back(path: &Path) -> Result<InFile, id3::Error> {
    let tag = match Tag::read_from_path(path) {
        Ok(tag) => tag,
        Err(e) if matches!(e.kind, id3::ErrorKind::NoTag) => return Ok(InFile::default()),
        Err(e) => return Err(e),
    };
    Ok(InFile {
        title: tag.title().unwrap_or_default().to_string(),
        artist: tag.artist().unwrap_or_default().to_string(),
        dated: ["TYER", "TDRC"].iter().any(|id| tag.get(id).is_some()),
        described: tag
            .comments()
            .any(|c| c.description.is_empty() && !c.text.is_empty()),
        cover: tag.get("APIC").is_some(),
        chapters: tag
            .frames()
            .filter_map(|f| f.content().chapter())
            .map(|c| {
                let title = c.frames.iter().find(|f| f.id() == "TIT2");
                let title = title.and_then(|f| f.content().text()).unwrap_or_default();
                (c.start_time, title.to_string())
            })
            .collect(),
    })
}
