//! The routes against a set in a temp folder, with a fake Shazam and a fake web. Python's
//! test_web_editor, test_watch and test_uploads cases, plus the app's own routes.

use std::fs;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Condvar, Mutex, MutexGuard};
use std::time::{Duration, Instant};

use serde_json::{Value, json};

use hindsight_core::artwork::{ArtworkCache, Fetch, Miss};
use hindsight_core::model::progress::{Ended, Progress, load_progress, save_progress};
use hindsight_core::model::{Probe, Track, Tracklist, load_tracklist, save_tracklist};
use hindsight_core::run::Listener;
use hindsight_core::shazam::{Heard, NoAnswer};

use crate::{Config, Editor, ListenFor, Reply, Request};

const CLIP: &str = concat!(
    env!("CARGO_MANIFEST_DIR"),
    "/../core/src/audio/fixtures/stereo48_cbr.mp3"
);

/// What the fake Shazam hears: track A before 300s, B after. Each call waits for a permit, so
/// a test decides how far a run gets; `throttle` calls are answered 429 first.
#[derive(Default)]
struct Gate {
    permits: Mutex<usize>,
    open: Condvar,
    calls: Mutex<Vec<(f64, f64)>>,
    throttle: Mutex<usize>,
}

impl Gate {
    fn allow(&self, n: usize) {
        *self.permits.lock().unwrap() += n;
        self.open.notify_all();
    }
    fn calls(&self) -> Vec<(f64, f64)> {
        self.calls.lock().unwrap().clone()
    }
}

struct FakeShazam(Arc<Gate>);

impl Listener for FakeShazam {
    fn listen(&mut self, t: f64, window: f64) -> Result<Heard, NoAnswer> {
        let gate = &self.0;
        let mut permits = gate.permits.lock().unwrap();
        while *permits == 0 {
            permits = gate.open.wait(permits).unwrap();
        }
        *permits -= 1;
        drop(permits);
        gate.calls.lock().unwrap().push((t, window));
        {
            let mut throttle = gate.throttle.lock().unwrap();
            if *throttle > 0 {
                *throttle -= 1;
                return Err(NoAnswer::Throttled);
            }
        }
        let (artist, title) = if t + window / 2.0 < 300.0 {
            ("A", "Alpha")
        } else {
            ("B", "Beta")
        };
        Ok(Heard {
            result: Some(json!({"artist": artist, "title": title, "confidence": 0.9})),
            offsets: None,
        })
    }
}

/// The web: an image at img.example, nothing anywhere else; every URL asked is noted.
#[derive(Default)]
struct FakeWeb(Mutex<Vec<String>>);

fn png() -> Vec<u8> {
    let img = image::RgbImage::from_pixel(40, 30, image::Rgb([200, 30, 30]));
    let mut out = Vec::new();
    img.write_to(&mut std::io::Cursor::new(&mut out), image::ImageFormat::Png)
        .unwrap();
    out
}

struct WebHandle(Arc<FakeWeb>);

impl Fetch for WebHandle {
    fn get(&self, url: &str) -> Result<Vec<u8>, Miss> {
        self.0.0.lock().unwrap().push(url.to_string());
        if url.contains("term=Unplugged") {
            return Err(Miss::Unreachable);
        }
        if url.contains("term=Moby+Porcelain") {
            let body = r#"{"results": [{"artworkUrl100": "https://img.example/play.jpg"}]}"#;
            return Ok(body.into());
        }
        if url == "https://dj.example/sitemap.xml" {
            return Ok("<url><loc>https://dj.example/show</loc></url>".into());
        }
        if url == "https://dj.example/show" {
            let show = r#"<script type="application/ld+json">{"startDate": "2025-01-18",
                "image": "https://img.example/show.jpg"}</script>"#;
            return Ok(show.into());
        }
        if url.starts_with("https://img.example/") {
            return Ok(png());
        }
        Err(Miss::Nothing)
    }
    fn final_url(&self, url: &str) -> Result<String, Miss> {
        self.0.0.lock().unwrap().push(url.to_string());
        Err(Miss::Nothing)
    }
}

struct Fixture {
    dir: tempfile::TempDir,
    editor: Arc<Editor>,
    gate: Arc<Gate>,
    web: Arc<FakeWeb>,
    closed: Arc<Mutex<bool>>,
}

const DURATION: f64 = 600.0;

fn fixture() -> Fixture {
    fixture_with(None)
}

fn fixture_with(audio_cap: Option<u64>) -> Fixture {
    fixture_changed(audio_cap, |_| {})
}

fn fixture_changed(audio_cap: Option<u64>, change: impl FnOnce(&mut Config)) -> Fixture {
    let dir = tempfile::tempdir().unwrap();
    let gate = Arc::new(Gate::default());
    let web = Arc::new(FakeWeb::default());
    let closed = Arc::new(Mutex::new(false));
    let (g, c) = (gate.clone(), closed.clone());
    let mut config = Config {
        config_dir: dir.path().join("config"),
        artwork: ArtworkCache::new(
            dir.path().join("cache"),
            Box::new(WebHandle(web.clone())) as Box<dyn Fetch>,
        ),
        peaks_dir: dir.path().join("peaks"),
        listener: Box::new(move |_: &Path, _: ListenFor| {
            Ok((
                Box::new(FakeShazam(g.clone())) as Box<dyn Listener + Send>,
                DURATION,
            ))
        }),
        delay: Duration::ZERO,
        backoff: vec![Duration::ZERO],
        version_gap: Duration::ZERO,
        audio_cap,
        find_claude: Box::new(|| None),
        choose: Box::new(|_| None),
        copy: Box::new(|_| Ok(())),
        secrets: Box::new(crate::Remembered::default()),
        s3: None,
        s3_retry: Duration::from_millis(20),
        on_close: Box::new(move || *c.lock().unwrap() = true),
        reveal: Box::new(|_| {}),
    };
    change(&mut config);
    Fixture {
        editor: Editor::new(config),
        dir,
        gate,
        web,
        closed,
    }
}

impl Fixture {
    fn path(&self, name: &str) -> PathBuf {
        self.dir.path().join(name)
    }

    /// `set.mp3` (the fixture clip) and, unless `None`, its tracklist.
    fn set(&self, tracks: Option<Vec<Track>>) -> PathBuf {
        let audio = self.path("set.mp3");
        fs::copy(CLIP, &audio).unwrap();
        if let Some(tracks) = tracks {
            let tl = Tracklist {
                source_file: "set.mp3".into(),
                tracks,
                generated_on: Some("2026-11-05 10:00".into()),
                summary: None,
            };
            save_tracklist(&tl, &self.path("set_tracklist.md"), None).unwrap();
        }
        audio
    }

    fn sample_set(&self) -> PathBuf {
        let mut first = Track::new(0, "Daft Punk", "Around the World");
        first.coverart_url = Some("https://img.example/daft.jpg".into());
        self.set(Some(vec![
            first,
            Track::new(180, "The Chemical Brothers", "Block Rockin' Beats"),
            Track::new(360, "", ""),
            Track::new(540, "Fatboy Slim", "Praise You"),
        ]));
        self.path("set_tracklist.md")
    }

    fn get(&self, target: &str) -> Reply {
        self.editor.handle(&Request::get(target))
    }

    fn post(&self, target: &str, body: Value) -> Reply {
        self.editor
            .handle(&Request::post_json(target, body.to_string()))
    }

    fn open(&self, path: &Path) {
        let r = self.post("/api/open", json!({"path": path}));
        assert_eq!(r.status, 200);
        assert_eq!(r.body_json()["ok"], true, "{}", r.body_json());
    }

    fn tracklist(&self) -> Value {
        self.get("/api/tracklist").body_json()
    }

    /// Lets the run take one call at a time until `job` (a request blocked on the run) ends.
    fn pump<T>(&self, job: std::thread::JoinHandle<T>) -> T {
        while !job.is_finished() {
            self.gate.allow(1);
            std::thread::sleep(Duration::from_millis(5));
        }
        job.join().unwrap()
    }

    fn post_in_background(&self, target: &str, body: Value) -> std::thread::JoinHandle<Reply> {
        let editor = self.editor.clone();
        let req = Request::post_json(target, body.to_string());
        std::thread::spawn(move || editor.handle(&req))
    }

