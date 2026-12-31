//! Covers of past shows from the user's own website: each show's date and picture, as its page
//! states them for search engines (schema.org's `startDate` and `image`), found through the
//! site's sitemap. The recordings of old shows are mostly in iCloud, and have no picture in them.
//!
//! What the pages said is kept in `shows.json`, so a page is only read again when the sitemap
//! says it changed, and each picture is kept small beside it.

use std::collections::BTreeMap;
use std::fs;
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{LazyLock, Mutex, MutexGuard};

use regex::Regex;
use reqwest::Url;
use serde::{Deserialize, Serialize};

use crate::artwork::{Fetch, Miss};
use crate::model::fileio::atomic_write;
use crate::model::uploads::normalize_image;

/// A site is looked over again after a day, or ten minutes when it couldn't be reached.
const EVERY: u64 = 24 * 60 * 60 * 1000;
const AGAIN: u64 = 10 * 60 * 1000;
/// The most pages read of one site.
const PAGES: usize = 500;

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
struct Show {
    /// `YYYY-MM-DD`
    date: String,
    image: String,
    /// Its name, place and addresses, as [`key`] leaves them, to tell two on one day apart.
    about: String,
}

#[derive(Clone, Debug, Default, Serialize, Deserialize)]
struct Page {
    changed: String,
    show: Option<Show>,
}

#[derive(Clone, Debug, Default, Serialize, Deserialize)]
struct Index {
    site: String,
    at: u64,
    pages: BTreeMap<String, Page>,
}

pub struct Site {
    dir: PathBuf,
    index: Mutex<Index>,
    /// The site last asked, when, and why nothing came of it.
    tried: Mutex<(String, u64, Option<String>)>,
    looking: AtomicBool,
}

fn lock<T>(m: &Mutex<T>) -> MutexGuard<'_, T> {
    m.lock().unwrap_or_else(|e| e.into_inner())
}

/// Letters and digits only, in lower case: "Keys Lounge" and `Keys-Lounge` are one place.
fn key(text: &str) -> String {
    let kept = text.chars().filter(|c| c.is_alphanumeric());
    kept.flat_map(char::to_lowercase).collect()
}

fn host(url: &Url) -> &str {
    let host = url.host_str().unwrap_or_default();
    host.strip_prefix("www.").unwrap_or(host)
}

/// A site's address as typed, down to its front: `example.com/shows` → `https://example.com/`.
pub fn tidy(address: &str) -> Result<String, String> {
    let address = address.trim();
    let full = match address.contains("://") {
        true => address.to_string(),
        false => format!("https://{address}"),
    };
    Url::parse(&full)
        .ok()
        .filter(|u| matches!(u.scheme(), "http" | "https") && host(u).contains('.'))
        .and_then(|u| u.join("/").ok())
        .map(|u| u.to_string())
        .ok_or_else(|| "that isn't a website's address".into())
}

fn unescape(text: &str) -> String {
    text.replace("&amp;", "&").replace("\\/", "/")
}

fn first(pattern: &Regex, text: &str) -> Option<String> {
    pattern.captures(text).map(|c| unescape(c[1].trim()))
}

/// A picture's file name, with `%40` and `@` the same.
fn file_name(url: &str) -> Vec<u8> {
    let name = url.split(['?', '#']).next().unwrap_or_default();
    let name = name.rsplit('/').next().unwrap_or_default().as_bytes();
    let (mut out, mut i) = (Vec::new(), 0);
    while i < name.len() {
        let hex = name.get(i + 1..i + 3).filter(|_| name[i] == b'%');
        let byte = hex
            .and_then(|h| std::str::from_utf8(h).ok())
            .and_then(|h| u8::from_str_radix(h, 16).ok());
        out.push(byte.unwrap_or(name[i]));
        i += if byte.is_some() { 3 } else { 1 };
    }
    out
}

