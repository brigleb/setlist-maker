//! Hindsight's core: everything with no UI.
//!
//! `model` is what a set is and how it is stored on disk (M1). `engine` folds a run's probes
//! into a tracklist and says where to probe next (M2). `audio` decodes windows of a recording,
//! `shazam` fingerprints them and asks Shazam, and `run` drives a whole identification (M3).
//! `export` makes that MP3 from an uncompressed recording.
//! `s3` uploads it.
//! `site` finds past shows' covers on the user's website.
//! `artwork` finds a track's cover and `chapters` embeds the tracklist in the MP3 (M4).

pub mod artwork;
pub mod audio;
pub mod chapters;
pub mod engine;
pub mod export;
pub mod model;
pub mod run;
pub mod s3;
pub mod shazam;
pub mod site;
pub mod summary;

/// Lowercase hex sha256, the form every cache key and hash on disk takes.
pub(crate) fn sha256_hex(bytes: &[u8]) -> String {
    use sha2::{Digest, Sha256};
    Sha256::digest(bytes)
        .iter()
        .map(|b| format!("{b:02x}"))
        .collect()
}