    fn wait_until(&self, what: &str, done: impl Fn(&Fixture) -> bool) {
        let started = Instant::now();
        while !done(self) {
            assert!(
                started.elapsed() < Duration::from_secs(10),
                "timed out waiting for {what}"
            );
            std::thread::sleep(Duration::from_millis(5));
        }
    }
}

#[test]
fn nothing_open_is_the_drop_screen() {
    let f = fixture();
    assert_eq!(f.tracklist(), json!({"open": false, "notice": null}));
    assert_eq!(f.get("/api/audio").status, 404);
    assert_eq!(f.post("/api/save", json!({})).status, 409);
    let page = f.get("/");
    assert_eq!(page.status, 200);
    assert!(
        String::from_utf8(page.body_bytes())
            .unwrap()
            .contains("<html")
    );
    assert_eq!(f.get("/timeline.js").status, 200);
    assert_eq!(f.get("/web/main.js").status, 200);
    assert_eq!(f.get("/web/../setlist_maker/web_editor.py").status, 404);
}

#[test]
fn a_dropped_tracklist_opens_its_set_for_editing() {
    let f = fixture();
    let md = f.sample_set();
    f.open(&md);
    let api = f.tracklist();
    assert_eq!(
        (api["open"].clone(), api["live"].clone()),
        (json!(true), json!(false))
    );
    assert_eq!(api["source_file"], "set.mp3");
    assert_eq!(api["tracks"].as_array().unwrap().len(), 4);
    assert_eq!(api["can_embed"], true);
    assert_eq!(api["run"], Value::Null);
    assert_eq!(api["cover"], Value::Null);
    assert!(api["revision"].is_u64());
    // The recording beside it is what plays.
    let audio = f.get("/api/audio");
    assert_eq!(audio.status, 200);
    assert_eq!(audio.body_bytes(), fs::read(CLIP).unwrap());
}

#[test]
fn what_a_drop_opens() {
    use crate::{Opening, classify};
    let f = fixture();
    let audio = f.set(None);
    assert_eq!(classify(&audio), Ok(Opening::Identify(audio.clone())));
    let md = f.sample_set();
    let edit = Opening::Edit {
        tracklist: md.clone(),
        audio: Some(audio.clone()),
    };
    assert_eq!(classify(&audio), Ok(edit));
    assert!(matches!(
        classify(&md),
        Ok(Opening::Edit { audio: Some(_), .. })
    ));
    fs::write(f.path("notes.txt"), "x").unwrap();
    fs::write(f.path("notes.md"), "# Things to buy\n\n- records\n").unwrap();
    assert!(
        classify(&f.path("notes.md"))
            .unwrap_err()
            .contains("isn't a tracklist")
    );
    assert!(
        classify(&f.path("notes.txt"))
            .unwrap_err()
            .contains("recording")
    );
    assert!(classify(&f.path("missing.mp3")).is_err());
    let r = f
        .post("/api/open", json!({"path": f.path("notes.txt")}))
        .body_json();
    assert_eq!(r["ok"], false);
}

#[test]
fn a_save_writes_the_files_and_learns_the_correction_and_a_reload_moves_the_revision() {
    let f = fixture();
    f.open(&f.sample_set());
    let revision = f.tracklist()["revision"].as_u64().unwrap();
    let r = f.post(
        "/api/save",
        json!({"revision": revision, "summary": "A set.", "tracks": [
            {"index": 0, "artist": "Daft Punk", "title": "Harder Better"},
            {"index": 1, "artist": "The Chemical Brothers", "title": "Block Rockin' Beats", "rejected": true},
        ], "episode": {"title": "Ep 1", "artist": "DJ X"}}),
    );
    assert_eq!(r.status, 200, "{}", r.body_json());
    assert_eq!(
        r.body_json(),
        json!({"ok": true, "rejected": 1, "edited": 1, "revision": revision, "run": null})
    );
    let saved = load_tracklist(&f.path("set_tracklist.md"))
        .unwrap()
        .tracklist;
    assert_eq!(saved.tracks[0].title, "Harder Better");
    assert_eq!(saved.summary.as_deref(), Some("A set."));
    assert_eq!(saved.tracks.len(), 3, "the rejected row isn't written");
    let corrections = fs::read_to_string(f.path("config/corrections.json")).unwrap();
    assert!(corrections.contains("Harder Better"));
    assert_eq!(
        f.tracklist()["episode"],
        json!({"title": "Ep 1", "artist": "DJ X", "date": ""})
    );

    // Loading the page again makes its indices mean the saved set, so older ones are refused.
    let now = f.tracklist()["revision"].as_u64().unwrap();
    assert!(now > revision);
    let stale = f.post("/api/save", json!({"revision": revision, "tracks": []}));
    assert_eq!(stale.status, 409);
    assert_eq!(f.tracklist()["revision"], now, "nothing saved since");
    // No revision (an older page) isn't checked.
    assert_eq!(f.post("/api/save", json!({"tracks": []})).status, 200);
}

#[test]
fn a_bad_save_is_a_400_and_changes_nothing() {
    let f = fixture();
    f.open(&f.sample_set());
    let before = fs::read(f.path("set_tracklist.md")).unwrap();
    for body in [
        json!([]),
        json!({"tracks": "x"}),
        json!({"tracks": [1]}),
        json!({"episode": "x"}),
        json!({"cover": "upload:0123456789abcdef01234567.jpg"}),
        json!({"cover": "https://x/a.jpg"}),
        json!({"tracks": [{"index": 0, "artist": "x", "title": "y", "coverart_url": "file:///etc/passwd"}]}),
    ] {
        let r = f.post("/api/save", body.clone());
        assert_eq!(r.status, 400, "{body}");
        assert_eq!(r.body_json()["ok"], false);
    }
    let not_json = f.editor.handle(&Request::post_json("/api/save", "{nope"));
    assert_eq!(not_json.status, 400);
    assert_eq!(fs::read(f.path("set_tracklist.md")).unwrap(), before);
    // Not JSON at all, as a cross-site form would send: refused before it's read.
    let form = Request::new("POST", "/api/save").header("content-type", "text/plain");
    assert_eq!(f.editor.handle(&form).status, 415);
}

#[test]
fn audio_ranges_and_the_apps_cap() {
    let f = fixture_with(Some(1000));
    f.open(&f.sample_set());
    let size = fs::metadata(CLIP).unwrap().len();
    let ranged = |h: &str| {
        f.editor
            .handle(&Request::get("/api/audio").header("range", h))
    };
    let r = ranged("bytes=0-1");
    assert_eq!(r.status, 206);
    assert_eq!(
        r.header("content-range"),
        Some(format!("bytes 0-1/{size}").as_str())
    );
    assert_eq!(r.body_bytes(), fs::read(CLIP).unwrap()[..2]);
    assert_eq!(r.header("content-type"), Some("audio/mpeg"));
    // Open-ended, or none at all: capped, and partial so the player asks for the rest.
    let r = ranged("bytes=100-");
    assert_eq!((r.status, r.header("content-length")), (206, Some("1000")));
    assert_eq!(
        r.header("content-range"),
        Some(format!("bytes 100-1099/{size}").as_str())
    );
    assert_eq!(f.get("/api/audio").status, 206);
    assert_eq!(ranged(&format!("bytes={size}-")).status, 416);
    // Uncapped (serve): the whole file, streamed.
    let g = fixture();
    g.open(&g.sample_set());
    let whole = g.get("/api/audio");
    assert_eq!(
        (whole.status, whole.header("content-length")),
        (200, Some(size.to_string().as_str()))
    );
}

#[test]
fn artwork_as_found_and_as_the_embed_writes_it() {
    let f = fixture();
    f.open(&f.sample_set());
    let source = f.get("/api/artwork/source?index=0");
    assert_eq!(source.status, 200);
    assert_eq!(source.header("content-type"), Some("image/png"));
    assert_eq!(source.header("cache-control"), Some("no-store"));
    assert_eq!(source.body_bytes(), png());
    // The artwork panel previews the plain cover the embed writes: square, 600px, JPEG.
    let plain = f.get("/api/artwork?index=0");
    assert_eq!(plain.header("content-type"), Some("image/jpeg"));
    let img = image::load_from_memory(&plain.body_bytes()).unwrap();
    assert_eq!((img.width(), img.height()), (600, 600));
    for bad in ["", "x", "2", "99", "-1"] {
        assert_eq!(
            f.get(&format!("/api/artwork?index={bad}")).status,
            404,
            "{bad}"
        );
        assert_eq!(
            f.get(&format!("/api/artwork/source?index={bad}")).status,
            404,
            "{bad}"
        );
    }
    // No art anywhere: a 404, which the page draws as its gradient.
    assert_eq!(f.get("/api/artwork/source?index=1").status, 404);
    assert_eq!(f.get("/api/artwork?index=1").status, 404);
}

