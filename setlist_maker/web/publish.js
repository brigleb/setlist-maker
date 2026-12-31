// Publish (Hindsight only): the set's finished MP3 to the user's folder on
// Amazon S3 (crates/editor/src/publish.rs), and the settings that say where.
//
// It runs in the background as an export does: the sheet and the toolbar follow
// /api/publish/job, and closing the sheet leaves it running. The server never
// replaces a file unless the box that says so is ticked, whatever this shows.

import { S } from "./state.js";
import { el, icon, toast } from "./dom.js";
import { ask, keepFocus, sheet } from "./dialog.js";
import { begin } from "./activity.js";
import { post as send } from "./app.js";
import { exporting, openExport } from "./export.js";
import { refresh } from "./home.js";
import { settle } from "./main.js";

const $ = id => document.getElementById(id);
const dlg = sheet($("publish-dialog"));
const form = $("pub-form"), progress = $("pub-progress"), done = $("pub-done");
const nameEl = $("pub-name"), goBtn = $("pub-go"), replaceEl = $("pub-replace"), state = $("pub-state");

let info = null;       // what /api/publish says about the open set
let named = null;      // what it says about the name typed; null while asking
let starting = false;
let poll = null, chip = null;
export let publishing = false;

const post = (path, body) => send(path, body).catch(() => ({ ok: false, error: "the editor did not answer" }));
const get = path => fetch(path).then(r => r.json()).catch(() => ({ ok: false, error: "the editor did not answer" }));
const megabytes = bytes => (bytes < 9.95e6 ? (bytes / 1e6).toFixed(1) : Math.round(bytes / 1e6)) + " MB";
// HH:MM:SS, which is also how a podcast feed says it.
const clock = seconds => {
  const s = Math.round(seconds || 0);
  return s ? [s / 3600, s / 60 % 60, s % 60].map(n => String(Math.floor(n)).padStart(2, "0")).join(":") : "";
};
const day = at => new Date(at).toLocaleDateString(undefined, { month: "short", day: "numeric", year: "numeric" });
const say = (node, text, kind) => { node.textContent = text; node.classList.toggle("bad", kind === "bad"); node.classList.toggle("good", kind === "good"); };

function show(pane) {
  form.hidden = pane !== form;
  progress.hidden = pane !== progress;
  done.hidden = pane !== done;
}

export async function openPublish() {
  if (!S.app || S.liveMode || dlg.open) return;
  if (publishing) { show(progress); dlg.showModal(); return; }
  if (exporting) { toast("The MP3 is still being made. Publish it when that's done."); return; }
  // The checks compare the MP3 with the set as saved.
  if (!(await settle())) return;
  const j = await get("/api/publish");
  if (!j.ok) { toast("Can't publish: " + j.error, { kind: "error" }); return; }
  info = j;
  if (j.published) { showPublished(j.published); dlg.showModal(); $("pub-close").focus(); return; }
  openForm();
}

// The upload itself: straight away the first time, and from Upload again… after that.
async function openForm() {
  const j = info;
  if (!j.file) {
    dlg.close();
    const go = await ask({
      title: "This set has no MP3 yet",
      body: "Export makes the finished MP3, with its cover, details and chapters. Then it can be published.",
      buttons: [{ label: "Cancel", value: null }, { label: "Export…", value: "go", primary: true }],
    });
    if (go) openExport();
    return;
  }
  if (!j.to) { dlg.close(); openPublishSettings(openPublish); return; }
  nameEl.value = info.file.name;
  replaceEl.checked = false;
  $("pub-checks").replaceChildren(...info.file.checks.map(c => {
    const li = el("li", c.good ? "" : "bad");
    li.append(icon(c.good ? "check-circle" : "alert"), el("span", null, c.says));
    return li;
  }));
  $("pub-export").hidden = info.file.checks.every(c => c.good);
  $("pub-was").hidden = !info.published;
  if (info.published) $("pub-was").textContent = "Published on " + day(info.published.at) + " as " + info.published.name;
  $("pub-to").textContent = [info.to.bucket, ...info.to.folder.split("/")].filter(Boolean).join(" / ");
  $("pub-size").textContent = [megabytes(info.file.size), clock(info.file.seconds)].filter(Boolean).join(", ");
  show(form);
  checkName();
  if (!dlg.open) dlg.showModal();
  nameEl.focus();
}

// What was published, with each thing a website's form asks for ready to copy.
function showPublished(was) {
  $("pub-made").textContent = was.name + " is published";
  $("pub-when").textContent = was.at ? "Uploaded " + day(was.at) : "";
  $("pub-made-at").textContent = was.address;
  $("pub-bytes").textContent = was.size;
  $("pub-mb").textContent = "(" + megabytes(was.size) + ")";
  $("pub-length").textContent = clock(was.seconds) || "Not known";
  $("pub-copy-length").hidden = !clock(was.seconds);
  $("pub-private").hidden = true;
  const file = was.at && info && info.file;
  const stale = !file ? "" : file.newer ? "The MP3 on this Mac is newer than the one that's published."
    : file.checks.some(c => c.changed) ? "The tracklist has changed since this was published." : "";
  $("pub-stale").textContent = stale;
  $("pub-stale").hidden = !stale;
  $("pub-again").hidden = !was.at;
  show(done);
}

