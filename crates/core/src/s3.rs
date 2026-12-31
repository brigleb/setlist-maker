//! Uploading one file to Amazon S3: the few calls that takes, signed here (Signature Version 4)
//! rather than through Amazon's SDK, which would bring an async runtime with it.
//!
//! A set is hundreds of megabytes over a home connection, so it goes up in parts. Each is sent
//! again until it arrives, and nothing appears in the bucket until all of them have. The only
//! thing ever removed is an unfinished upload of ours; there's no call here that deletes a file.

use std::fs::File;
use std::io::{self, Read};
use std::path::Path;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, LazyLock};
use std::time::{Duration, Instant};

use chrono::{DateTime, Utc};
use hmac::{Hmac, Mac};
use regex::Regex;
use reqwest::blocking::{Body, Response};
use reqwest::{Method, Url};
use sha2::{Digest, Sha256};

/// S3 takes at least 5 MB for each part but the last, and at most 10,000 parts.
const PART: usize = 6 << 20;
/// For one part: any slower than 35 KB/s is a connection that has gone.
const PART_TIMEOUT: Duration = Duration::from_secs(180);
const TIMEOUT: Duration = Duration::from_secs(30);
/// How often a part S3 itself keeps failing is sent. A lost connection has no limit.
const TRIES: usize = 8;

/// An access key. No `Debug`, so it can't end up in a log.
#[derive(Clone)]
pub struct Keys {
    pub id: String,
    pub secret: String,
}

#[derive(Debug, Clone, PartialEq)]
pub enum S3Error {
    Cancelled,
    /// No answer: offline, or the connection dropped.
    Unreachable(String),
    /// S3's own refusal.
    Refused {
        status: u16,
        code: String,
        message: String,
        /// Where the bucket really is, when that's what's wrong.
        region: Option<String>,
    },
    /// Something was already there under that name.
    AlreadyThere,
    File(String),
}

impl S3Error {
    fn code(&self) -> &str {
        match self {
            S3Error::Refused { code, .. } => code,
            _ => "",
        }
    }

    /// S3 having a bad moment, rather than saying no.
    fn passing(&self) -> bool {
        match self {
            S3Error::Refused { status, code, .. } => {
                *status >= 500 || *status == 429 || code == "RequestTimeout"
            }
            _ => false,
        }
    }
}

impl std::fmt::Display for S3Error {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        let S3Error::Refused {
            status,
            code,
            message,
            region,
        } = self
        else {
            return match self {
                S3Error::Cancelled => write!(f, "cancelled"),
                S3Error::AlreadyThere => write!(f, "there's already a file with that name"),
                S3Error::File(why) => write!(f, "{why}"),
                _ => write!(f, "can't reach Amazon S3"),
            };
        };
        if let Some(region) = region {
            return write!(f, "that bucket is in another region: {region}");
        }
        match code.as_str() {
            "InvalidAccessKeyId" => write!(f, "Amazon doesn't know that access key ID"),
            "SignatureDoesNotMatch" => {
                write!(f, "the secret key doesn't go with that access key ID")
            }
            "NoSuchBucket" => write!(f, "there's no bucket with that name"),
            "AccessDenied" => write!(f, "that access key isn't allowed to upload to this folder"),
            "RequestTimeTooSkewed" => write!(f, "this Mac's clock is wrong, so Amazon refused"),
            "" => write!(f, "Amazon S3 answered with an error ({status})"),
            _ if message.is_empty() => write!(f, "Amazon S3 refused: {code}"),
            _ => write!(f, "Amazon S3 refused: {message} ({code})"),
        }
    }
}

impl std::error::Error for S3Error {}

/// How an upload is going, shared with whoever is watching it.
#[derive(Default)]
pub struct Going {
    pub sent: AtomicU64,
    pub cancelled: AtomicBool,
    /// The connection is gone, and a part is waiting to be sent again.
    pub waiting: AtomicBool,
}

impl Going {
    fn stop(&self) -> Result<(), S3Error> {
        match self.cancelled.load(Ordering::SeqCst) {
            true => Err(S3Error::Cancelled),
            false => Ok(()),
        }
    }