#[test]
fn a_live_page_gets_the_art_of_the_start_it_asked_about() {
    // A live page is a list read behind the run: a newly found track shifts the ones after
    // it, so the page's index 1 may be the server's index 0. `at` says which it means.
    let f = fixture();
    f.open(&f.sample_set());
    let art = |q: &str| f.get(&format!("/api/artwork/source?{q}")).status;
    assert_eq!(art("index=0&at=0&k=x"), 200);
    assert_eq!(
        art("index=1&at=0&k=x"),
        200,
        "the start wins over the index"
    );
    assert_eq!(art("index=0&at=180"), 404, "Chemical Brothers has no art");
    assert_eq!(art("index=0&at=999"), 404, "no track starts there now");
    assert_eq!(art("index=3&at=360"), 404, "an unidentified track has none");
    assert_eq!(f.get("/api/artwork?index=1&at=0").status, 200);
    // A bad `at` is ignored, as before the page sent one.
    assert_eq!(art("index=0&at=soon"), 200);
}

#[test]
fn the_pickers_options_lead_with_the_cover_in_use_and_search_the_names_the_page_sends() {
    let f = fixture();
    f.open(&f.sample_set());
    let options =
        |q: &str| f.get(&format!("/api/artwork/options?{q}")).body_json()["candidates"].clone();
    let daft = json!([{"source": "In use", "url": "https://img.example/daft.jpg", "label": "", "current": true}]);
    assert_eq!(options("index=0"), daft);
    f.web.0.lock().unwrap().clear();
    // Renamed: the old name's cover is no longer in use, as after a save (#30).
    assert_eq!(options("index=0&artist=Justice&title=Genesis"), json!([]));
    let asked = f.web.0.lock().unwrap().join(" ");
    assert!(asked.contains("Justice"), "{asked}");
    assert!(!asked.contains("Daft"), "searched the saved name: {asked}");
    // The user's own search replaces the names in the query, not what's in use.
    f.web.0.lock().unwrap().clear();
    options("index=2&artist=X&title=Y&q=Moby+Porcelain");
    assert!(f.web.0.lock().unwrap()[0].contains("term=Moby+Porcelain"));
}

#[test]
fn art_follows_the_names_on_the_page_before_a_save() {
    let f = fixture();
    f.open(&f.sample_set());
    let status = |q: &str| f.get(&format!("/api/artwork/source?{q}")).status;
    // Track 2 is unidentified on disk; a row just added has no index at all.
    assert_eq!(status("index=2"), 404);
    assert_eq!(status("index=2&artist=Moby&title=Porcelain"), 200);
    assert_eq!(status("artist=Moby&title=Porcelain"), 200);
    assert_eq!(status("artist=+&title="), 404);
    // A renamed track loses the cover of the name it had, and has it back when put back.
    assert_eq!(status("index=0&artist=Justice&title=Genesis"), 404);
    assert_eq!(status("index=0"), 200);
    assert_eq!(status("index=0&auto=1"), 404, "automatic ignores the URL");
    // Nobody answering isn't "no artwork", and isn't remembered as it.
    assert_eq!(status("artist=Unplugged&title=T"), 503);
    assert_eq!(status("artist=Unplugged&title=T"), 503);
    let r = f
        .get("/api/artwork/options?artist=Unplugged&title=T")
        .body_json();
    assert!(r["error"].is_string());
}

#[test]
fn retry_asks_again_about_a_track_with_no_art() {
    let f = fixture();
    f.open(&f.sample_set());
    let asked = |q: &str| {
        f.web.0.lock().unwrap().clear();
        assert_eq!(f.get(&format!("/api/artwork/source?{q}")).status, 404);
        f.web.0.lock().unwrap().len()
    };
    assert!(asked("artist=No&title=One") > 0);
    assert_eq!(asked("artist=No&title=One"), 0);
    assert!(asked("artist=No&title=One&retry=1") > 0);
}

#[test]
fn a_row_added_and_given_a_cover_in_one_save_keeps_both() {
    let f = fixture();
    f.open(&f.sample_set());
    let r = f.post("/api/save", json!({"tracks": [
        {"index": 0, "artist": "Daft Punk", "title": "Around the World", "episode_cover": false},
        {"artist": "Moby", "title": "Porcelain", "timestamp": 90,
         "coverart_url": "https://img.example/mine.jpg", "episode_cover": true},
    ]}));
    assert_eq!(r.status, 200);
    let tracks = f.tracklist()["tracks"].clone();
    let row = tracks
        .as_array()
        .unwrap()
        .iter()
        .find(|t| t["title"] == "Porcelain")
        .unwrap();
    assert_eq!(row["coverart_url"], "https://img.example/mine.jpg");
    assert_eq!(row["episode_cover"], true);
}

#[test]
fn uploads_are_images_only_and_come_back_by_reference() {
    let f = fixture();
    f.open(&f.sample_set());
    let up = |kind: &str, body: Vec<u8>| {
        let mut req = Request::new("POST", "/api/upload").header("content-type", kind);
        req.body = body;
        f.editor.handle(&req)
    };
    assert_eq!(up("multipart/form-data", png()).status, 415);
    assert_eq!(up("text/plain", png()).status, 415);
    assert_eq!(up("image/png", Vec::new()).status, 400);
    assert_eq!(up("image/png", b"not an image".to_vec()).status, 400);
    let big = Request::new("POST", "/api/upload")
        .header("content-type", "image/png")
        .header("content-length", "99999999999");
    assert_eq!(f.editor.handle(&big).status, 413);
    let r = up("image/png", png()).body_json();
    let reference = r["ref"].as_str().unwrap().to_string();
    let served = f.get(&format!("/api/upload/{}", &reference["upload:".len()..]));
    assert_eq!(served.status, 200);
    assert_eq!(
        served.header("cache-control"),
        Some("max-age=31536000, immutable")
    );
    assert_eq!(f.get("/api/upload/../../set.mp3").status, 404);
    // A drop on the window hands the page a path, which it uploads by name.
    fs::write(f.path("cover.png"), png()).unwrap();
    let by_path = f
        .post("/api/upload/path", json!({"path": f.path("cover.png")}))
        .body_json();
    assert_eq!(by_path["ref"], reference.as_str());
    // ...and saving it as the episode cover writes <set>_cover.jpg.
    let r = f.post("/api/save", json!({"cover": reference}));
    assert_eq!(r.status, 200, "{}", r.body_json());
    assert!(f.path("set_cover.jpg").exists());
    assert!(f.tracklist()["cover"].is_u64());
    assert_eq!(f.get("/api/cover").status, 200);
}

fn probe(t: f64, title: &str) -> Probe {
    Probe {
        t,
        window: 30.0,
        purpose: "coverage".into(),
        result: Some(json!({"artist": "X", "title": title, "confidence": 0.9})),
        offsets: None,
    }
}

#[test]
fn the_editor_draws_the_saved_probes_and_samples_into_the_progress_file() {
    let f = fixture();
    let md = f.sample_set();
    let progress = Progress {
        audio_duration: Some(DURATION),
        probes: vec![probe(450.0, "a"), probe(100.0, "b")],
        ..Progress::default()
    };
    save_progress(&f.path("set_progress.json"), &progress).unwrap();
    f.open(&md);
    let p = f.get("/api/probes").body_json();
    assert_eq!(
        (p["live"].clone(), p["can_sample"].clone()),
        (json!(false), json!(true))
    );
    let ts: Vec<f64> = p["probes"]
        .as_array()
        .unwrap()
        .iter()
        .map(|x| x["t"].as_f64().unwrap())
        .collect();
    assert_eq!(ts, [450.0, 100.0]);

    f.gate.allow(1);
    // Centred on the click, but never before the start (the clip is 12s long).
    let r = f.post("/api/sample", json!({"t": 8.0}));
    assert_eq!(r.status, 200, "{}", r.body_json());
    assert_eq!(r.body_json()["probe"]["t"], 0.0);
    assert_eq!(f.gate.calls(), [(0.0, 30.0)]);
    let saved = load_progress(&f.path("set_progress.json")).unwrap();
    assert_eq!(saved.probes.len(), 3);
    assert_eq!(saved.probes[2].purpose, "manual");
    for bad in [json!({"t": -1}), json!({"t": "x"}), json!({})] {
        assert_eq!(f.post("/api/sample", bad).status, 400);
    }
    // Past the end of the recording: nothing to hear.
    assert_eq!(f.post("/api/sample", json!({"t": 13.0})).status, 400);
}