function sync() {
  const there = named && named.already;
  $("pub-address").textContent = (named && named.address) || "";
  $("pub-already").hidden = !there;
  if (there) $("pub-already-label").textContent = "Replace the one that's already there (" + megabytes(there.size) + (there.modified ? ", " + day(there.modified) : "") + ")";
  if (!named) say(state, "Looking in the folder…");
  else if (!named.ok) say(state, named.error, "bad");
  else if (named.unsure) say(state, "Couldn't check for a file with this name: " + named.unsure + ". If there is one, it won't be replaced.", "bad");
  else say(state, there ? "" : "Nothing there has this name.");
  goBtn.disabled = starting || !named || !named.ok || (!!there && !replaceEl.checked);
}

let nameTimer = null, nameSeq = 0;
async function checkName() {
  const seq = ++nameSeq;
  named = null;
  sync();
  const j = await get("/api/publish?name=" + encodeURIComponent(nameEl.value));
  if (seq !== nameSeq) return;
  named = j;
  sync();
  keepFocus(dlg, goBtn);
}
nameEl.addEventListener("input", () => {
  replaceEl.checked = false;  // that was for the other name
  nameSeq++;                  // and so is an answer still on its way
  named = null;
  sync();
  clearTimeout(nameTimer);
  nameTimer = setTimeout(checkName, 300);
});
replaceEl.addEventListener("change", sync);

form.addEventListener("submit", async e => {
  e.preventDefault();
  if (goBtn.disabled) return;
  starting = true;
  sync();
  const j = await post("/api/publish", { name: nameEl.value, replace: replaceEl.checked });
  starting = false;
  sync();
  if (!j.ok) { toast("Can't publish: " + j.error, { kind: "error" }); return; }
  publishing = true;
  chip = begin("publish", "Uploading…");
  paint({ name: "", size: 1, sent: 0 });
  poll = setInterval(tick, 400);
  show(progress);
  keepFocus(dlg, $("pub-hide"));
});

// ---- while it runs ----

// Time left, from how fast the last half a minute went.
let seen = [];
function left(job) {
  const now = Date.now();
  if (seen.length && job.sent < seen[seen.length - 1].sent) seen = [];  // a part starting over
  seen.push({ at: now, sent: job.sent });
  while (now - seen[0].at > 30000) seen.shift();
  const time = (now - seen[0].at) / 1000, moved = job.sent - seen[0].sent;
  if (time < 5 || !moved) return "";
  const s = (job.size - job.sent) / (moved / time);
  return s < 60 ? ", less than a minute left" : ", about " + Math.round(s / 60) + " min left";
}

function paint(job) {
  const all = job.sent >= job.size;
  const pct = Math.floor(job.sent / job.size * 100) + "%";
  if (all) $("pub-bar").removeAttribute("value"); else $("pub-bar").value = job.sent / job.size;
  $("pub-stage").textContent = job.waiting ? "Waiting for the connection…"
    : all ? "Finishing…" : "Uploading " + pct + " of " + megabytes(job.size) + left(job);
  chip.set(job.waiting ? "Upload waiting for the connection" : "Uploading " + (job.name || "the MP3") + " · " + pct);
}

let asking = false;
async function tick() {
  if (asking) return;
  asking = true;
  const job = await fetch("/api/publish/job").then(r => r.json()).catch(() => null);
  asking = false;
  if (!job || !publishing) return;
  if (job.state === "running") { paint(job); return; }
  clearInterval(poll);
  seen = [];
  publishing = false;
  chip.end();
  $("pub-stop").disabled = false;
  if (S.atHome) refresh();
  if (job.state !== "done") {
    if (job.state === "failed") toast("Upload failed: " + job.error, { kind: "error" });
    else toast("Upload cancelled");
    if (dlg.open) { show(form); checkName(); keepFocus(dlg, nameEl); }
    return;
  }
  // Asked, not assumed: another set may have been opened while it uploaded.
  get("/api/publish").then(j => { S.published = !!j.published; syncPublish(); });
  const shut = job.public === true ? "" : job.public === false
    ? "It's uploaded, but that address doesn't open for everyone. The bucket's own permissions decide that."
    : "It's uploaded, but Hindsight couldn't check that its address opens.";
  if (!dlg.open) { toast(shut || "Published " + job.name, shut ? { kind: "error" } : undefined); return; }
  showPublished(job);
  $("pub-private").textContent = shut;
  $("pub-private").hidden = !shut;
  $("pub-copy").focus();
}