    /// Sleeps, unless it's cancelled first.
    fn wait(&self, how_long: Duration) -> Result<(), S3Error> {
        let since = Instant::now();
        while since.elapsed() < how_long {
            self.stop()?;
            std::thread::sleep(Duration::from_millis(50).min(how_long));
        }
        self.stop()
    }
}

/// A part's bytes on their way out, counted as they go and cut short by a cancel.
struct Sending {
    part: Arc<Vec<u8>>,
    at: usize,
    going: Arc<Going>,
}

impl Read for Sending {
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        if self.going.cancelled.load(Ordering::SeqCst) {
            return Err(io::Error::other("cancelled"));
        }
        // In small steps, or the count would jump a buffer at a time.
        let n = buf.len().min(64 << 10).min(self.part.len() - self.at);
        buf[..n].copy_from_slice(&self.part[self.at..self.at + n]);
        self.at += n;
        self.going.sent.fetch_add(n as u64, Ordering::SeqCst);
        Ok(n)
    }
}

enum Payload {
    Text(String),
    Part(Arc<Vec<u8>>, Arc<Going>),
}

/// A file in the bucket.
#[derive(Clone, Debug, PartialEq)]
pub struct Object {
    pub size: u64,
    /// Milliseconds since 1970.
    pub modified: Option<u64>,
}

pub struct Client {
    http: reqwest::blocking::Client,
    /// The scheme and host, and the bucket when it can't be part of the host.
    base: String,
    region: String,
    keys: Keys,
    retry: Duration,
}

/// Where a bucket answers. One with a dot in its name isn't covered by Amazon's certificate as
/// part of the host, so it goes in the path.
pub fn bucket_url(bucket: &str, region: &str) -> String {
    match bucket.contains('.') {
        true => format!("https://s3.{region}.amazonaws.com/{bucket}"),
        false => format!("https://{bucket}.s3.{region}.amazonaws.com"),
    }
}

/// A key as it goes in a URL, encoded the way the signature needs: everything but letters,
/// digits and `-._~`, with the slashes left alone.
pub fn encode_key(key: &str) -> String {
    let parts: Vec<String> = key.split('/').map(encode).collect();
    parts.join("/")
}

fn encode(s: &str) -> String {
    let mut out = String::new();
    for b in s.bytes() {
        match b.is_ascii_alphanumeric() || b"-._~".contains(&b) {
            true => out.push(b as char),
            false => out.push_str(&format!("%{b:02X}")),
        }
    }
    out
}

pub(crate) fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}

fn hmac(key: &[u8], text: &str) -> Vec<u8> {
    let mut mac = Hmac::<Sha256>::new_from_slice(key).expect("any length of key");
    mac.update(text.as_bytes());
    mac.finalize().into_bytes().to_vec()
}

/// The `Authorization` header. `query` is encoded and sorted; `headers` are every one that's
/// signed, with lowercase names, in order.
#[allow(clippy::too_many_arguments)] // the parts of a request, each its own thing
fn authorization(
    keys: &Keys,
    region: &str,
    method: &str,
    path: &str,
    query: &str,
    headers: &[(String, String)],
    body_hash: &str,
    at: &str,
) -> String {
    let listed: String = headers
        .iter()
        .map(|(n, v)| format!("{n}:{}\n", v.trim()))
        .collect();
    let names: Vec<&str> = headers.iter().map(|(n, _)| n.as_str()).collect();
    let names = names.join(";");
    let request = format!("{method}\n{path}\n{query}\n{listed}\n{names}\n{body_hash}");
    let day = &at[..8];
    let scope = format!("{day}/{region}/s3/aws4_request");
    let to_sign = format!(
        "AWS4-HMAC-SHA256\n{at}\n{scope}\n{}",
        hex(&Sha256::digest(request.as_bytes()))
    );
    let mut key = format!("AWS4{}", keys.secret).into_bytes();
    for step in [day, region, "s3", "aws4_request"] {
        key = hmac(&key, step);
    }
    format!(
        "AWS4-HMAC-SHA256 Credential={}/{scope},SignedHeaders={names},Signature={}",
        keys.id,
        hex(&hmac(&key, &to_sign))
    )
}

