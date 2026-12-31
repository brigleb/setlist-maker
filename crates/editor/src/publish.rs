//! Publish: the set's finished MP3 to the user's folder on Amazon S3, and that folder's settings.
//! Like an export it runs in the background, one at a time, and the page polls
//! `/api/publish/job`. It only ever adds a file to that folder: one that's there is replaced when
//! the user says so, and nothing is deleted.

use std::path::{Path, PathBuf};
use std::sync::atomic::Ordering;
use std::sync::{Arc, Mutex, MutexGuard};
use std::time::{Duration, Instant, SystemTime};

use serde_json::{Map, Value, json};

use hindsight_core::chapters;
use hindsight_core::model::Tracklist;
use hindsight_core::model::episode::episode_tags_in;
use hindsight_core::model::publish::{
    Destination, Published, Unfinished, keep_published, keep_unfinished, published, unfinished,
};
use hindsight_core::model::versions::millis;
use hindsight_core::s3::{Client, Going, Keys, Object, S3Error, bucket_url};

use crate::Editor;
use crate::export::{file_name, length, target};
use crate::http::{Reply, Request};
use crate::session::{Phase, is_mp3_file};

/// How long closing the window waits for an upload to notice it was cancelled.
const CANCEL_WAIT: Duration = Duration::from_secs(3);

#[derive(Clone, Default)]
enum Job {
    #[default]
    None,
    Running {
        name: String,
        size: u64,
        going: Arc<Going>,
    },
    Done {
        what: Published,
        /// Whether its address opens for anyone; `None` when that couldn't be asked.
        public: Option<bool>,
    },
    Failed {
        name: String,
        why: String,
    },
    Cancelled,
}

#[derive(Default)]
pub(crate) struct Publishing {
    job: Mutex<Job>,
    /// The key last read from the Keychain, which can ask the user each time.
    keys: Mutex<Option<Keys>>,
}

impl Publishing {
    fn job(&self) -> MutexGuard<'_, Job> {
        self.job.lock().unwrap_or_else(|e| e.into_inner())
    }

    fn keys(&self) -> MutexGuard<'_, Option<Keys>> {
        self.keys.lock().unwrap_or_else(|e| e.into_inner())
    }
}

struct Order {
    from: PathBuf,
    size: u64,
    name: String,
    replace: bool,
    to: Destination,
    client: Client,
    tracklist_path: PathBuf,
}

/// One of the last checks: what it found, and whether that's how it should be.
fn check(good: bool, says: impl Into<String>) -> Value {
    json!({"good": good, "says": says.into()})
}

fn words(list: &[&str]) -> String {
    match list {
        [] => String::new(),
        [one] => one.to_string(),
        [rest @ .., last] => format!("{} and {last}", rest.join(", ")),
    }
}

fn there(o: &Object) -> Value {
    json!({"size": o.size, "modified": o.modified})
}

impl Editor {
    /// The set's finished MP3: its own recording, else the one an export made from that.
    fn finished_mp3(&self) -> Result<Option<PathBuf>, Reply> {
        let audio = self.set_audio()?;
        if is_mp3_file(&audio) {
            return Ok(Some(audio).filter(|a| a.is_file()));
        }
        let made = self.exports.made();
        let made = made.filter(|m| m.parent() == audio.parent() && m.is_file());
        let named = || Some(audio.with_extension("mp3")).filter(|m| m.is_file());
        Ok(made.or_else(named))
    }