#[test]
fn a_recording_with_nothing_beside_it_is_identified_live_then_edited() {
    let f = fixture();
    let audio = f.set(None);
    f.open(&audio);
    let api = f.tracklist();
    assert_eq!(
        (api["open"].clone(), api["live"].clone()),
        (json!(true), json!(true))
    );
    // Read-only while live: the run writes the tracklist when it finishes.
    assert_eq!(f.post("/api/save", json!({})).status, 409);
    assert_eq!(f.post("/api/chapters", json!({})).status, 409);

    f.gate.allow(3);
    f.wait_until("three probes", |f| {
        f.get("/api/probes").body_json()["probes"]
            .as_array()
            .unwrap()
            .len()
            == 3
    });
    let p = f.get("/api/probes").body_json();
    assert_eq!(
        (p["live"].clone(), p["can_sample"].clone()),
        (json!(true), json!(true))
    );
    assert!(p["next"]["t"].is_f64());
    assert_eq!(p["duration"], DURATION);

    // A click is answered by the run, ahead of its own next probe.
    // (The run may take it at once or after the probe it's on; the answer is the same.)
    let asker = f.post_in_background("/api/sample", json!({"t": 450}));
    let answer = f.pump(asker).body_json();
    assert_eq!(answer["probe"]["t"], 435.0);
    assert_eq!(answer["probe"]["purpose"], "manual");

    // Let it converge: the same window becomes the editor, on the tracklist the run wrote.
    f.gate.allow(10_000);
    f.wait_until("the editor", |f| f.tracklist()["live"] == false);
    let api = f.tracklist();
    let titles: Vec<&str> = api["tracks"]
        .as_array()
        .unwrap()
        .iter()
        .map(|t| t["title"].as_str().unwrap())
        .collect();
    assert_eq!(titles, ["Alpha", "Beta"]);
    assert_eq!(
        load_progress(&f.path("set_progress.json")).unwrap().ended,
        Some(Ended::Converged)
    );
    assert!(f.path("set_tracklist.md").exists());
    assert_eq!(
        f.post("/api/save", json!({"revision": api["revision"]}))
            .status,
        200
    );
}

#[test]
fn finish_now_writes_what_was_heard_and_stop_leaves_only_the_progress() {
    let f = fixture();
    let audio = f.set(None);
    f.open(&audio);
    f.gate.allow(2);
    f.wait_until("two probes", |f| f.gate.calls().len() == 2);
    // Stop: back to the home screen, the tracklist unwritten, the probes kept.
    assert_eq!(f.post("/api/stop", json!({})).status, 200);
    f.gate.allow(1); // the call in flight
    f.wait_until("the home screen", |f| f.tracklist()["open"] == false);
    assert!(!f.path("set_tracklist.md").exists());
    let kept = load_progress(&f.path("set_progress.json"))
        .unwrap()
        .probes
        .len();
    assert!(kept >= 2);

    // Dropping it again resumes; Finish now writes the tracklist and opens the editor.
    f.open(&audio);
    assert_eq!(f.tracklist()["live"], true);
    f.gate.allow(1);
    assert_eq!(f.post("/api/finish", json!({})).status, 200);
    f.gate.allow(1);
    f.wait_until("the editor", |f| f.tracklist()["live"] == false);
    let api = f.tracklist();
    assert_eq!(api["run"]["ended"], "finished_early");
    assert_eq!(api["run"]["edited"], false);
    let title = json!([{"index": 0, "artist": "Me", "title": "Mine"}]);
    let r = f.post("/api/save", json!({"tracks": title}));
    assert_eq!(r.body_json()["run"]["edited"], true);
    // Continue identifying carries on from there.
    assert_eq!(f.post("/api/continue", json!({})).status, 200);
    assert_eq!(f.tracklist()["live"], true);
    f.gate.allow(10_000);
    f.wait_until("the editor again", |f| f.tracklist()["live"] == false);
    assert_eq!(f.tracklist()["run"], Value::Null);
    // It wrote over that edit, which is kept, between what the two runs wrote.
    let v = f.get("/api/versions").body_json();
    assert_eq!(v["now"]["kind"], "identified");
    let kinds: Vec<&Value> = v["versions"]
        .as_array()
        .unwrap()
        .iter()
        .map(|v| &v["kind"])
        .collect();
    assert_eq!(kinds, ["replaced", "identified"]);
    let at = &v["versions"][0]["at"];
    let edited = f.get(&format!("/api/versions?at={at}")).body_json();
    assert_eq!(edited["tracks"][0]["title"], "Mine");
    assert!(
        load_progress(&f.path("set_progress.json"))
            .unwrap()
            .probes
            .len()
            > kept
    );
}

#[test]
fn a_run_shazam_keeps_throttling_pauses_until_resumed() {
    let f = fixture();
    let audio = f.set(None);
    *f.gate.throttle.lock().unwrap() = 2; // the call and its one retry
    f.open(&audio);
    // Not paused yet: a stray Resume is refused, so it can't cut the coming pause short.
    assert_eq!(f.post("/api/resume", json!({})).status, 409);
    f.gate.allow(2);
    f.wait_until("the pause", |f| {
        !f.get("/api/probes").body_json()["paused"].is_null()
    });
    let p = f.get("/api/probes").body_json();
    assert!(p["paused"].as_str().unwrap().contains("throttling"));
    assert_eq!(p["live"], true);
    assert_eq!(p["live"], true);
    assert_eq!(f.post("/api/resume", json!({})).status, 200);
    f.gate.allow(10_000);
    f.wait_until("the editor", |f| f.tracklist()["live"] == false);
    assert_eq!(
        load_progress(&f.path("set_progress.json")).unwrap().ended,
        Some(Ended::Converged)
    );
}

#[test]
fn a_second_drop_while_live_must_say_how_the_run_ends() {
    let f = fixture();
    let audio = f.set(None);
    f.open(&audio);
    let md = f.path("other_tracklist.md");
    save_tracklist(
        &Tracklist {
            source_file: "other.mp3".into(),
            tracks: vec![Track::new(0, "Z", "Zed")],
            ..Tracklist::default()
        },
        &md,
        None,
    )
    .unwrap();
    assert_eq!(f.post("/api/open", json!({"path": md})).status, 409);
    let r = f.pump(f.post_in_background("/api/open", json!({"path": md, "run": "stop"})));
    assert_eq!(r.body_json()["ok"], true);
    assert_eq!(f.tracklist()["source_file"], "other.mp3");
    assert!(!f.path("set_tracklist.md").exists());
}

#[test]
fn closing_the_window_mid_run_says_how_the_run_ends_too() {
    let f = fixture();
    f.open(&f.set(None));
    assert_eq!(f.post("/api/close", json!({})).status, 409);
    assert!(!*f.closed.lock().unwrap());
    f.gate.allow(1);
    f.wait_until("a probe", |f| f.gate.calls().len() == 1);
    let r = f.pump(f.post_in_background("/api/close", json!({"run": "finish"})));
    assert_eq!(r.status, 200);
    assert!(*f.closed.lock().unwrap());
    assert!(
        f.path("set_tracklist.md").exists(),
        "Finish wrote the tracklist before closing"
    );
}

#[test]
fn done_goes_back_to_the_drop_screen() {
    let f = fixture();
    f.open(&f.sample_set());
    // JSON only: a cross-site form can't post to `serve`'s port and close the set.
    assert_eq!(
        f.editor.handle(&Request::new("POST", "/api/done")).status,
        415
    );
    assert_eq!(f.post("/api/done", json!({})).status, 200);
    assert_eq!(f.tracklist()["open"], false);
}