/// The show a page is about. Read by pattern, since pages' JSON is often not quite JSON.
fn show_in(page: &Url, html: &str) -> Option<Show> {
    static DATA: LazyLock<Regex> = LazyLock::new(|| {
        Regex::new(r#"(?is)<script[^>]*application/ld\+json[^>]*>(.*?)</script>"#).unwrap()
    });
    static DATE: LazyLock<Regex> =
        LazyLock::new(|| Regex::new(r#""startDate"\s*:\s*"(\d{4}-\d{2}-\d{2})"#).unwrap());
    static IMAGE: LazyLock<Regex> =
        LazyLock::new(|| Regex::new(r#""image"\s*:\s*\[?\s*"([^"]+)""#).unwrap());
    static NAMES: LazyLock<Regex> =
        LazyLock::new(|| Regex::new(r#""name"\s*:\s*"([^"]*)""#).unwrap());
    static IMG: LazyLock<Regex> =
        LazyLock::new(|| Regex::new(r#"(?is)<img[^>]*?\ssrc="([^"]+)""#).unwrap());

    let data = DATA
        .captures_iter(html)
        .map(|c| c.get(1).map_or("", |m| m.as_str()))
        .find(|d| DATE.is_match(d) && IMAGE.is_match(d))?;
    let stated = page.join(&first(&IMAGE, data)?).ok()?;
    // The one stated is often cut wide, for sharing. The page's own of that name is whole.
    let whole = IMG
        .captures_iter(html)
        .map(|c| unescape(&c[1]))
        .find(|src| file_name(src) == file_name(stated.as_str()))
        .and_then(|src| page.join(&src).ok());
    let mut about = format!("{page} {stated}");
    for name in NAMES.captures_iter(data) {
        about.push_str(&name[1]);
    }
    Some(Show {
        date: first(&DATE, data)?,
        image: whole.unwrap_or(stated).to_string(),
        about: key(&about),
    })
}

/// The site's pages and when each last changed, from its sitemap.
fn pages(web: &dyn Fetch, site: &str) -> Result<Vec<(String, String)>, Miss> {
    static ENTRY: LazyLock<Regex> =
        LazyLock::new(|| Regex::new(r"(?s)<(?:url|sitemap)>(.*?)</(?:url|sitemap)>").unwrap());
    static LOC: LazyLock<Regex> =
        LazyLock::new(|| Regex::new(r"(?s)<loc>\s*(.*?)\s*</loc>").unwrap());
    static CHANGED: LazyLock<Regex> =
        LazyLock::new(|| Regex::new(r"(?s)<lastmod>\s*(.*?)\s*</lastmod>").unwrap());

    let front = Url::parse(site).map_err(|_| Miss::Nothing)?;
    let ours = |url: &str| Url::parse(url).is_ok_and(|u| host(&u) == host(&front));
    let read = |url: &str| -> Result<(bool, Vec<(String, String)>), Miss> {
        let xml = String::from_utf8_lossy(&web.get(url)?).into_owned();
        let all = ENTRY
            .captures_iter(&xml)
            .filter_map(|e| {
                let changed = first(&CHANGED, &e[1]).unwrap_or_default();
                Some((first(&LOC, &e[1])?, changed))
            })
            .filter(|(url, _)| ours(url));
        Ok((xml.contains("<sitemapindex"), all.collect()))
    };
    let (index, listed) = read(&format!("{site}sitemap.xml"))?;
    if !index {
        return Ok(listed);
    }
    // A sitemap of sitemaps.
    let mut all = Vec::new();
    for (url, _) in listed.iter().take(20) {
        all.extend(read(url)?.1);
    }
    Ok(all)
}

impl Site {
    pub fn new(dir: PathBuf) -> Site {
        let kept = fs::read(dir.join("shows.json")).ok();
        let index = kept.and_then(|b| serde_json::from_slice(&b).ok());
        Site {
            dir,
            index: Mutex::new(index.unwrap_or_default()),
            tried: Mutex::default(),
            looking: AtomicBool::new(false),
        }
    }

    pub fn looking(&self) -> bool {
        self.looking.load(Ordering::SeqCst)
    }

    /// Why the last look at a site found nothing.
    pub fn trouble(&self, site: &str) -> Option<String> {
        let tried = lock(&self.tried);
        tried.2.clone().filter(|_| tried.0 == site)
    }

    /// How many shows with a picture the site has.
    pub fn shows(&self, site: &str) -> usize {
        let index = lock(&self.index);
        let theirs = index.pages.values().filter(|p| p.show.is_some());
        if index.site == site {
            theirs.count()
        } else {
            0
        }
    }

    /// Claims the next look at a site, when one is due; the caller then calls [`Site::look`].
    pub fn due(&self, site: &str, now: u64) -> bool {
        let fresh = |was: &str, at: u64, long: u64| was == site && now.saturating_sub(at) < long;
        {
            let index = lock(&self.index);
            let tried = lock(&self.tried);
            if fresh(&index.site, index.at, EVERY) || fresh(&tried.0, tried.1, AGAIN) {
                return false;
            }
        }
        !self.looking.swap(true, Ordering::SeqCst)
    }

    /// Reads the pages that are new or changed since the last look.
    pub fn look(&self, web: &dyn Fetch, site: &str, now: u64) -> Result<(), String> {
        let found = self.read(web, site, now);
        *lock(&self.tried) = (site.into(), now, found.clone().err());
        self.looking.store(false, Ordering::SeqCst);
        found
    }

    fn read(&self, web: &dyn Fetch, site: &str, now: u64) -> Result<(), String> {
        let listed = pages(web, site).map_err(|miss| match miss {
            Miss::Nothing => "that site has no sitemap to find its shows in",
            Miss::Unreachable => "that site can't be reached",
        })?;
        let was = lock(&self.index).clone();
        let was = if was.site == site {
            was.pages
        } else {
            BTreeMap::new()
        };
        let (mut kept, mut whole) = (BTreeMap::new(), true);
        for (url, changed) in listed.into_iter().take(PAGES) {
            let old = was.get(&url);
            if let Some(page) = old.filter(|p| p.changed == changed) {
                kept.insert(url, page.clone());
                continue;
            }
            let Ok(at) = Url::parse(&url) else { continue };
            match web.get(&url) {
                Ok(html) => {
                    let show = show_in(&at, &String::from_utf8_lossy(&html));
                    kept.insert(url, Page { changed, show });
                }
                Err(Miss::Nothing) => {}
                Err(Miss::Unreachable) => {
                    whole = false;
                    if let Some(old) = old {
                        kept.insert(url, old.clone());
                    }
                }
            }
        }
        let index = Index {
            site: site.into(),
            // One with pages missing is finished at the next try.
            at: if whole { now } else { 0 },
            pages: kept,
        };
        if let Ok(json) = serde_json::to_vec(&index)
            && let Err(e) = atomic_write(&self.dir.join("shows.json"), &json)
        {
            log::warn!("can't keep what {site} says: {e}");
        }
        *lock(&self.index) = index;
        Ok(())
    }

    /// The address of the picture of the show on a date. Of two that day, the one at `venue`.
    pub fn cover(&self, site: &str, date: &str, venue: &str) -> Option<String> {
        let index = lock(&self.index);
        if index.site != site {
            return None;
        }
        let shows = index.pages.values().filter_map(|p| p.show.as_ref());
        let that_day: Vec<&Show> = shows.filter(|s| s.date == date).collect();
        let venue = key(venue);
        let there = that_day
            .iter()
            .find(|s| !venue.is_empty() && s.about.contains(&venue));
        there.or(that_day.first()).map(|s| s.image.clone())
    }

    /// A picture, square and at most `edge` wide.
    pub fn picture(&self, web: &dyn Fetch, url: &str, edge: u32) -> Option<Vec<u8>> {
        let name = crate::sha256_hex(format!("{url}\0{edge}").as_bytes());
        let path = self.dir.join(name + ".jpg");
        if let Ok(kept) = fs::read(&path) {
            return Some(kept);
        }
        let small = normalize_image(&web.get(url).ok()?, edge).ok()?;
        if let Err(e) = atomic_write(&path, &small) {
            log::debug!("can't keep a cover: {e}");
        }
        Some(small)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::artwork::fetch::fake::Canned;

    const SITE: &str = "https://dj.example/";

    fn sitemap(pages: &[(&str, &str)]) -> String {
        let one = |(page, on): &(&str, &str)| {
            format!("<url>\n<loc>https://www.dj.example/{page}</loc><lastmod>{on}</lastmod></url>")
        };
        let all: String = pages.iter().map(one).collect();
        format!("<urlset>{all}<url><loc>https://elsewhere.example/x</loc></url></urlset>")
    }

    /// As a real page has it: not quite JSON, and with the picture cut wide for sharing.
    fn page(date: &str, place: &str, image: &str) -> String {
        format!(
            r#"<img class="logo" src="/logo.png"><img alt="" src="/full/{image}%402x.jpg?a=1&amp;b=2">
            <script type="application/ld+json">{{"name": "The \Drizzle", "startDate": "{date}T00:00:00-08:00",
            "location": {{"name": "{place}"}}, "image": "https:\/\/www.dj.example/wide/{image}@2x.jpg"}}</script>"#
        )
    }

    #[test]
    fn a_shows_cover_is_found_by_its_date_and_place() {
        let dir = tempfile::tempdir().unwrap();
        let web = Canned::default()
            .body(
                "https://dj.example/sitemap.xml",
                sitemap(&[("a", "1"), ("b", "1"), ("about", "1"), ("gone", "1")]),
            )
            .body(
                "https://www.dj.example/a",
                page("2025-01-18", "Gigantic Brewery", "swap"),
            )
            .body(
                "https://www.dj.example/b",
                page("2025-01-18", "Radio Room", "soul"),
            )
            .body("https://www.dj.example/about", "<p>Hello</p>");
        let site = Site::new(dir.path().into());
        assert!(site.due(SITE, EVERY * 2));
        assert!(!site.due(SITE, EVERY * 2), "one look at a time");
        site.look(&web, SITE, EVERY * 2).unwrap();
        assert_eq!(site.shows(SITE), 2);
        let cover = |site: &Site, venue: &str| site.cover(SITE, "2025-01-18", venue);
        let soul = "https://www.dj.example/full/soul%402x.jpg?a=1&b=2";
        assert_eq!(cover(&site, "Radio-Room").as_deref(), Some(soul));
        assert!(cover(&site, "").unwrap().contains("/full/swap"));
        assert_eq!(site.cover(SITE, "2025-01-19", "Radio Room"), None);
        assert_eq!(site.cover("https://other.example/", "2025-01-18", ""), None);
        assert!(!web.asked().iter().any(|u| u.contains("elsewhere")));

        // The next look, from another launch, reads only what changed.
        let web = Canned::default().body(
            "https://dj.example/sitemap.xml",
            sitemap(&[("a", "1"), ("b", "2")]),
        );
        let site = Site::new(dir.path().into());
        assert!(!site.due(SITE, EVERY * 2 + 1));
        assert!(site.due(SITE, EVERY * 3));
        site.look(&web, SITE, EVERY * 3).unwrap();
        assert_eq!(web.asked().len(), 2, "{:?}", web.asked());
        assert!(cover(&site, "Radio Room").unwrap().contains("swap"));
    }

    #[test]
    fn a_site_that_cant_be_reached_keeps_what_it_said() {
        let dir = tempfile::tempdir().unwrap();
        let map = sitemap(&[("a", "1")]);
        let web = Canned::default()
            .body("https://dj.example/sitemap.xml", map)
            .body("https://www.dj.example/a", page("2025-01-18", "", "swap"));
        let site = Site::new(dir.path().into());
        site.look(&web, SITE, EVERY).unwrap();
        let offline = Canned {
            offline: true,
            ..Canned::default()
        };
        assert!(site.look(&offline, SITE, EVERY * 3).is_err());
        assert_eq!(site.shows(SITE), 1);
        assert!(site.trouble(SITE).unwrap().contains("reached"));
        assert!(!site.due(SITE, EVERY * 3 + 1), "not again at once");
        assert!(site.due(SITE, EVERY * 3 + AGAIN));
    }

    #[test]
    fn addresses_are_tidied() {
        for typed in ["dj.example", " https://dj.example/shows?x=1 "] {
            assert_eq!(tidy(typed).unwrap(), SITE);
        }
        for bad in ["", "nope", "file:///etc/hosts", "javascript:alert(1)"] {
            assert!(tidy(bad).is_err(), "{bad}");
        }
    }
}