    /// What's in the MP3, against what the set says now.
    fn checks(&self, mp3: &Path, set: &Tracklist, path: &Path) -> Vec<Value> {
        let file = match chapters::read_back(mp3) {
            Ok(file) => file,
            Err(e) => {
                return vec![check(
                    false,
                    format!("The MP3's details can't be read: {e}"),
                )];
            }
        };
        let tags = episode_tags_in(&self.config.config_dir, path);
        let art = &self.config.artwork;
        let now = chapters::prepare(set, path, 0, &tags, None, false, art, &mut |_| {});
        let now: Vec<(u32, String)> = now
            .chapters
            .into_iter()
            .map(|c| (c.start_ms, c.title))
            .collect();
        let mut all = vec![match file.chapters.len() {
            0 => check(false, "There are no chapters in the MP3"),
            _ if file.chapters != now => json!({
                "good": false,
                "changed": true,
                "says": "The tracklist has changed since this MP3 was made",
            }),
            1 => check(true, "1 chapter, the same as the tracklist"),
            n => check(true, format!("{n} chapters, the same as the tracklist")),
        }];
        let details = [
            ("title", !file.title.is_empty()),
            ("artist", !file.artist.is_empty()),
            ("date", file.dated),
            ("cover", file.cover),
            ("description", file.described),
        ];
        let named = |there: bool| -> Vec<&str> {
            let of = details.iter().filter(|(_, is)| *is == there);
            of.map(|(name, _)| *name).collect()
        };
        let (has, lacks) = (named(true), named(false));
        if !has.is_empty() {
            let are = if has.len() == 1 { "is" } else { "are" };
            let says = format!("Its {} {are} in the file", words(&has));
            all.push(check(true, says));
        }
        if !lacks.is_empty() {
            all.push(check(false, format!("It has no {}", lacks.join(" or "))));
        }
        let renamed = |theirs: &str, ours: &str| !theirs.is_empty() && theirs.trim() != ours.trim();
        if renamed(&file.title, &tags.title) || renamed(&file.artist, &tags.artist) {
            let says = format!("In the file it's “{}” by {}", file.title, file.artist);
            all.push(check(false, says));
        }
        all
    }

    fn base(&self, to: &Destination) -> String {
        let own = || bucket_url(&to.bucket, &to.region);
        self.config.s3.clone().unwrap_or_else(own)
    }

    fn address(&self, to: &Destination, name: &str) -> String {
        to.address_of(name, self.config.s3.as_deref())
    }

    fn client(&self, to: &Destination, keys: Keys) -> Result<Client, String> {
        Client::new(&self.base(to), &to.region, keys)
            .map(|c| c.retrying_after(self.config.s3_retry))
            .map_err(|e| e.to_string())
    }

    /// The keys for a destination, from the Keychain the first time.
    fn keys(&self, id: &str) -> Result<Keys, String> {
        let mut held = self.publishing.keys();
        if let Some(keys) = &*held
            && keys.id == id
        {
            return Ok(keys.clone());
        }
        let secret =
            self.config.secrets.get(id)?.ok_or(
                "the secret key isn't in the Keychain. Enter it again in Publishing settings",
            )?;
        let keys = Keys {
            id: id.into(),
            secret,
        };
        *held = Some(keys.clone());
        Ok(keys)
    }

    /// What the sheet opens with. `?name=` asks about that name in the bucket instead.
    pub(crate) fn publish_info(&self, req: &Request) -> Reply {
        let mp3 = self.finished_mp3();
        let to = Destination::load(&self.config.config_dir);
        if let Some(name) = req.param("name") {
            let name = match target(Path::new(""), &name) {
                Ok(path) => file_name(&path),
                Err(why) => return Reply::ok(json!({"ok": false, "error": why})),
            };
            let Some(to) = to else {
                return Reply::error(400, "there's nowhere to publish to yet");
            };
            return match self.taken(&to, &name) {
                Ok(object) => Reply::ok(json!({
                    "ok": true,
                    "address": self.address(&to, &name),
                    "already": object.as_ref().map(there),
                })),
                Err(why) => Reply::ok(json!({
                    "ok": true,
                    "address": self.address(&to, &name),
                    "already": null,
                    "unsure": why,
                })),
            };
        }
        let (tracklist, tracklist_path) = match &self.state().phase {
            Phase::Editing(set) => (set.tracklist.clone(), set.tracklist_path.clone()),
            _ => return Reply::error(409, "no set is open"),
        };
        let mut was = published(&tracklist_path);
        let mp3 = match mp3 {
            Ok(mp3) => mp3,
            // What was published can be looked up without the recording.
            Err(_) if was.is_some() => None,
            Err(refused) => return refused,
        };
        let seconds = mp3.as_deref().and_then(length);
        let on_disk = mp3.as_deref().and_then(|m| m.metadata().ok());
        let mut newer = false;
        if let (Some(was), Some(here)) = (&mut was, &on_disk) {
            newer = here.modified().is_ok_and(|t| millis(t) > was.at);
            // One published before its length was noted, if this is still that file.
            if was.seconds.is_none() && !newer && here.len() == was.size {
                was.seconds = seconds;
            }
        }
        let file = mp3.map(|mp3| {
            json!({
                "name": mp3.file_stem().unwrap_or_default().to_string_lossy(),
                "size": on_disk.as_ref().map_or(0, |m| m.len()),
                "seconds": seconds,
                "newer": newer,
                "checks": self.checks(&mp3, &tracklist, &tracklist_path),
            })
        });
        Reply::ok(json!({
            "ok": true,
            "file": file,
            "to": to.map(|d| json!({"bucket": d.bucket, "folder": d.folder})),
            "published": was,
        }))
    }