/// One element's text in S3's XML, which is flat enough not to need a parser.
fn element(xml: &str, name: &str) -> Option<String> {
    static ANY: LazyLock<Regex> =
        LazyLock::new(|| Regex::new(r"<([A-Za-z]+)>([^<]*)</([A-Za-z]+)>").unwrap());
    let found = ANY.captures_iter(xml).find(|c| &c[1] == name)?;
    let text = found[2]
        .replace("&quot;", "\"")
        .replace("&lt;", "<")
        .replace("&gt;", ">")
        .replace("&amp;", "&");
    Some(text)
}

fn refusal(status: u16, bucket_region: Option<String>, body: &str, asked: &str) -> S3Error {
    let code = element(body, "Code").unwrap_or_default();
    let region = element(body, "Region").or(bucket_region);
    if status == 412 || code == "PreconditionFailed" {
        return S3Error::AlreadyThere;
    }
    S3Error::Refused {
        status,
        code,
        message: element(body, "Message").unwrap_or_default(),
        region: region.filter(|r| r != asked),
    }
}

impl Client {
    /// `base` is [`bucket_url`], or a stand-in for it in a test.
    pub fn new(base: &str, region: &str, keys: Keys) -> Result<Client, S3Error> {
        let http = reqwest::blocking::Client::builder()
            .timeout(TIMEOUT)
            .connect_timeout(Duration::from_secs(15))
            .tcp_keepalive(Duration::from_secs(15))
            // A signature is only good for the address it was made for.
            .redirect(reqwest::redirect::Policy::none())
            .build()
            .map_err(|e| S3Error::Unreachable(e.to_string()))?;
        Ok(Client {
            http,
            base: base.trim_end_matches('/').to_string(),
            region: region.to_string(),
            keys,
            retry: Duration::from_secs(1),
        })
    }

    /// Waits this long before the first retry instead of a second.
    pub fn retrying_after(mut self, first: Duration) -> Client {
        self.retry = first;
        self
    }

    fn send(
        &self,
        method: Method,
        key: &str,
        query: &[(&str, &str)],
        extra: &[(&str, &str)],
        payload: Payload,
    ) -> Result<Response, S3Error> {
        let mut query: Vec<String> = query
            .iter()
            .map(|(n, v)| format!("{}={}", encode(n), encode(v)))
            .collect();
        query.sort();
        let query = query.join("&");
        let mut url = format!("{}/{}", self.base, encode_key(key));
        if !query.is_empty() {
            url = format!("{url}?{query}");
        }
        let url = Url::parse(&url).map_err(|e| S3Error::Unreachable(e.to_string()))?;
        let host = match url.port() {
            Some(port) => format!("{}:{port}", url.host_str().unwrap_or_default()),
            None => url.host_str().unwrap_or_default().to_string(),
        };
        let hash = hex(&match &payload {
            Payload::Text(t) => Sha256::digest(t.as_bytes()),
            Payload::Part(p, _) => Sha256::digest(p.as_slice()),
        });
        let at = Utc::now().format("%Y%m%dT%H%M%SZ").to_string();
        let mut headers: Vec<(String, String)> = extra
            .iter()
            .map(|(n, v)| (n.to_string(), v.to_string()))
            .collect();
        headers.push(("host".into(), host));
        headers.push(("x-amz-content-sha256".into(), hash.clone()));
        headers.push(("x-amz-date".into(), at.clone()));
        headers.sort();
        let signed = authorization(
            &self.keys,
            &self.region,
            method.as_str(),
            url.path(),
            &query,
            &headers,
            &hash,
            &at,
        );
        let head = method == Method::HEAD;
        let mut request = self.http.request(method, url);
        for (name, value) in headers.iter().filter(|(n, _)| n != "host") {
            request = request.header(name, value);
        }
        request = request.header("authorization", signed);
        request = match payload {
            Payload::Text(t) if t.is_empty() && head => request,
            Payload::Text(t) => request.body(t),
            Payload::Part(part, going) => {
                let len = part.len() as u64;
                let body = Sending { part, at: 0, going };
                request.timeout(PART_TIMEOUT).body(Body::sized(body, len))
            }
        };
        // Without its URL, which an upload's ID is in.
        let answer = request
            .send()
            .map_err(|e| S3Error::Unreachable(e.without_url().to_string()))?;
        if answer.status().is_success() {
            return Ok(answer);
        }
        let status = answer.status().as_u16();
        let region = answer
            .headers()
            .get("x-amz-bucket-region")
            .and_then(|v| v.to_str().ok())
            .map(str::to_string);
        let body = answer.text().unwrap_or_default();
        Err(refusal(status, region, &body, &self.region))
    }