#[test]
fn done_mid_run_can_finish_it_first() {
    let f = fixture();
    f.open(&f.set(None));
    f.gate.allow(1);
    f.wait_until("a probe", |f| f.gate.calls().len() == 1);
    let r = f.pump(f.post_in_background("/api/done", json!({"run": "finish"})));
    assert_eq!(r.status, 200);
    assert_eq!(f.tracklist()["open"], false, "back to the home screen");
    assert!(
        f.path("set_tracklist.md").exists(),
        "Finish wrote the tracklist first"
    );
}

#[test]
fn a_path_from_the_dock_waits_for_the_page() {
    let f = fixture();
    f.editor.offer(PathBuf::from("/x/set.mp3"));
    assert_eq!(
        f.get("/api/pending").body_json(),
        json!({"path": "/x/set.mp3"})
    );
    assert_eq!(f.get("/api/pending").body_json(), json!({"path": null}));
}

#[test]
fn a_summary_needs_claude() {
    let f = fixture();
    assert_eq!(
        f.get("/api/summary").body_json(),
        json!({"available": false})
    );
    f.open(&f.sample_set());
    assert_eq!(f.post("/api/summary", json!({})).status, 409);
}

#[test]
fn the_peaks_are_the_recordings() {
    let f = fixture();
    f.open(&f.sample_set());
    let r = f.get("/api/peaks");
    assert_eq!(r.status, 200);
    assert_eq!(&r.body_bytes()[..4], b"SMPK");
}

// ---- export ----

trait Json {
    fn json(self) -> Value;
}

impl Json for Reply {
    fn json(self) -> Value {
        serde_json::from_slice(&self.body_bytes()).unwrap()
    }
}

/// A few seconds of 16-bit stereo tone.
fn wav(path: &Path, seconds: u32) {
    let mut data: Vec<u8> = Vec::new();
    for i in 0..48_000 * seconds {
        let s = ((f64::from(i) * 0.05).sin() * 12_000.0) as i16;
        data.extend(s.to_le_bytes());
        data.extend(s.to_le_bytes());
    }
    let size = data.len() as u32;
    let mut b: Vec<u8> = b"RIFF".to_vec();
    b.extend((36 + size).to_le_bytes());
    b.extend(b"WAVEfmt \x10\0\0\0\x01\0\x02\0");
    b.extend(48_000u32.to_le_bytes());
    b.extend(192_000u32.to_le_bytes());
    b.extend(b"\x04\0\x10\0data");
    b.extend(size.to_le_bytes());
    b.extend(data);
    fs::write(path, b).unwrap();
}

impl Fixture {
    /// `sample_set`, whose recording is a WAV.
    fn wav_set(&self, seconds: u32) -> PathBuf {
        let tracklist = self.sample_set();
        fs::remove_file(self.path("set.mp3")).unwrap();
        wav(&self.path("set.wav"), seconds);
        self.open(&tracklist);
        self.path("set.mp3")
    }

    /// Waits for the export to end.
    fn exported(&self) -> Value {
        let since = Instant::now();
        loop {
            let job = self.get("/api/export/job").json();
            if job["state"] != "running" {
                return job;
            }
            assert!(since.elapsed() < Duration::from_secs(60), "{job}");
            std::thread::sleep(Duration::from_millis(10));
        }
    }

    fn leftovers(&self) -> Vec<String> {
        fs::read_dir(self.dir.path())
            .unwrap()
            .map(|e| e.unwrap().file_name().to_string_lossy().into_owned())
            .filter(|n| n.ends_with(".tmp"))
            .collect()
    }
}

#[test]
fn a_wav_exports_as_a_new_mp3_with_its_chapters_and_tags() {
    let f = fixture();
    let mp3 = f.wav_set(4);
    let before = fs::read(f.path("set.wav")).unwrap();
    let info = f.get("/api/export").json();
    assert_eq!(info["tags"], Value::Null);
    assert_eq!(info["from"]["name"], "set.wav");
    assert_eq!(info["from"]["seconds"], 4.0);
    assert_eq!(info["from"]["lossless"], true);
    assert_eq!(
        (&info["name"], &info["bitrate"]),
        (&json!("set"), &json!(128))
    );

    let saved = f.post(
        "/api/save",
        json!({
            "summary": "An evening of it.",
            "episode": {"title": "Keys", "artist": "DJ", "date": "2026-12-23"},
        }),
    );
    assert_eq!(saved.status, 200);
    let started = f.post("/api/export", json!({"name": "set", "bitrate": 128}));
    assert_eq!(started.status, 200);
    let job = f.exported();
    assert_eq!(job["state"], "done", "{job}");
    assert_eq!(
        (&job["name"], &job["chapters"]),
        (&json!("set.mp3"), &json!(4))
    );
    assert_eq!(job["cover"], true);
    assert_eq!(job["size"], fs::metadata(&mp3).unwrap().len());

    let bytes = fs::read(&mp3).unwrap();
    assert_eq!(&bytes[..4], b"ID3\x03");
    let holds = |id: &[u8]| bytes.windows(4).any(|w| w == id);
    for id in [b"CHAP", b"CTOC", b"APIC", b"TYER", b"COMM", b"Info"] {
        assert!(holds(id), "{}", String::from_utf8_lossy(id));
    }
    let seconds = hindsight_core::audio::undecoded_seconds(&mp3).unwrap();
    assert!((seconds - 4.0).abs() < 1e-3, "{seconds}");
    assert_eq!(
        fs::read(f.path("set.wav")).unwrap(),
        before,
        "never touched"
    );
    assert!(f.leftovers().is_empty());
}

#[test]
fn an_export_never_replaces_a_file_without_being_told_to() {
    let f = fixture();
    let mp3 = f.wav_set(1);
    fs::write(&mp3, b"theirs").unwrap();
    let there = f.get("/api/export?name=set").json();
    assert_eq!(
        (&there["already"]["name"], &there["already"]["size"]),
        (&json!("set.mp3"), &json!(6))
    );
    assert_eq!(
        f.get("/api/export?name=other").json()["already"],
        Value::Null
    );
    assert_eq!(f.get("/api/export?name=..%2Fx").json()["ok"], false);

    let ask = |body| f.post("/api/export", body).status;
    assert_eq!(ask(json!({"name": "set", "bitrate": 128})), 409);
    assert_eq!(ask(json!({"name": "../set", "bitrate": 128})), 400);
    assert_eq!(ask(json!({"name": "new", "bitrate": 127})), 400);
    assert_eq!(fs::read(&mp3).unwrap(), b"theirs");
    assert_eq!(
        ask(json!({"name": "set", "bitrate": 128, "replace": true})),
        200
    );
    assert_eq!(f.exported()["state"], "done");
    assert_ne!(fs::read(&mp3).unwrap(), b"theirs");
}

#[test]
fn a_cancelled_export_leaves_nothing_and_another_can_start() {
    let f = fixture();
    let mp3 = f.wav_set(120);
    let start = || {
        f.post("/api/export", json!({"name": "set", "bitrate": 128}))
            .status
    };
    assert_eq!(start(), 200);
    assert_eq!(start(), 409, "one at a time");
    f.post("/api/export/cancel", json!({}));
    assert_eq!(f.exported()["state"], "cancelled");
    assert!(!mp3.exists());
    assert!(f.leftovers().is_empty());
    assert_eq!(f.post("/api/export/reveal", json!({})).status, 409);
    assert_eq!(start(), 200);
    // Closing the window ends it too.
    f.post("/api/close", json!({}));
    assert!(*f.closed.lock().unwrap());
    assert_eq!(f.exported()["state"], "cancelled");
}

#[test]
fn an_mp3_set_offers_its_tags_and_the_wav_beside_it_only_if_its_the_same_length() {
    let f = fixture();
    let tracklist = f.sample_set();
    f.open(&tracklist);
    let info = f.get("/api/export").json();
    assert_eq!(
        (&info["tags"], &info["from"]),
        (&json!("set.mp3"), &Value::Null)
    );
    assert_eq!(
        f.post("/api/export", json!({"name": "new", "bitrate": 128}))
            .status,
        400
    );

    wav(&f.path("set.wav"), 5); // the clip is 12s
    assert_eq!(f.get("/api/export").json()["from"], Value::Null);
    wav(&f.path("set.wav"), 12);
    assert_eq!(f.get("/api/export").json()["from"]["name"], "set.wav");
}