$("pub-stop").onclick = () => { $("pub-stop").disabled = true; post("/api/publish/cancel"); };
for (const [button, from, what] of [["pub-copy", "pub-made-at", "Address"], ["pub-copy-size", "pub-bytes", "File size"], ["pub-copy-length", "pub-length", "Duration"]]) {
  $(button).onclick = async () => {
    if (await copyText($(from).textContent)) { toast(what + " copied"); return; }
    getSelection().selectAllChildren($(from));
    toast("Press ⌘C to copy it");
  };
}
$("pub-again").onclick = () => openForm();

// The toolbar's button says which it is: something to do, or something to look up.
export function syncPublish() {
  $("publish").textContent = S.published ? "Published…" : "Publish…";
  $("publish").title = S.published ? "The published MP3's address, size and duration, and uploading it again" : "Upload the finished MP3 to your Amazon S3 folder";
}

// ---- the set as Markdown, for the user's website (crates/editor/src/page.rs) ----

const copyText = text => post("/api/copy", text === undefined ? {} : { text }).then(j => j.ok, () => false);
export async function copyForWebsite() {
  if (!(await settle())) return;
  const ok = await copyText();
  toast(ok ? "Description and tracks copied" : "Couldn't copy the set", ok ? undefined : { kind: "error" });
}
export async function saveMarkdown() {
  if (!(await settle())) return;
  const j = await post("/api/markdown/save").catch(() => ({ ok: false, error: "Hindsight did not answer" }));
  if (!j.ok) toast(j.error[0].toUpperCase() + j.error.slice(1), { kind: "error" });
  else if (j.saved) toast("Saved " + j.saved);
}
$("copy-page").onclick = $("pub-copy-page").onclick = copyForWebsite;
$("save-page").onclick = saveMarkdown;
$("pub-export").onclick = () => { dlg.close(); openExport(); };
$("pub-settings").onclick = () => { dlg.close(); openPublishSettings(openPublish); };
$("publish").onclick = () => openPublish();
$("ex-publish").onclick = () => { $("export-dialog").close(); openPublish(); };

// ---- the settings ----
const setDlg = sheet($("pubset-dialog"));
const FIELDS = { bucket: "ps-bucket", region: "ps-region", folder: "ps-folder", address: "ps-address", key_id: "ps-key" };
const secretEl = $("ps-secret"), setState = $("ps-state");
let savedKey = "";     // the access key ID whose secret is kept
let after = null;      // what to go on to once they're saved

export async function openPublishSettings(then) {
  if (!S.app || setDlg.open) return;
  const j = await get("/api/publish/settings");
  if (!j.ok) { toast(j.error, { kind: "error" }); return; }
  after = then || null;
  const s = j.settings || {};
  for (const [name, id] of Object.entries(FIELDS)) $(id).value = s[name] || "";
  $("ps-from").value = secretEl.value = "";
  savedKey = s.key_id || "";
  syncSecret();
  say(setState, "");
  setDlg.showModal();
  $(savedKey ? "ps-folder" : "ps-from").focus();
}

const syncSecret = () => { secretEl.placeholder = savedKey && $("ps-key").value.trim() === savedKey ? "Kept in the Keychain" : ""; };
const typed = () => ({ ...Object.fromEntries(Object.entries(FIELDS).map(([name, id]) => [name, $(id).value])), secret: secretEl.value });

$("ps-form").addEventListener("input", e => {
  if (e.target.id !== "ps-from") say(setState, "");
  syncSecret();
});
$("ps-from").addEventListener("input", async () => {
  const from = $("ps-from").value;
  if (!from.trim()) { say(setState, ""); return; }
  const j = await get("/api/publish/settings?from=" + encodeURIComponent(from));
  if ($("ps-from").value !== from) return;
  if (!j.settings) { say(setState, "That isn't the address of a file on Amazon S3", "bad"); return; }
  for (const name of ["bucket", "region", "folder"]) $(FIELDS[name]).value = j.settings[name];
  say(setState, "");
});

// Runs one of the two buttons, with both off meanwhile.
async function during(path, words) {
  $("ps-test").disabled = $("ps-save").disabled = true;
  say(setState, words);
  const j = await post(path, typed());
  $("ps-test").disabled = $("ps-save").disabled = false;
  if (j.region) $("ps-region").value = j.region;
  if (!j.ok) say(setState, j.error[0].toUpperCase() + j.error.slice(1) + (j.region ? ". That's filled in now: try again" : ""), "bad");
  return j.ok;
}
$("ps-test").onclick = async () => {
  if (await during("/api/publish/test", "Asking Amazon…")) say(setState, "It works: this key can upload to this folder", "good");
  keepFocus(setDlg, $("ps-test"));
};
$("ps-form").addEventListener("submit", async e => {
  e.preventDefault();
  if ($("ps-save").disabled) return;
  if (!(await during("/api/publish/settings", "Saving…"))) { keepFocus(setDlg, $("ps-save")); return; }
  const next = after;
  setDlg.close();
  if (next) next(); else toast("Publishing settings saved");
});
setDlg.addEventListener("close", () => { secretEl.value = ""; after = null; });
