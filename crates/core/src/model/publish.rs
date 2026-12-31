//! Where finished sets are published, and what was: the destination is the user's (`publish` in
//! `config.json`, all but the secret key, which is in the Keychain), and what became of one set
//! is `<set>_published.json` beside its tracklist.

use std::io;
use std::path::{Path, PathBuf};
use std::sync::LazyLock;

use regex::Regex;
use serde::de::DeserializeOwned;
use serde::{Deserialize, Serialize};
use serde_json::Value;

use super::episode::{config_path_in, read_object, write_object};
use super::uploads::set_stem;
use crate::s3::{bucket_url, encode_key};

const DESTINATION: &str = "publish";
const UNFINISHED: &str = "unfinished_upload";

#[derive(Clone, Debug, Default, PartialEq, Serialize, Deserialize)]
#[serde(default)]
pub struct Destination {
    pub bucket: String,
    pub region: String,
    /// Inside the bucket, with no slash at either end. Nothing is written anywhere else.
    pub folder: String,
    /// The folder's public address, when that isn't the bucket's own.
    pub address: String,
    pub key_id: String,
}

fn matches(pattern: &'static LazyLock<Regex>, s: &str) -> bool {
    pattern.is_match(s)
}

static BUCKET: LazyLock<Regex> =
    LazyLock::new(|| Regex::new(r"^[a-z0-9][a-z0-9.-]{1,61}[a-z0-9]$").unwrap());
static REGION: LazyLock<Regex> = LazyLock::new(|| Regex::new(r"^[a-z0-9]+(-[a-z0-9]+)+$").unwrap());
static KEY_ID: LazyLock<Regex> = LazyLock::new(|| Regex::new(r"^[A-Z0-9]{16,128}$").unwrap());
/// `bucket.s3.region.amazonaws.com`, the older `s3-region`, and either with the bucket in the path.
static HOST: LazyLock<Regex> = LazyLock::new(|| {
    Regex::new(r"^(?:(.+)\.)?s3(?:[.-]([a-z0-9]+(?:-[a-z0-9]+)+))?\.amazonaws\.com$").unwrap()
});

impl Destination {
    /// The one saved, if there is one.
    pub fn load(config_dir: &Path) -> Option<Destination> {
        read(config_dir, DESTINATION)
    }

    pub fn save(&self, config_dir: &Path) -> io::Result<()> {
        write(config_dir, DESTINATION, Some(self))
    }

    /// Tidied, or what's wrong with it. The bucket and region become part of a host name, so
    /// they're held to what those can be.
    pub fn checked(&self) -> Result<Destination, String> {
        let d = Destination {
            bucket: self.bucket.trim().to_string(),
            region: self.region.trim().to_lowercase(),
            folder: self.folder.trim().trim_matches('/').to_string(),
            address: self.address.trim().trim_end_matches('/').to_string(),
            key_id: self.key_id.trim().to_string(),
        };
        if !matches(&BUCKET, &d.bucket) || d.bucket.contains("..") {
            return Err("a bucket's name is 3 to 63 lowercase letters, digits and hyphens".into());
        }
        if !matches(&REGION, &d.region) {
            return Err("the region is a code like us-west-2".into());
        }
        let odd = |s: &str| s.is_empty() || s == "." || s == ".." || s.contains(char::is_control);
        if !d.folder.is_empty() && d.folder.split('/').any(odd) {
            return Err("that folder can't be used".into());
        }
        let web = d.address.starts_with("https://") || d.address.starts_with("http://");
        if !d.address.is_empty() && (!web || d.address.contains([' ', '?', '#'])) {
            return Err("the web address starts with https://".into());
        }
        if !matches(&KEY_ID, &d.key_id) {
            return Err("an access key ID is about 20 capital letters and digits".into());
        }
        Ok(d)
    }

    /// Bucket, region and folder, from the address of something already in it.
    pub fn from_address(address: &str) -> Option<Destination> {
        let url = reqwest::Url::parse(address.trim()).ok()?;
        let host = HOST.captures(url.host_str()?)?;
        let mut path: Vec<String> = url.path_segments()?.map(decode).collect();
        path.pop(); // the file
        let bucket = match host.get(1) {
            Some(bucket) => bucket.as_str().to_string(),
            None if path.is_empty() => return None,
            None => path.remove(0),
        };
        Some(Destination {
            bucket,
            region: host.get(2).map_or("", |r| r.as_str()).to_string(),
            folder: path.join("/"),
            ..Destination::default()
        })
    }

    /// A file's key in the bucket.
    pub fn key(&self, name: &str) -> String {
        match self.folder.as_str() {
            "" => name.to_string(),
            folder => format!("{folder}/{name}"),
        }
    }

    /// Where anyone downloads it. `base` stands in for the bucket's own address.
    pub fn address_of(&self, name: &str, base: Option<&str>) -> String {
        if !self.address.is_empty() {
            return format!("{}/{}", self.address, encode_key(name));
        }
        let own = bucket_url(&self.bucket, &self.region);
        format!("{}/{}", base.unwrap_or(&own), encode_key(&self.key(name)))
    }
}

fn decode(s: &str) -> String {
    let (mut out, mut rest) = (Vec::new(), s.as_bytes());
    while let Some((&b, after)) = rest.split_first() {
        let hex = after.get(..2).and_then(|h| std::str::from_utf8(h).ok());
        match hex.and_then(|h| u8::from_str_radix(h, 16).ok()) {
            Some(byte) if b == b'%' => (out.push(byte), rest = &after[2..]),
            _ => (out.push(b), rest = after),
        };
    }
    String::from_utf8_lossy(&out).into_owned()
}