/// The set's names on disk, in order.
fn titles(f: &Fixture) -> Vec<String> {
    let saved = load_tracklist(&f.path("set_tracklist.md")).unwrap();
    let tracks = saved.tracklist.tracks;
    tracks.into_iter().map(|t| t.title).collect()
}

#[test]
fn saves_repeat_and_end_with_what_the_page_shows() {
    let f = fixture();
    f.open(&f.sample_set());
    let revision = f.tracklist()["revision"].clone();
    let was = titles(&f);
    let save = |tracks: Value| {
        let r = f.post("/api/save", json!({"revision": revision, "tracks": tracks}));
        assert_eq!(r.status, 200, "{}", r.body_json());
        assert_eq!(
            r.body_json()["revision"],
            revision,
            "the page's indices stay good"
        );
    };
    let new = json!({"artist": "New", "title": "Row", "timestamp": 90});
    // The same new row three times over is one row, though it has re-sorted the list...
    for name in ["H", "Harder", "Harder Better"] {
        save(
            json!([{"index": 0, "artist": "Daft Punk", "title": name}, new,
                    {"index": 1, "artist": "Chems", "title": "Two", "timestamp": 200}]),
        );
    }
    let now = titles(&f);
    assert_eq!(now[..3], ["Harder Better", "Row", "Two"]);
    assert_eq!(now.len(), was.len() + 1);
    // ...only the last name is learned, once...
    let learned = fs::read_to_string(f.path("config/corrections.json")).unwrap();
    assert!(learned.contains("Harder Better") && !learned.contains("\"Harder\""));
    // ...and undoing it all undoes it all.
    save(json!([]));
    assert_eq!(titles(&f), was);
    let learned = fs::read_to_string(f.path("config/corrections.json")).unwrap();
    assert!(!learned.contains("Harder"));
}

#[test]
fn undoing_a_new_cover_brings_the_old_one_back() {
    let f = fixture();
    let md = f.sample_set();
    fs::write(f.path("set_cover.jpg"), b"by hand").unwrap();
    f.open(&md);
    fs::write(f.path("new.png"), png()).unwrap();
    let up = f.post("/api/upload/path", json!({"path": f.path("new.png")}));
    let new = up.body_json()["ref"].clone();
    let cover = || fs::read(f.path("set_cover.jpg")).ok();
    f.post("/api/save", json!({"cover": new}));
    assert!(cover().is_some_and(|c| c != b"by hand"));
    f.post("/api/save", json!({"cover": null}));
    assert_eq!(cover(), None);
    f.post("/api/save", json!({}));
    assert_eq!(cover().as_deref(), Some(&b"by hand"[..]));
}

#[test]
fn an_earlier_version_can_be_looked_at_and_gone_back_to() {
    let f = fixture();
    f.open(&f.sample_set());
    let was = titles(&f);
    let versions = || f.get("/api/versions").body_json();
    assert_eq!(versions()["versions"], json!([]));
    // Saving what's there already is not a change.
    f.post("/api/save", json!({"tracks": []}));
    assert_eq!(versions()["versions"], json!([]));

    let edit = json!({"tracks": [{"index": 0, "artist": "Daft Punk", "title": "Wrong"}],
                      "summary": "Mine.", "episode": {"title": "Ep", "artist": "Me"}});
    assert_eq!(f.post("/api/save", edit).status, 200);
    let v = versions();
    assert_eq!(v["versions"].as_array().unwrap().len(), 1);
    assert_eq!(
        v["now"]["changes"],
        "Renamed 1 track, added the description, changed the title, artist or date"
    );
    let at = v["versions"][0]["at"].clone();
    let one = f.get(&format!("/api/versions?at={at}")).body_json();
    assert_eq!(one["tracks"][0]["change"], "renamed");
    assert_eq!(one["same"], false);

    let revision = f.tracklist()["revision"].as_u64().unwrap();
    let r = f.post("/api/versions/restore", json!({"at": at}));
    assert_eq!(r.status, 200, "{}", r.body_json());
    assert_eq!(titles(&f), was);
    let api = f.tracklist();
    assert!(api["revision"].as_u64().unwrap() > revision);
    assert_eq!(api["summary"], Value::Null);
    // What was left is a version now, and opening the set again doesn't correct it back.
    let v = versions();
    assert_eq!(v["versions"].as_array().unwrap().len(), 2);
    f.post("/api/open", json!({"path": f.path("set_tracklist.md")}));
    assert_eq!(f.tracklist()["tracks"][0]["title"], was[0].as_str());
    let gone = f.post("/api/versions/restore", json!({"at": 1}));
    assert_eq!(gone.status, 404);
}

#[test]
fn home_lists_the_folders_sets_and_the_run_in_the_window() {
    let f = fixture();
    assert_eq!(f.get("/api/home").body_json()["sets"], json!([]));
    let md = f.sample_set();
    let folder = md.parent().unwrap();
    let added = f.post("/api/home/folder", json!({"path": folder}));
    assert_eq!(added.body_json()["added"], true);
    assert_eq!(
        f.post("/api/home/folder", json!({"path": md})).body_json()["ok"],
        false
    );
    // With no path the user is asked, and may change their mind.
    assert_eq!(
        f.post("/api/home/folder", json!({})).body_json()["added"],
        false
    );

    let home = f.get("/api/home").body_json();
    assert_eq!(home["live"], Value::Null);
    let set = &home["sets"][0];
    assert_eq!(set["path"], json!(md));
    assert_eq!(set["stage"], "review");

    f.post("/api/home/hide", json!({"path": md}));
    assert_eq!(f.get("/api/home").body_json()["sets"][0]["hidden"], true);
    f.post("/api/home/folder/remove", json!({"path": folder}));
    assert_eq!(f.get("/api/home").body_json()["folders"], json!([]));
    assert_eq!(f.get("/api/home/art?path=/etc/hosts").status, 404);
}

#[test]
fn a_set_is_copied_and_saved_as_markdown_for_a_web_page() {
    let copied = Arc::new(Mutex::new(String::new()));
    let to = Arc::new(Mutex::new(None::<PathBuf>));
    let (c, t) = (copied.clone(), to.clone());
    let f = fixture_changed(None, move |config| {
        config.copy = Box::new(move |text| {
            *c.lock().unwrap() = text.into();
            Ok(())
        });
        config.choose = Box::new(move |what| {
            let crate::Choose::SaveMarkdown(folder, name) = what else {
                panic!("{what:?}");
            };
            assert_eq!(name, "set.md");
            assert!(folder.is_dir());
            t.lock().unwrap().clone()
        });
    });
    assert_eq!(f.post("/api/copy", json!({})).status, 409, "no set is open");
    let md = f.sample_set();
    f.open(&md);
    assert_eq!(f.tell("/api/copy", json!({}))["ok"], true);
    let text = copied.lock().unwrap().clone();
    assert!(text.contains("1. **"), "{text}");
    assert!(
        !text.contains("<!--") && !text.contains("# Tracklist"),
        "{text}"
    );
    f.tell("/api/copy", json!({"text": "an address"}));
    assert_eq!(*copied.lock().unwrap(), "an address");

    let save = || f.tell("/api/markdown/save", json!({}));
    assert_eq!(save(), json!({"ok": true, "saved": null}));
    *to.lock().unwrap() = Some(f.path("page.md"));
    assert_eq!(save()["saved"], "page.md");
    assert_eq!(fs::read_to_string(f.path("page.md")).unwrap(), text);
    let own = fs::read(&md).unwrap();
    *to.lock().unwrap() = Some(f.path("set_tracklist.md"));
    assert_eq!(save()["ok"], false);
    assert_eq!(fs::read(&md).unwrap(), own);
}