    /// What has that name in the bucket already. A key that can't list the bucket isn't told
    /// what's missing from it, so its public address is asked as well.
    fn taken(&self, to: &Destination, name: &str) -> Result<Option<Object>, String> {
        let client = self.client(to, self.keys(&to.key_id)?)?;
        match client.look(&to.key(name)) {
            Err(S3Error::Refused {
                status: 403,
                region: None,
                ..
            }) => match client.public(&self.address(to, name)) {
                Ok(Some(object)) => Ok(Some(object)),
                _ => Err("this access key can't check what's in the folder".into()),
            },
            other => other.map_err(|e| e.to_string()),
        }
    }

    pub(crate) fn publish_job(&self) -> Reply {
        Reply::ok(match &*self.publishing.job() {
            Job::None => json!({"state": "none"}),
            Job::Running { name, size, going } => json!({
                "state": "running",
                "name": name,
                "size": size,
                "sent": going.sent.load(Ordering::SeqCst),
                "waiting": going.waiting.load(Ordering::SeqCst),
            }),
            Job::Done { what, public } => json!({
                "state": "done",
                "name": what.name,
                "size": what.size,
                "seconds": what.seconds,
                "address": what.address,
                "public": public,
            }),
            Job::Failed { name, why } => json!({"state": "failed", "name": name, "error": why}),
            Job::Cancelled => json!({"state": "cancelled"}),
        })
    }