    /// What's in the bucket under `key`. A key that isn't allowed to list the bucket is told
    /// "forbidden" about a file that isn't there, so that refusal means it can't say.
    pub fn look(&self, key: &str) -> Result<Option<Object>, S3Error> {
        let nothing = Payload::Text(String::new());
        match self.send(Method::HEAD, key, &[], &[], nothing) {
            Ok(answer) => Ok(Some(object(&answer))),
            Err(S3Error::Refused {
                status: 404,
                region: None,
                ..
            }) => Ok(None),
            Err(e) => Err(e),
        }
    }

    /// Starts an upload, readable by anyone with its address if the bucket lets each file say
    /// so. One that doesn't has a rule for all of them, and refuses to be told.
    fn begin(&self, key: &str) -> Result<String, S3Error> {
        let start = |public: bool| {
            let mut headers = vec![("content-type", "audio/mpeg")];
            if public {
                headers.push(("x-amz-acl", "public-read"));
            }
            let nothing = Payload::Text(String::new());
            self.send(Method::POST, key, &[("uploads", "")], &headers, nothing)
        };
        let answer = match start(true) {
            Err(e) if ["AccessControlListNotSupported", "AccessDenied"].contains(&e.code()) => {
                start(false)?
            }
            other => other?,
        };
        let body = answer
            .text()
            .map_err(|e| S3Error::Unreachable(e.without_url().to_string()))?;
        element(&body, "UploadId")
            .ok_or_else(|| S3Error::Unreachable("no upload ID in the answer".into()))
    }

    /// Throws away an upload that didn't finish, whose parts are otherwise kept, and charged
    /// for, out of sight.
    pub fn abandon(&self, key: &str, upload: &str) -> Result<(), S3Error> {
        let nothing = Payload::Text(String::new());
        self.send(Method::DELETE, key, &[("uploadId", upload)], &[], nothing)
            .map(|_| ())
    }

    /// Whether these keys can upload there: begins an upload and drops it, which leaves nothing
    /// in the bucket.
    pub fn test(&self, key: &str) -> Result<(), S3Error> {
        let upload = self.begin(key)?;
        if let Err(e) = self.abandon(key, &upload) {
            log::warn!("can't drop the test upload: {e}");
        }
        Ok(())
    }

    /// Uploads a file. With `replace` off, S3 itself refuses if the name is taken by the time
    /// it finishes. `began` hears the upload's ID, and `None` once there's nothing to clean up.
    pub fn upload(
        &self,
        key: &str,
        path: &Path,
        replace: bool,
        going: &Arc<Going>,
        began: &mut dyn FnMut(Option<&str>),
    ) -> Result<(), S3Error> {
        let unreadable = |e: io::Error| S3Error::File(format!("can't read the MP3: {e}"));
        let mut file = File::open(path).map_err(unreadable)?;
        let before = file.metadata().map_err(unreadable)?;
        going.stop()?;
        let upload = self.begin(key)?;
        began(Some(&upload));
        let sent = self
            .send_parts(key, &upload, &mut file, before.len(), going)
            .and_then(|tags| {
                // Details written into it halfway would leave a file that's half of each.
                let after = path.metadata().map_err(unreadable)?;
                if (after.len(), after.modified().ok()) != (before.len(), before.modified().ok()) {
                    let why = "the MP3 changed while it was uploading. Upload it again";
                    return Err(S3Error::File(why.into()));
                }
                self.finish(key, &upload, &tags, before.len(), replace, going)
            });
        match &sent {
            Ok(()) => began(None),
            Err(_) => match self.abandon(key, &upload) {
                Ok(()) => began(None),
                // Kept, for the next upload to clean up.
                Err(e) => log::warn!("can't drop the unfinished upload: {e}"),
            },
        }
        sent
    }