fn read<T: DeserializeOwned>(config_dir: &Path, key: &str) -> Option<T> {
    let found = read_object(&config_path_in(config_dir)).get(key)?.clone();
    serde_json::from_value(found).ok()
}

fn write<T: Serialize>(config_dir: &Path, key: &str, value: Option<&T>) -> io::Result<()> {
    let path = config_path_in(config_dir);
    let mut config = read_object(&path);
    match value {
        Some(v) => config.insert(key.into(), serde_json::to_value(v)?),
        None => config.shift_remove(key),
    };
    write_object(&path, &config)
}

/// An upload that's begun: should Hindsight quit in the middle, the next one clears it away.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct Unfinished {
    pub bucket: String,
    pub key: String,
    pub upload: String,
}

pub fn unfinished(config_dir: &Path) -> Option<Unfinished> {
    read(config_dir, UNFINISHED)
}

pub fn keep_unfinished(config_dir: &Path, upload: Option<&Unfinished>) {
    if let Err(e) = write(config_dir, UNFINISHED, upload) {
        log::warn!("can't note the upload that's running: {e}");
    }
}

/// What became of a set.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct Published {
    /// Milliseconds since 1970.
    pub at: u64,
    pub address: String,
    pub name: String,
    /// In bytes, as a podcast feed wants it.
    pub size: u64,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub seconds: Option<f64>,
}

pub fn published_path_for(tracklist_path: &Path) -> PathBuf {
    tracklist_path.with_file_name(format!("{}_published.json", set_stem(tracklist_path)))
}

pub fn published(tracklist_path: &Path) -> Option<Published> {
    serde_json::from_value(Value::Object(read_object(&published_path_for(
        tracklist_path,
    ))))
    .ok()
}

pub fn keep_published(tracklist_path: &Path, what: &Published) -> io::Result<()> {
    match serde_json::to_value(what)? {
        Value::Object(o) => write_object(&published_path_for(tracklist_path), &o),
        _ => unreachable!("a struct is an object"),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn sets() -> Destination {
        Destination {
            bucket: "my-media".into(),
            region: "us-west-2".into(),
            folder: "sets".into(),
            address: String::new(),
            key_id: "AKIAIOSFODNN7EXAMPLE".into(),
        }
    }

    #[test]
    fn an_address_says_where_it_is() {
        let from =
            |a| Destination::from_address(a).map(|d| [d.bucket, d.region, d.folder].join(" | "));
        let want = Some("my-media | us-west-2 | sets".to_string());
        for a in [
            "https://my-media.s3.us-west-2.amazonaws.com/sets/2026-09-28-Keys.mp3",
            " https://my-media.s3-us-west-2.amazonaws.com/sets/x.mp3 ",
            "https://s3.us-west-2.amazonaws.com/my-media/sets/x.mp3",
        ] {
            assert_eq!(from(a), want, "{a}");
        }
        let no_region = "https://my.media.s3.amazonaws.com/a%20b/c/x.mp3";
        assert_eq!(from(no_region).unwrap(), "my.media |  | a b/c");
        for not in [
            "my-media",
            "https://example.com/sets/x.mp3",
            "https://s3.amazonaws.com/",
        ] {
            assert_eq!(from(not), None, "{not}");
        }
    }

    #[test]
    fn a_destination_is_tidied_and_checked() {
        let typed = Destination {
            folder: "/sets/2026/".into(),
            region: " US-West-2".into(),
            address: "https://media.example.com/sets/".into(),
            ..sets()
        };
        let d = typed.checked().unwrap();
        assert_eq!(
            (d.region.as_str(), d.folder.as_str()),
            ("us-west-2", "sets/2026")
        );
        assert_eq!(d.key("a b.mp3"), "sets/2026/a b.mp3");
        assert_eq!(
            d.address_of("a b.mp3", None),
            "https://media.example.com/sets/a%20b.mp3"
        );
        assert_eq!(
            sets().address_of("a.mp3", None),
            "https://my-media.s3.us-west-2.amazonaws.com/sets/a.mp3"
        );
        let bad = [
            Destination {
                bucket: "evil.example/x".into(),
                ..sets()
            },
            Destination {
                bucket: "Mine".into(),
                ..sets()
            },
            Destination {
                region: "us-west-2.evil.example".into(),
                ..sets()
            },
            Destination {
                region: String::new(),
                ..sets()
            },
            Destination {
                folder: "sets/../other".into(),
                ..sets()
            },
            Destination {
                folder: "a//b".into(),
                ..sets()
            },
            Destination {
                address: "media.example.com".into(),
                ..sets()
            },
            Destination {
                key_id: "nope".into(),
                ..sets()
            },
        ];
        for d in bad {
            assert!(d.checked().is_err(), "{d:?}");
        }
    }

    #[test]
    fn it_shares_the_config_file() {
        let dir = tempfile::tempdir().unwrap();
        std::fs::write(
            dir.path().join("config.json"),
            r#"{"episode_artist": "Me"}"#,
        )
        .unwrap();
        assert_eq!(Destination::load(dir.path()), None);
        sets().save(dir.path()).unwrap();
        let begun = Unfinished {
            bucket: "my-media".into(),
            key: "sets/a.mp3".into(),
            upload: "id".into(),
        };
        keep_unfinished(dir.path(), Some(&begun));
        assert_eq!(unfinished(dir.path()), Some(begun));
        keep_unfinished(dir.path(), None);
        assert_eq!(unfinished(dir.path()), None);
        assert_eq!(Destination::load(dir.path()), Some(sets()));
        let text = std::fs::read_to_string(dir.path().join("config.json")).unwrap();
        assert!(text.contains(r#""episode_artist": "Me""#), "{text}");
    }
}
