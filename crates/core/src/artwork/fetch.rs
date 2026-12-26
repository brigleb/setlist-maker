//! The one door artwork goes out through, so the sources can be tested against canned answers.

use std::sync::atomic::{AtomicBool, Ordering};
use std::time::Duration;

use super::is_fetchable_url;

/// `User-Agent` for every artwork request. MusicBrainz asks for a contact URL in it.
pub const USER_AGENT: &str = concat!(
    "hindsight/",
    env!("CARGO_PKG_VERSION"),
    " (https://github.com/brigleb/setlist-maker)"
);

/// How long one request may take, as Python's `urlopen(timeout=15)`.
pub const TIMEOUT: Duration = Duration::from_secs(15);

/// Why a request gave nothing. A source moves on either way, but only the first is an answer:
/// a track is remembered as artless when every source said so, not because the Wi-Fi was off.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Miss {
    /// The server said no (a 4xx), or the URL is one we refuse to ask for.
    Nothing,
    /// Nobody answered, or they asked us to come back: network, timeout, 5xx, 429.
    Unreachable,
}

/// A GET that either succeeds with a 2xx or is a [`Miss`].
pub trait Fetch: Send + Sync {
    /// The response body.
    fn get(&self, url: &str) -> Result<Vec<u8>, Miss>;
    /// Where the URL ends up after redirects, without reading the body. Cover Art Archive
    /// answers whether a release has a cover only by redirecting to it.
    fn final_url(&self, url: &str) -> Result<String, Miss>;
}

/// A boxed source, so the editor can hold the real web or a test's canned one.
impl<F: Fetch + ?Sized> Fetch for Box<F> {
    fn get(&self, url: &str) -> Result<Vec<u8>, Miss> {
        (**self).get(url)
    }

    fn final_url(&self, url: &str) -> Result<String, Miss> {
        (**self).final_url(url)
    }
}

/// A fetch that notes whether anything it asked for was unreachable, for one lookup.
pub struct Noting<'a> {
    inner: &'a dyn Fetch,
    unreachable: AtomicBool,
}

impl<'a> Noting<'a> {
    pub fn new(inner: &'a dyn Fetch) -> Self {
        Noting {
            inner,
            unreachable: AtomicBool::new(false),
        }
    }

    pub fn unreachable(&self) -> bool {
        self.unreachable.load(Ordering::Relaxed)
    }

    fn note<T>(&self, answer: Result<T, Miss>) -> Result<T, Miss> {
        if matches!(answer, Err(Miss::Unreachable)) {
            self.unreachable.store(true, Ordering::Relaxed);
        }
        answer
    }
}

impl Fetch for Noting<'_> {
    fn get(&self, url: &str) -> Result<Vec<u8>, Miss> {
        self.note(self.inner.get(url))
    }

    fn final_url(&self, url: &str) -> Result<String, Miss> {
        self.note(self.inner.final_url(url))
    }
}

/// The real web, through a blocking reqwest client.
pub struct Web {
    http: reqwest::blocking::Client,
}

impl Web {
    pub fn new() -> Option<Web> {
        let http = reqwest::blocking::Client::builder()
            .user_agent(USER_AGENT)
            .timeout(TIMEOUT)
            .build()
            .ok()?;
        Some(Web { http })
    }

    fn send(&self, url: &str) -> Result<reqwest::blocking::Response, Miss> {
        // Refused here rather than at the UI, so every caller is covered, including a URL that
        // reached the sidecar some other way.
        if !is_fetchable_url(url) {
            log::debug!("refusing to fetch non-HTTP artwork URL {url:?}");
            return Err(Miss::Nothing);
        }
        let response = self
            .http
            .get(url)
            .header(
                reqwest::header::ACCEPT,
                "application/json, image/*;q=0.9, */*;q=0.8",
            )
            .send()
            .and_then(|r| r.error_for_status());
        match response {
            Ok(r) => Ok(r),
            Err(e) => {
                log::debug!("artwork request failed for {url}: {e}");
                Err(match e.status() {
                    Some(s) if s.is_client_error() && s.as_u16() != 429 => Miss::Nothing,
                    _ => Miss::Unreachable,
                })
            }
        }
    }
}

impl Fetch for Web {
    fn get(&self, url: &str) -> Result<Vec<u8>, Miss> {
        let body = self.send(url)?.bytes().map_err(|_| Miss::Unreachable)?;
        Ok(body.to_vec())
    }

    fn final_url(&self, url: &str) -> Result<String, Miss> {
        self.send(url).map(|r| r.url().to_string())
    }
}

#[cfg(test)]
pub mod fake {
    //! Canned answers by URL, and a record of what was asked.

    use std::collections::HashMap;
    use std::sync::Mutex;

    use super::{Fetch, Miss};

    #[derive(Default)]
    pub struct Canned {
        pub bodies: HashMap<String, Vec<u8>>,
        pub redirects: HashMap<String, String>,
        pub asked: Mutex<Vec<String>>,
        /// Whatever isn't canned is unreachable, rather than not there.
        pub offline: bool,
    }

    impl Canned {
        pub fn body(mut self, url: &str, body: impl Into<Vec<u8>>) -> Self {
            self.bodies.insert(url.into(), body.into());
            self
        }

        pub fn redirect(mut self, url: &str, to: &str) -> Self {
            self.redirects.insert(url.into(), to.into());
            self
        }

        pub fn asked(&self) -> Vec<String> {
            self.asked.lock().unwrap().clone()
        }

        fn miss(&self) -> Miss {
            if self.offline {
                Miss::Unreachable
            } else {
                Miss::Nothing
            }
        }

        fn note(&self, url: &str) {
            self.asked.lock().unwrap().push(url.to_string());
        }
    }

    impl Fetch for Canned {
        fn get(&self, url: &str) -> Result<Vec<u8>, Miss> {
            self.note(url);
            self.bodies.get(url).cloned().ok_or(self.miss())
        }

        fn final_url(&self, url: &str) -> Result<String, Miss> {
            self.note(url);
            self.redirects.get(url).cloned().ok_or(self.miss())
        }
    }
}