    fn send_parts(
        &self,
        key: &str,
        upload: &str,
        file: &mut File,
        size: u64,
        going: &Arc<Going>,
    ) -> Result<Vec<String>, S3Error> {
        let mut tags = Vec::new();
        let mut done = 0;
        while done < size || tags.is_empty() {
            let mut part = Vec::with_capacity(PART);
            file.take(PART as u64)
                .read_to_end(&mut part)
                .map_err(|e| S3Error::File(format!("can't read the MP3: {e}")))?;
            if part.is_empty() && !tags.is_empty() {
                return Err(S3Error::File("the MP3 is shorter than it was".into()));
            }
            let part = Arc::new(part);
            let number = (tags.len() + 1).to_string();
            let answer = self.persist(going, || {
                going.sent.store(done, Ordering::SeqCst);
                let query = [("partNumber", number.as_str()), ("uploadId", upload)];
                let body = Payload::Part(part.clone(), going.clone());
                self.send(Method::PUT, key, &query, &[], body)
            })?;
            let tag = answer.headers().get("etag").and_then(|v| v.to_str().ok());
            let tag = tag.ok_or_else(|| S3Error::Unreachable("no ETag for a part".into()))?;
            tags.push(tag.to_string());
            done += part.len() as u64;
        }
        Ok(tags)
    }

    fn finish(
        &self,
        key: &str,
        upload: &str,
        tags: &[String],
        size: u64,
        replace: bool,
        going: &Arc<Going>,
    ) -> Result<(), S3Error> {
        let parts: String = tags
            .iter()
            .enumerate()
            .map(|(i, tag)| {
                let tag = tag.replace('"', "&quot;");
                format!(
                    "<Part><PartNumber>{}</PartNumber><ETag>{tag}</ETag></Part>",
                    i + 1
                )
            })
            .collect();
        let body = format!("<CompleteMultipartUpload>{parts}</CompleteMultipartUpload>");
        let headers: &[(&str, &str)] = match replace {
            true => &[],
            false => &[("if-none-match", "*")],
        };
        let mut unanswered = false;
        let finished = self.persist(going, || {
            let text = Payload::Text(body.clone());
            let answer = self
                .send(Method::POST, key, &[("uploadId", upload)], headers, text)
                .and_then(|a| {
                    a.text()
                        .map_err(|e| S3Error::Unreachable(e.without_url().to_string()))
                });
            match answer {
                // It can fail after it has said 200.
                Ok(said) if said.contains("<Error>") => {
                    Err(refusal(500, None, &said, &self.region))
                }
                Err(e @ S3Error::Unreachable(_)) => {
                    unanswered = true;
                    Err(e)
                }
                other => other.map(|_| ()),
            }
        });
        match finished {
            // The try whose answer was lost may be the one that worked.
            Err(ref e)
                if unanswered
                    && (*e == S3Error::AlreadyThere || e.code() == "NoSuchUpload")
                    && matches!(self.look(key), Ok(Some(o)) if o.size == size) =>
            {
                Ok(())
            }
            other => other,
        }
    }

    /// Does something until it works: for as long as the connection is gone, and a few times
    /// when S3 is the trouble.
    fn persist<T>(
        &self,
        going: &Arc<Going>,
        mut attempt: impl FnMut() -> Result<T, S3Error>,
    ) -> Result<T, S3Error> {
        let mut wait = self.retry;
        let mut refused = 0;
        loop {
            going.stop()?;
            let e = match attempt() {
                Ok(done) => {
                    going.waiting.store(false, Ordering::SeqCst);
                    return Ok(done);
                }
                Err(e) => e,
            };
            going.stop()?;
            match &e {
                S3Error::Unreachable(why) => {
                    log::warn!("uploading: {why}");
                    going.waiting.store(true, Ordering::SeqCst);
                }
                e if e.passing() && refused + 1 < TRIES => refused += 1,
                _ => return Err(e),
            }
            going.wait(wait)?;
            wait = (wait * 2).min(self.retry * 15);
        }
    }