#[test]
fn a_past_shows_cover_comes_from_the_users_website() {
    let f = fixture();
    let folder = f.path("sets");
    fs::create_dir_all(&folder).unwrap();
    let old = folder.join("2025-01-18-Radio-Room.wav");
    fs::File::create(&old).unwrap().set_len(20_000_000).unwrap();
    f.tell("/api/home/folder", json!({"path": folder}));
    let home = f.ask("/api/home");
    assert_eq!(
        (&home["site"], &home["sets"][0]["art"]),
        (&Value::Null, &Value::Null)
    );
    assert!(
        f.web.0.lock().unwrap().is_empty(),
        "nothing's asked for without a site"
    );

    assert_eq!(
        f.tell("/api/home/site", json!({"address": "nope"}))["ok"],
        false
    );
    assert_eq!(
        f.tell("/api/home/site", json!({"address": "dj.example"}))["ok"],
        true
    );
    f.wait_until("the cover", |f| {
        !f.ask("/api/home")["sets"][0]["art"].is_null()
    });
    let home = f.ask("/api/home");
    assert_eq!(home["site"]["address"], "https://dj.example/");
    assert_eq!(home["site"]["shows"], 1);
    let art = format!("/api/home/art?path={}", old.display());
    assert_eq!(f.get(&art).status, 200);
    f.tell("/api/home/site", json!({"address": ""}));
    assert_eq!(f.ask("/api/home")["sets"][0]["art"], Value::Null);
}

#[test]
fn home_says_how_the_run_is_getting_on() {
    let f = fixture();
    let audio = f.set(None);
    f.open(&audio);
    f.gate.allow(2);
    f.wait_until("two probes", |f| {
        f.get("/api/home").body_json()["live"]["done"]
            .as_f64()
            .is_some_and(|d| d > 0.0)
    });
    let live = f.get("/api/home").body_json()["live"].clone();
    assert_eq!(live["audio"], json!(audio));
    assert!(live["done"].as_f64().unwrap() < 1.0);
    f.gate.allow(10_000);
    f.wait_until("the end", |f| {
        f.get("/api/home").body_json()["live"].is_null()
    });
}

// ---- publishing ----

/// A stand-in for S3: what's in the bucket, and how it misbehaves.
#[derive(Default)]
struct Bucket {
    files: std::collections::BTreeMap<String, Vec<u8>>,
    /// Each unfinished upload's parts, by its ID.
    uploads: std::collections::BTreeMap<String, std::collections::BTreeMap<usize, Vec<u8>>>,
    asked: Vec<String>,
    /// Hang up on this many parts, or on the answer to finishing.
    drop_parts: usize,
    drop_finish: usize,
    /// Refuse everything with this code.
    refuse: Option<&'static str>,
    no_acls: bool,
    acl: Vec<bool>,
}

struct FakeS3 {
    base: String,
    bucket: Arc<Mutex<Bucket>>,
}

fn fake_s3() -> FakeS3 {
    let server = tiny_http::Server::http("127.0.0.1:0").unwrap();
    let base = format!("http://{}", server.server_addr());
    let bucket = Arc::new(Mutex::new(Bucket::default()));
    let b = bucket.clone();
    std::thread::spawn(move || {
        for request in server.incoming_requests() {
            let b = b.clone();
            std::thread::spawn(move || answer_s3(&b, request));
        }
    });
    FakeS3 { base, bucket }
}

/// A connection that breaks: tiny_http can't close one, so it answers with nonsense.
fn hang_up(request: tiny_http::Request) {
    use std::io::Write;
    let mut out = request.into_writer();
    let _ = out.write_all(b"gone\r\n\r\n").and_then(|()| out.flush());
}

fn answer_s3(bucket: &Mutex<Bucket>, mut request: tiny_http::Request) {
    use tiny_http::{Header, Method, Response};
    let mut body = Vec::new();
    let _ = std::io::Read::read_to_end(request.as_reader(), &mut body);
    let url = request.url().to_string();
    let (path, query) = url.split_once('?').unwrap_or((&url, ""));
    let key = path.trim_start_matches('/').to_string();
    let method = request.method().clone();
    let header = |name: &'static str| {
        let found = request.headers().iter().find(|h| h.field.equiv(name));
        found.map(|h| h.value.to_string())
    };
    let signed = header("authorization");
    let mut b = bucket.lock().unwrap();
    b.asked.push(format!("{method} {url}"));
    let reply = |request: tiny_http::Request, status: u16, text: String, headers: &[String]| {
        let mut r = Response::from_string(text)
            .with_status_code(status)
            .with_chunked_threshold(usize::MAX);
        for h in headers {
            r.add_header(h.parse::<Header>().unwrap());
        }
        let _ = request.respond(r);
    };
    let refuse = |request, status, code: &str| {
        let xml = format!("<Error><Code>{code}</Code><Message>No.</Message></Error>");
        reply(request, status, xml, &[]);
    };
    if let Some(signed) = &signed {
        assert!(signed.starts_with("AWS4-HMAC-SHA256 Credential=AKIAIOSFODNN7EXAMPLE/"));
        if let Some(code) = b.refuse {
            return refuse(request, 403, code);
        }
    }
    let upload = query
        .split('&')
        .find_map(|q| q.strip_prefix("uploadId="))
        .map(str::to_string);
    match (&method, upload) {
        (Method::Head, _) => match b.files.get(&key) {
            Some(data) => {
                let when = "Last-Modified: Tue, 03 Nov 2026 19:40:47 GMT".to_string();
                reply(request, 200, "x".repeat(data.len()), &[when]);
            }
            None => reply(request, 404, String::new(), &[]),
        },
        (Method::Post, None) => {
            let public = header("x-amz-acl").is_some();
            b.acl.push(public);
            if public && b.no_acls {
                return refuse(request, 400, "AccessControlListNotSupported");
            }
            let id = format!("up{}", b.acl.len());
            b.uploads.insert(id.clone(), Default::default());
            let xml = format!("<R><UploadId>{id}</UploadId></R>");
            reply(request, 200, xml, &[]);
        }
        (Method::Put, Some(id)) => {
            if b.drop_parts > 0 {
                b.drop_parts -= 1;
                hang_up(request);
                return;
            }
            let number = query.split('&').find_map(|q| q.strip_prefix("partNumber="));
            let number: usize = number.unwrap().parse().unwrap();
            let parts = b.uploads.get_mut(&id).unwrap();
            parts.insert(number, body);
            reply(
                request,
                200,
                String::new(),
                &[format!("ETag: \"p{number}\"")],
            );
        }
        (Method::Post, Some(id)) => {
            let Some(parts) = b.uploads.get(&id).cloned() else {
                return refuse(request, 404, "NoSuchUpload");
            };
            if header("if-none-match").is_some() && b.files.contains_key(&key) {
                return refuse(request, 412, "PreconditionFailed");
            }
            let listed = String::from_utf8(body).unwrap();
            for number in parts.keys() {
                assert!(listed.contains(&format!("<ETag>&quot;p{number}&quot;</ETag>")));
            }
            b.files.insert(key, parts.into_values().flatten().collect());
            b.uploads.remove(&id);
            if b.drop_finish > 0 {
                b.drop_finish -= 1;
                hang_up(request);
                return;
            }
            reply(request, 200, "<R></R>".into(), &[]);
        }
        (Method::Delete, Some(id)) => {
            b.uploads.remove(&id);
            reply(request, 204, String::new(), &[]);
        }
        // Nothing here ever deletes a file.
        other => panic!("{other:?} {url}"),
    }
}

impl FakeS3 {
    fn bucket(&self) -> MutexGuard<'_, Bucket> {
        self.bucket.lock().unwrap()
    }
}

/// A set with its MP3, and somewhere to publish it.
fn publishing() -> (Fixture, FakeS3) {
    let s3 = fake_s3();
    let base = s3.base.clone();
    let f = fixture_changed(None, move |c| c.s3 = Some(base));
    let audio = f.sample_set();
    f.open(&audio);
    let saved = f.tell("/api/publish/settings", s3_settings());
    assert_eq!(saved["ok"], true, "{saved}");
    (f, s3)
}

fn s3_settings() -> Value {
    json!({
        "bucket": "my-media", "region": "us-west-2", "folder": "sets", "address": "",
        "key_id": "AKIAIOSFODNN7EXAMPLE", "secret": "shh-very-secret",
    })
}

impl Fixture {
    fn ask(&self, target: &str) -> Value {
        self.get(target).body_json()
    }

    fn tell(&self, target: &str, body: Value) -> Value {
        self.post(target, body).body_json()
    }

    fn published(&self) -> Value {
        let since = Instant::now();
        loop {
            let job = self.ask("/api/publish/job");
            if job["state"] != "running" {
                return job;
            }
            assert!(since.elapsed() < Duration::from_secs(20), "{job}");
            std::thread::sleep(Duration::from_millis(10));
        }
    }
}

