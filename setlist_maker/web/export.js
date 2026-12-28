// Export (Hindsight only): the sheet that turns a set into its finished MP3.
//
// - A WAV, AIFF or FLAC set becomes a new MP3 beside it, encoded with FLAME;
//   the recording is only read. It runs in the background: the sheet and the
//   toolbar follow /api/export/job, and closing the sheet leaves it running.
// - A set that is an MP3 only gets its tags and chapters written, as Embed
//   does, so it's never compressed twice. With the recording it came from
//   beside it, the sheet offers a new MP3 from that too.
//
// The sheet's title, artist, date and description are the Set tab's own
// fields: typing in one types in the other, so there's one value, saved by
// Save, and an export saves first.

import { S } from "./state.js";
import { audio, autosizeSummary, el, epArtist, epDate, epTitle, summaryEl, toast } from "./dom.js";
import { keepFocus, sheet } from "./dialog.js";
import { begin } from "./activity.js";
import { dropZone, embedChapters, epFile, reloadAudio, uploadCover } from "./artwork.js";
import { save } from "./main.js";

const $ = id => document.getElementById(id);
const dlg = sheet($("export-dialog"));
const form = $("ex-form"), progress = $("ex-progress"), done = $("ex-done");
const nameEl = $("ex-name"), rateEl = $("ex-rate"), goBtn = $("ex-go"), replaceEl = $("ex-replace");

let info = null;      // what /api/export says about the open set
let already = null;   // the file already there under the name typed, or null
let nameError = "";
let starting = false;
let poll = null, chip = null;
export let exporting = false;

const post = (path, body) => fetch(path, { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify(body || {}) })
  .then(r => r.json().catch(() => ({ ok: false, error: "HTTP " + r.status })))
  .catch(() => ({ ok: false, error: "the editor did not answer" }));

const megabytes = bytes => (bytes < 9.95e6 ? (bytes / 1e6).toFixed(1) : Math.round(bytes / 1e6)) + " MB";

// The fields the sheet shares with the Set tab.
const SHARED = [["ex-title", epTitle], ["ex-artist", epArtist], ["ex-date", epDate], ["ex-summary", summaryEl]];
for (const [id, theirs] of SHARED) {
  $(id).addEventListener("input", () => {
    theirs.value = $(id).value;
    theirs.dispatchEvent(new Event("input", { bubbles: true }));  // unsaved, as typing there is
  });
}
const fill = () => SHARED.forEach(([id, theirs]) => { $(id).value = theirs.value; });

const makingNew = () => !!info && !!info.from && (!info.tags || $("ex-new").checked);

function show(pane) {
  form.hidden = pane !== form;
  progress.hidden = pane !== progress;
  done.hidden = pane !== done;
}

export async function openExport() {
  if (!S.app || S.liveMode || dlg.open) return;
  if (exporting) { show(progress); dlg.showModal(); return; }
  const j = await fetch("/api/export").then(r => r.json()).catch(() => ({}));
  if (!j.ok) { toast("Can't export: " + (j.error || "the editor did not answer"), { kind: "error" }); return; }
  if (!j.tags && !j.from) { toast("Can't export: the recording won't open", { kind: "error" }); return; }
  info = j;
  already = null;
  nameError = "";
  fill();
  nameEl.value = info.name;
  replaceEl.checked = false;
  rateEl.replaceChildren(...info.bitrates.map(k => {
    const o = el("option", null, k + " kbps");
    o.value = k;
    o.selected = k === info.bitrate;
    return o;
  }));
  $("ex-choice").hidden = !(info.tags && info.from);
  $("ex-tags").checked = !!info.tags;
  $("ex-new").checked = !info.tags;
  if (info.from) $("ex-new-label").textContent = "Make a new MP3 from " + info.from.name;
  if (info.tags) $("ex-tags-label").textContent = "Write the details and chapters into " + info.tags;
  const kept = S.tracks.filter(t => !t.rejected);
  const unnamed = kept.filter(t => !t.artist && !t.title).length;
  $("ex-chapters").textContent = kept.length + (kept.length === 1 ? " chapter" : " chapters")
    + (unnamed ? ", " + unnamed + " of them unidentified" : "");
  show(form);
  sync();
  dlg.showModal();
  $("ex-title").focus();
  if (info.from) checkName();
}