    /// Whether anyone can download it: asked without the keys, at its public address.
    pub fn public(&self, address: &str) -> Result<Option<Object>, S3Error> {
        let answer = self
            .http
            .head(address)
            .send()
            .map_err(|e| S3Error::Unreachable(e.to_string()))?;
        Ok(answer.status().is_success().then(|| object(&answer)))
    }
}

fn object(answer: &Response) -> Object {
    // Not `content_length()`, which is the body's: none, for a HEAD.
    let header = |name| answer.headers().get(name).and_then(|v| v.to_str().ok());
    Object {
        size: header("content-length")
            .and_then(|v| v.parse().ok())
            .unwrap_or(0),
        modified: header("last-modified")
            .and_then(|v| DateTime::parse_from_rfc2822(v).ok())
            .and_then(|t| u64::try_from(t.timestamp_millis()).ok()),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn sign(method: &str, path: &str, query: &str, extra: &[(&str, &str)], body: &str) -> String {
        // Amazon's published examples: "Signature Calculations for the Authorization Header".
        let keys = Keys {
            id: "AKIAIOSFODNN7EXAMPLE".into(),
            secret: "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY".into(),
        };
        let hash = hex(&Sha256::digest(body.as_bytes()));
        let mut headers: Vec<(String, String)> = extra
            .iter()
            .chain(&[
                ("host", "examplebucket.s3.amazonaws.com"),
                ("x-amz-content-sha256", hash.as_str()),
                ("x-amz-date", "20130524T000000Z"),
            ])
            .map(|(n, v)| (n.to_string(), v.to_string()))
            .collect();
        headers.sort();
        let at = "20130524T000000Z";
        let all = authorization(&keys, "us-east-1", method, path, query, &headers, &hash, at);
        all.rsplit('=').next().unwrap().to_string()
    }

    #[test]
    fn signatures_are_the_ones_amazon_publishes() {
        assert_eq!(
            sign("GET", "/test.txt", "", &[("range", "bytes=0-9")], ""),
            "f0e8bdb87c964420e857bd35b5d6ed310bd44f0170aba48dd91039c6036bdb41"
        );
        assert_eq!(
            sign("GET", "/", "lifecycle=", &[], ""),
            "fea454ca298b7da1c68078a5d1bdbfbbe0d65c699e0f91ac7a200a0136783543"
        );
        assert_eq!(
            sign(
                "PUT",
                &format!("/{}", encode_key("test$file.text")),
                "",
                &[
                    ("date", "Fri, 24 May 2013 00:00:00 GMT"),
                    ("x-amz-storage-class", "REDUCED_REDUNDANCY"),
                ],
                "Welcome to Amazon S3."
            ),
            "98ad721746da40c64f1a55b78f14c238d841ea1380cd77a1b5971af0ece108bd"
        );
    }

    #[test]
    fn a_key_is_encoded_but_its_folders_are_kept() {
        assert_eq!(encode_key("a b/2026+é.mp3"), "a%20b/2026%2B%C3%A9.mp3");
        assert_eq!(
            bucket_url("mine", "us-west-2"),
            "https://mine.s3.us-west-2.amazonaws.com"
        );
        assert_eq!(
            bucket_url("my.sets", "eu-west-1"),
            "https://s3.eu-west-1.amazonaws.com/my.sets"
        );
    }

    #[test]
    fn refusals_are_said_in_words() {
        let said = |xml: &str| refusal(403, None, xml, "us-west-2").to_string();
        assert_eq!(
            said("<Error><Code>SignatureDoesNotMatch</Code><Message>x</Message></Error>"),
            "the secret key doesn't go with that access key ID"
        );
        assert_eq!(
            said(
                "<Error><Code>AuthorizationHeaderMalformed</Code><Region>us-east-1</Region></Error>"
            ),
            "that bucket is in another region: us-east-1"
        );
        assert_eq!(said(""), "Amazon S3 answered with an error (403)");
        let unreachable = S3Error::Unreachable("tcp".into()).to_string();
        assert_eq!(unreachable, "can't reach Amazon S3");
    }
}