#[test]
fn a_set_is_published_to_its_folder() {
    let (f, s3) = publishing();
    let info = f.ask("/api/publish");
    assert_eq!(info["file"]["name"], "set");
    assert_eq!(info["to"], json!({"bucket": "my-media", "folder": "sets"}));
    let named = f.ask("/api/publish?name=2026-09-28%20Keys");
    let address = format!("{}/sets/2026-09-28%20Keys.mp3", s3.base);
    assert_eq!(
        (&named["address"], &named["already"]),
        (&json!(address), &Value::Null)
    );

    s3.bucket().drop_parts = 2; // the connection goes twice
    s3.bucket().no_acls = true; // and the bucket has its own rule for who can read
    let began = f.tell("/api/publish", json!({"name": "2026-09-28 Keys"}));
    assert_eq!(began["ok"], true, "{began}");
    let done = f.published();
    assert_eq!(
        (&done["state"], &done["public"]),
        (&json!("done"), &json!(true)),
        "{done}"
    );
    assert_eq!(done["address"], address);
    let sent = s3.bucket().files["sets/2026-09-28%20Keys.mp3"].clone();
    assert_eq!(sent, fs::read(f.path("set.mp3")).unwrap());
    assert_eq!(s3.bucket().acl, [true, false]);
    assert!(s3.bucket().uploads.is_empty());
    // What a website's form asks for, there again whenever it's wanted.
    assert_eq!(f.tracklist()["published"], true);
    let again = f.ask("/api/publish");
    let was = &again["published"];
    assert_eq!(was["address"], address);
    assert_eq!(was["size"], sent.len());
    assert!(was["seconds"].as_f64().unwrap() > 0.0, "{was}");
    assert_eq!(was["seconds"], done["seconds"]);
    assert_eq!(again["file"]["newer"], false);
    // One noted before lengths were gets it from the MP3, while that's still the same file.
    let note = f.path("set_published.json");
    let mut old: Value = serde_json::from_slice(&fs::read(&note).unwrap()).unwrap();
    old.as_object_mut().unwrap().remove("seconds");
    fs::write(&note, old.to_string()).unwrap();
    assert_eq!(
        f.ask("/api/publish")["published"]["seconds"],
        done["seconds"]
    );
    old["at"] = json!(1);
    fs::write(&note, old.to_string()).unwrap();
    let changed = f.ask("/api/publish");
    assert_eq!(changed["published"].get("seconds"), None);
    assert_eq!(changed["file"]["newer"], true);
    // The home screen knows, once the set has been exported.
    let kept = fs::read_to_string(f.path("config/config.json")).unwrap();
    assert!(
        !kept.contains("shh") && !kept.contains("unfinished"),
        "{kept}"
    );
    assert!(!f.ask("/api/publish/settings").to_string().contains("shh"));
}

#[test]
fn nothing_is_replaced_without_being_told_to() {
    let (f, s3) = publishing();
    s3.bucket()
        .files
        .insert("sets/set.mp3".into(), b"theirs".to_vec());
    let named = f.ask("/api/publish?name=set");
    assert_eq!(
        named["already"],
        json!({"size": 6, "modified": 1_793_734_847_000_u64})
    );
    f.tell("/api/publish", json!({"name": "set"}));
    let job = f.published();
    assert_eq!(
        job["error"], "there's already a file with that name",
        "{job}"
    );
    assert_eq!(s3.bucket().files["sets/set.mp3"], b"theirs");
    assert!(!s3.bucket().asked.iter().any(|a| a.starts_with("PUT")));
    f.tell("/api/publish", json!({"name": "set", "replace": true}));
    assert_eq!(f.published()["state"], "done");
    assert_ne!(s3.bucket().files["sets/set.mp3"], b"theirs");
}

#[test]
fn a_lost_answer_to_the_last_call_is_still_a_finished_upload() {
    let (f, s3) = publishing();
    s3.bucket().drop_finish = 1;
    f.tell("/api/publish", json!({"name": "set"}));
    let job = f.published();
    assert_eq!(job["state"], "done", "{job}");
}

#[test]
fn a_refused_upload_says_why_and_leaves_nothing() {
    let (f, s3) = publishing();
    s3.bucket().refuse = Some("SignatureDoesNotMatch");
    f.tell("/api/publish", json!({"name": "set"}));
    let job = f.published();
    assert_eq!(
        job["error"],
        "the secret key doesn't go with that access key ID"
    );
    let tested = f.tell("/api/publish/test", s3_settings());
    assert_eq!(tested["error"], job["error"]);
    s3.bucket().refuse = Some("AccessDenied");
    let named = f.ask("/api/publish?name=set");
    assert_eq!(
        named["unsure"],
        "this access key can't check what's in the folder"
    );
    s3.bucket().refuse = None;
    assert_eq!(f.tell("/api/publish/test", s3_settings())["ok"], true);
    assert!(s3.bucket().uploads.is_empty() && s3.bucket().files.is_empty());
}

#[test]
fn a_cancelled_upload_is_dropped_and_one_cut_off_is_cleared_away_next_time() {
    let (f, s3) = publishing();
    s3.bucket().drop_parts = usize::MAX;
    f.tell("/api/publish", json!({"name": "set"}));
    let since = Instant::now();
    while f.ask("/api/publish/job")["waiting"] != true {
        assert!(since.elapsed() < Duration::from_secs(10));
        std::thread::sleep(Duration::from_millis(5));
    }
    let again = f.tell("/api/publish", json!({"name": "set"}));
    assert_eq!(again["error"], "already uploading");
    f.editor.cancel_publishing();
    assert_eq!(f.published()["state"], "cancelled");
    assert!(s3.bucket().uploads.is_empty() && s3.bucket().files.is_empty());

    s3.bucket().drop_parts = 0;
    s3.bucket().uploads.insert("old".into(), Default::default());
    let config = f.path("config/config.json");
    let mut saved: Value = serde_json::from_slice(&fs::read(&config).unwrap()).unwrap();
    saved["unfinished_upload"] =
        json!({"bucket": "my-media", "key": "sets/a.mp3", "upload": "old"});
    fs::write(&config, saved.to_string()).unwrap();
    f.tell("/api/publish", json!({"name": "set"}));
    assert_eq!(f.published()["state"], "done");
    assert!(s3.bucket().uploads.is_empty());
}

#[test]
fn publishing_settings_need_a_secret_that_goes_with_the_key() {
    let (f, _s3) = publishing();
    let mut typed = s3_settings();
    typed["secret"] = json!("");
    typed["folder"] = json!("/other/");
    assert_eq!(f.tell("/api/publish/settings", typed.clone())["ok"], true);
    let kept = f.ask("/api/publish/settings");
    assert_eq!(kept["settings"]["folder"], "other");
    typed["key_id"] = json!("AKIAIOSFODNN7ANOTHER");
    let refused = f.tell("/api/publish/settings", typed);
    assert_eq!(refused["error"], "enter the secret key that goes with it");
    let from = f
        .ask("/api/publish/settings?from=https%3A%2F%2Fa-b.s3.us-east-2.amazonaws.com%2Fc%2Fd.mp3");
    assert_eq!(from["settings"]["bucket"], "a-b");
}

#[test]
fn the_last_checks_compare_the_mp3_with_the_set() {
    let (f, _s3) = publishing();
    let says = |f: &Fixture| -> Vec<(bool, String)> {
        let info = f.ask("/api/publish");
        let all = info["file"]["checks"].as_array().unwrap();
        all.iter()
            .map(|c| (c["good"] == true, c["says"].as_str().unwrap().to_string()))
            .collect()
    };
    let before = says(&f);
    assert!(
        before.contains(&(false, "There are no chapters in the MP3".into())),
        "{before:?}"
    );
    assert_eq!(f.tell("/api/chapters", json!({}))["ok"], true);
    let after = says(&f);
    assert!(
        after[0].0 && after[0].1.ends_with("chapters, the same as the tracklist"),
        "{after:?}"
    );
    let edit = json!({"tracks": [{"index": 0, "artist": "Someone", "title": "Else"}]});
    assert_eq!(f.tell("/api/save", edit)["ok"], true);
    let changed = says(&f);
    assert_eq!(
        changed[0],
        (
            false,
            "The tracklist has changed since this MP3 was made".into()
        )
    );
}