function sync() {
  const fresh = makingNew();
  $("ex-file").hidden = !fresh;
  $("ex-lossy").hidden = !(fresh && !info.from.lossless);
  if (fresh) $("ex-size").textContent = "About " + megabytes(info.from.seconds * rateEl.value * 125);
  $("ex-already").hidden = !already;
  if (already) {
    const when = already.modified ? ", " + new Date(already.modified).toLocaleDateString(undefined, { month: "short", day: "numeric", year: "numeric" }) : "";
    $("ex-already-label").textContent = "Replace the " + already.name + " that's already there (" + megabytes(already.size) + when + ")";
  }
  $("ex-name-error").textContent = nameError;
  $("ex-name-error").hidden = !nameError;
  goBtn.textContent = fresh ? "Export MP3" : "Update MP3";
  goBtn.disabled = starting || (fresh && (!!nameError || (!!already && !replaceEl.checked)));
}

// What's already there under the name typed. The answer to an older name is
// dropped, and Export asks the server again anyway.
let nameTimer = null, nameSeq = 0;
async function checkName() {
  const seq = ++nameSeq;
  const j = await fetch("/api/export?name=" + encodeURIComponent(nameEl.value)).then(r => r.json()).catch(() => null);
  if (!j || seq !== nameSeq) return;
  nameError = j.ok ? "" : j.error;
  already = j.already || null;
  sync();
}
nameEl.addEventListener("input", () => {
  replaceEl.checked = false;  // that was for the other name
  clearTimeout(nameTimer);
  nameTimer = setTimeout(checkName, 150);
});
for (const n of [rateEl, replaceEl, $("ex-new"), $("ex-tags")]) n.addEventListener("change", sync);

form.addEventListener("submit", async e => {
  e.preventDefault();
  if (goBtn.disabled) return;
  const fresh = makingNew();
  const ask = { name: nameEl.value, bitrate: +rateEl.value, replace: replaceEl.checked };
  starting = true;
  sync();
  try {
    if (S.dirty && !(await save())) return;  // save() has said why
    if (!fresh) {
      dlg.close();
      await embedChapters();
      return;
    }
    const j = await post("/api/export", ask);
    if (!j.ok) {
      toast("Can't export: " + j.error, { kind: "error" });
      checkName();
      return;
    }
    follow();
    show(progress);
    keepFocus(dlg, $("ex-hide"));
  } finally {
    starting = false;
    sync();
  }
});

// ---- while it runs ----
const STAGES = { reading: "Reading the recording…", artwork: "Finding the artwork…", encoding: "Making the MP3…", writing: "Adding the chapters…" };

function follow() {
  exporting = true;
  chip = begin("export", "Exporting…");
  paint({ stage: "reading", done: 0 });
  poll = setInterval(tick, 400);
}

function paint(job) {
  const pct = Math.floor(job.done * 100);
  const bar = $("ex-bar");
  if (job.stage === "encoding") bar.value = job.done; else bar.removeAttribute("value");
  $("ex-stage").textContent = STAGES[job.stage] + (job.stage === "encoding" ? " " + pct + "%" : "");
  if (chip) chip.set("Exporting " + (job.name || "the MP3") + (job.stage === "encoding" ? " · " + pct + "%" : "…"));
}

let asking = false;
async function tick() {
  if (asking) return;
  asking = true;
  const job = await fetch("/api/export/job").then(r => r.json()).catch(() => null);
  asking = false;
  if (!job || !exporting) return;
  if (job.state === "running") { paint(job); return; }
  clearInterval(poll);
  exporting = false;
  chip.end();
  $("ex-stop").disabled = false;
  if (job.state === "done") finished(job);
  else {
    if (job.state === "failed") toast("Export failed: " + job.error, { kind: "error" });
    else toast("Export cancelled");
    if (dlg.open) { show(form); checkName(); keepFocus(dlg, goBtn); }
  }
}

function finished(job) {
  // It may have replaced the MP3 the player has open.
  if (info && job.name === info.tags) reloadAudio();
  const said = megabytes(job.size) + ", " + job.chapters + " chapters, " + job.images + " with artwork"
    + (job.cover ? "" : ", no cover");
  if (!dlg.open) { toast("Exported " + job.name + " (" + said + ")"); return; }
  $("ex-made").textContent = job.name;
  $("ex-made-sub").textContent = said;
  show(done);
  $("ex-reveal").focus();
}

$("ex-stop").onclick = () => { $("ex-stop").disabled = true; post("/api/export/cancel"); };
$("ex-reveal").onclick = async () => {
  const j = await post("/api/export/reveal");
  if (!j.ok) toast(j.error, { kind: "error" });
};
dlg.addEventListener("close", () => autosizeSummary());

$("ex-cover").onclick = () => epFile.click();
dropZone(dlg, file => { if (!form.hidden) uploadCover(file); });
$("export").onclick = () => openExport();