    pub(crate) fn publish(self: &Arc<Self>, body: &Map<String, Value>) -> Result<Value, Reply> {
        let bad = |why: String| Reply::error(400, why);
        let name = body.get("name").and_then(Value::as_str).unwrap_or_default();
        let name = file_name(&target(Path::new(""), name).map_err(bad)?);
        let from = self
            .finished_mp3()?
            .ok_or_else(|| bad("the set has no MP3 yet".into()))?;
        let tracklist_path = match &self.state().phase {
            Phase::Editing(set) => set.tracklist_path.clone(),
            _ => return Err(Reply::error(409, "no set is open")),
        };
        // Checked again: the file can be edited by hand.
        let to = Destination::load(&self.config.config_dir)
            .ok_or_else(|| bad("there's nowhere to publish to yet".into()))?
            .checked()
            .map_err(bad)?;
        let client = self.client(&to, self.keys(&to.key_id).map_err(bad)?);
        let order = Order {
            size: from.metadata().map_or(0, |m| m.len()),
            from,
            name: name.clone(),
            replace: body.get("replace").and_then(Value::as_bool) == Some(true),
            to,
            client: client.map_err(bad)?,
            tracklist_path,
        };
        let going = Arc::new(Going::default());
        {
            let mut job = self.publishing.job();
            if matches!(*job, Job::Running { .. }) {
                return Err(Reply::error(409, "already uploading"));
            }
            *job = Job::Running {
                name,
                size: order.size,
                going: going.clone(),
            };
        }
        let editor = self.clone();
        std::thread::Builder::new()
            .name("hindsight-publish".into())
            .spawn(move || {
                let sent = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                    editor.send_it(&order, &going)
                }))
                .unwrap_or_else(|_| Err(S3Error::File("the upload crashed".into())));
                *editor.publishing.job() = match sent {
                    Ok(done) => done,
                    Err(S3Error::Cancelled) => Job::Cancelled,
                    Err(e) => {
                        log::warn!("publishing {}: {e}", order.name);
                        Job::Failed {
                            name: order.name.clone(),
                            why: e.to_string(),
                        }
                    }
                };
            })
            .expect("spawn the upload thread");
        Ok(json!({"ok": true}))
    }

    fn send_it(&self, order: &Order, going: &Arc<Going>) -> Result<Job, S3Error> {
        let config = &self.config.config_dir;
        let (client, key) = (&order.client, order.to.key(&order.name));
        // One Hindsight quit in the middle of. Its parts are charged for until they're dropped.
        if let Some(old) = unfinished(config).filter(|u| u.bucket == order.to.bucket) {
            match client.abandon(&old.key, &old.upload) {
                Err(S3Error::Unreachable(_)) => {}
                _ => keep_unfinished(config, None),
            }
        }
        // Said now rather than after it's all been sent; S3 checks again at the end.
        if !order.replace && matches!(client.look(&key), Ok(Some(_))) {
            return Err(S3Error::AlreadyThere);
        }
        client.upload(&key, &order.from, order.replace, going, &mut |upload| {
            let begun = upload.map(|upload| Unfinished {
                bucket: order.to.bucket.clone(),
                key: key.clone(),
                upload: upload.into(),
            });
            keep_unfinished(config, begun.as_ref());
        })?;
        let what = Published {
            at: millis(SystemTime::now()),
            address: self.address(&order.to, &order.name),
            name: order.name.clone(),
            size: order.size,
            seconds: length(&order.from),
        };
        if let Err(e) = keep_published(&order.tracklist_path, &what) {
            log::warn!("can't note that the set was published: {e}");
        }
        let public = client.public(&what.address).ok();
        Ok(Job::Done {
            // A web address of the user's own may not say how big a file is.
            public: public.map(|o| o.is_some_and(|o| [0, order.size].contains(&o.size))),
            what,
        })
    }

    pub(crate) fn stop_publishing(&self) -> Value {
        if let Job::Running { going, .. } = &*self.publishing.job() {
            going.cancelled.store(true, Ordering::SeqCst);
        }
        json!({"ok": true})
    }

    /// Stops an upload, and gives it a moment to clear away what it had sent: when the app
    /// quits.
    pub fn cancel_publishing(&self) {
        self.stop_publishing();
        let since = Instant::now();
        while matches!(*self.publishing.job(), Job::Running { .. }) && since.elapsed() < CANCEL_WAIT
        {
            std::thread::sleep(Duration::from_millis(20));
        }
    }

    // ---- the settings ----

    /// The destination, never with its secret key. `?from=` reads one out of an address.
    pub(crate) fn publish_settings(&self, req: &Request) -> Reply {
        let found = match req.param("from") {
            Some(address) => Destination::from_address(&address),
            None => Destination::load(&self.config.config_dir),
        };
        Reply::ok(json!({"ok": true, "settings": found}))
    }

    /// What the sheet has typed in it, with the secret key it was given or the one kept.
    fn typed(&self, body: &Map<String, Value>) -> Result<(Destination, Keys), Reply> {
        let bad = |why: String| Reply::error(400, why);
        let to: Destination = serde_json::from_value(Value::Object(body.clone()))
            .map_err(|_| bad("those settings can't be read".into()))?;
        let to = to.checked().map_err(bad)?;
        let typed = body.get("secret").and_then(Value::as_str).map(str::trim);
        let keys = match typed.filter(|s| !s.is_empty()) {
            Some(secret) => Keys {
                id: to.key_id.clone(),
                secret: secret.into(),
            },
            // One is only kept for the key that's saved, so for another there's nothing to ask.
            None => match Destination::load(&self.config.config_dir) {
                Some(saved) if saved.key_id == to.key_id => self.keys(&to.key_id).map_err(bad)?,
                _ => return Err(bad("enter the secret key that goes with it".into())),
            },
        };
        Ok((to, keys))
    }

    pub(crate) fn save_publish_settings(&self, body: &Map<String, Value>) -> Result<Value, Reply> {
        let (to, keys) = self.typed(body)?;
        let failed = |why: String| Reply::error(500, why);
        let before = Destination::load(&self.config.config_dir);
        self.config
            .secrets
            .set(&keys.id, &keys.secret)
            .map_err(failed)?;
        to.save(&self.config.config_dir)
            .map_err(|e| failed(format!("can't save the settings: {e}")))?;
        if let Some(old) = before.filter(|b| b.key_id != keys.id)
            && let Err(e) = self.config.secrets.forget(&old.key_id)
        {
            log::warn!("can't forget the old key: {e}");
        }
        *self.publishing.keys() = Some(keys);
        Ok(json!({"ok": true}))
    }

    /// Whether those settings work, before they're saved: begins an upload there and drops it.
    pub(crate) fn test_publish_settings(&self, body: &Map<String, Value>) -> Result<Value, Reply> {
        let (to, keys) = self.typed(body)?;
        let client = self.client(&to, keys).map_err(|e| Reply::error(500, e))?;
        Ok(match client.test(&to.key("hindsight-connection-test")) {
            Ok(()) => json!({"ok": true}),
            Err(e) => {
                let region = match &e {
                    S3Error::Refused { region, .. } => region.clone(),
                    _ => None,
                };
                json!({"ok": false, "error": e.to_string(), "region": region})
            }
        })
    }
}
