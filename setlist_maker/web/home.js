// The home screen (Hindsight only): every set in the user's folders, with what
// needs doing at the top. It covers the editor when nothing is open, and can be
// gone back to while a run is identifying, which carries on underneath
// (S.atHome). What the sets are comes from their files each time
// (crates/core/src/model/library.rs), so it's asked for again while it shows.

import { S } from "./state.js";
import { audio, el, toast } from "./dom.js";
import { ask, sheet } from "./dialog.js";
import { html, Icon, render } from "./ui.js";
import { done, endRunChoice, openPath, post } from "./app.js";
import { load } from "./main.js";
import { openExport } from "./export.js";
import { openPublish, openPublishSettings } from "./publish.js";

const root = document.getElementById("home");
const side = document.getElementById("home-side");
const main = document.getElementById("home-sets");
const heading = document.getElementById("home-title");
const find = document.getElementById("home-find");
const EVERY = 10000;

let data = null;     // the last /api/home
let failed = null;   // why there isn't a newer one
let notice = null;   // why the last open or run failed
let view = "all";    // a stage group, "hidden", or "venue:<key>"
let timer = null, seq = 0;

// ---- showing and leaving it ----

export function showHome(why) {
  notice = why || null;
  if (!S.atHome) {
    S.atHome = true;
    root.hidden = false;
    document.body.classList.add("home", "app");
    // Nothing under it takes the keyboard.
    for (const id of ["toolbar", "timeline", "work", "player"]) document.getElementById(id).inert = true;
    document.title = "Hindsight";
    audio.pause();
    timer = setInterval(() => { if (!document.hidden) refresh(); }, EVERY);
    root.focus({ preventScroll: true });
  }
  draw();
  refresh();
}

export function leaveHome() {
  if (!S.atHome) return;
  S.atHome = false;
  root.hidden = true;
  document.body.classList.remove("home");
  for (const id of ["toolbar", "timeline", "work", "player"]) document.getElementById(id).inert = false;
  clearInterval(timer);
}

// All sets: a set being edited is closed, a run carries on.
export function goHome() {
  if (S.atHome) return;
  if (S.liveMode) showHome();
  else done();
}

export async function refresh() {
  const mine = ++seq;
  const j = await fetch("/api/home").then(r => r.json()).catch(() => null);
  if (mine !== seq || !S.atHome) return;
  if (j && j.ok) { data = j; failed = null; }
  else failed = "Hindsight couldn't read your sets.";
  draw();
}
window.addEventListener("focus", () => { if (S.atHome) refresh(); });

// ---- what the sets are ----

const key = venue => venue.toLowerCase().replace(/[^\p{L}\p{N}]/gu, "");
const isLive = s => !!data.live && (data.live.tracklist === s.path || [s.path, s.audio, ...s.parts.map(p => p.path)].includes(data.live.audio));
const WAITING = ["new", "started", "partial", "review", "changed"];
const VIEWS = {
  all: { label: "All sets", icon: "grid", has: () => true },
  new: { label: "New recordings", icon: "waveform", has: s => s.stage === "new" || s.stage === "started" },
  review: { label: "To review", icon: "ear", has: s => ["partial", "review", "changed"].includes(s.stage) },
  exported: { label: "Exported", icon: "check-circle", has: s => s.stage === "exported" },
  published: { label: "Published", icon: "upload", has: s => s.stage === "published" },
};
const NEEDS = {
  new: "Not identified yet", started: "Stopped partway", partial: "Stopped before the end",
  review: "Ready to review", changed: "Needs exporting again",
  exported: "Exported", published: "Published", recording: "No tracklist",
};

const length = s => {
  if (!s) return "";
  const m = Math.round(s / 60);
  return m < 60 ? m + " min" : Math.floor(m / 60) + ":" + String(m % 60).padStart(2, "0");
};
const size = b => (b >= 1e9 ? (b / 1e9).toFixed(1) + " GB" : Math.round(b / 1e6) + " MB");
const recordings = n => n + (n === 1 ? " recording" : " recordings");
const count = n => n + (n === 1 ? " track" : " tracks");
const day = s => new Date(s.date + "T12:00:00");
const clock = ms => new Date(ms).toLocaleTimeString([], { hour: "numeric", minute: "2-digit" });
const about = s => { const m = Math.max(1, Math.round(s / 60)); return m < 90 ? m + " min" : Math.round(m / 60) + " hours"; };

// Venues with more than one set, the busiest first, spelled as most are.
function venues(sets) {
  const by = new Map();
  for (const s of sets) {
    if (!s.venue) continue;
    const v = by.get(key(s.venue)) || { names: {}, n: 0 };
    v.names[s.venue] = (v.names[s.venue] || 0) + 1;
    v.n++;
    by.set(key(s.venue), v);
  }
  return [...by].filter(([, v]) => v.n > 1).sort((a, b) => b[1].n - a[1].n)
    .map(([k, v]) => ({ key: k, n: v.n, name: Object.entries(v.names).sort((a, b) => b[1] - a[1])[0][0] }));
}

// ---- what can be done with one ----

// A show its recorder split into files, or the ones a set was made from: what they are, and
// what to do about them.
async function openParts(s) {
  const made = s.made_from.length > 0, parts = made ? s.made_from : s.parts;
  let picked = null;
  const body = el("div");
  if (!made) body.append(el("p", null, "Hindsight can't join recordings yet. Join them in your audio editor and save the result in the same folder, named like " + s.date + "-Place, and it'll be here to identify."));
  const list = el("ul", "parts");
  for (const p of parts) {
    const row = el("li");
    const words = el("div");
    words.append(el("b", null, p.name), el("span", null, [clock(p.started), length(p.seconds) || size(p.bytes), p.cloud && "in iCloud"].filter(Boolean).join(", ")));
    const go = el("button", "tbtn", "Identify…");
    go.type = "button";
    go.setAttribute("aria-label", "Identify only " + p.name);
    go.onclick = () => { picked = p; document.getElementById("ask").close(); };
    row.append(words, go);
    list.append(row);
  }
  body.append(list);
  await ask({
    title: s.title + (made ? " was made from " : " is in ") + recordings(parts.length),
    body,
    buttons: [{ label: "Close", value: null, primary: true }],
  });
  if (picked) open({ ...picked, title: picked.name, stage: "new", parts: [], made_from: [] });
}

async function open(s) {
  if (isLive(s)) { leaveHome(); document.title = (S.fileName || "Hindsight") + " — Hindsight"; return; }
  if (s.parts.length) { openParts(s); return; }
  if (["new", "started", "recording"].includes(s.stage)) {
    const time = s.seconds ? "about " + about(s.seconds / 4) : "about 15 minutes for each hour of it";
    const ok = await ask({
      title: (s.stage === "started" ? "Carry on identifying " : "Identify ") + s.title + "?",
      body: (s.cloud ? "The recording is in iCloud, so all " + size(s.bytes) + " of it downloads first. " : "")
        + "Hindsight listens through the recording and names the tracks, which takes " + time
        + (s.stage === "started" ? " from the start, less what it has already heard." : "."),
      buttons: [{ label: "Cancel", value: null }, { label: s.stage === "started" ? "Carry on" : "Identify", value: "go", primary: true }],
    });
    if (!ok) return;
  }
  openPath(s.path);
}

async function exportAgain(s) {
  await openPath(s.path);
  if (!S.atHome && !S.liveMode) openExport();
}

async function publishedDetails(s) {
  await openPath(s.path);
  if (!S.atHome && !S.liveMode) openPublish();
}

async function send(path, body) {
  const j = await post(path, body).catch(() => ({ ok: false, error: "Hindsight did not answer" }));
  if (!j.ok) toast(j.error, { kind: "error" });
  await refresh();
  return j;
}
async function hide(s, hidden) {
  for (const p of s.parts.length ? s.parts : [s]) if (!(await send("/api/home/hide", { path: p.path, hidden })).ok) return;
}
export const addFolder = path => send("/api/home/folder", path ? { path } : {});

export async function chooseRecording() {
  const j = await post("/api/home/choose");
  if (j.path) openPath(j.path);
}

async function stopRun() {
  const run = await endRunChoice("Stop identifying?");
  if (!run) return;
  toast(run === "finish" ? "Finishing after this sample…" : "Stopping after this sample…");
  await post("/api/done", { run });
  await load();
}

// ---- covers from the user's website ----

const siteDlg = sheet(document.getElementById("site-dialog"));
const siteEl = document.getElementById("site-address"), siteState = document.getElementById("site-state");

function openSite() {
  siteEl.value = data.site ? data.site.address : "";
  siteWrong = "";
  drawSite();
  siteDlg.showModal();
  siteEl.focus();
}
let siteWrong = "";
function drawSite() {
  const s = data.site;
  const bad = siteWrong || (s && s.trouble) || "";
  siteState.className = "ep-note" + (bad ? " bad" : "");
  siteState.textContent = bad ? bad[0].toUpperCase() + bad.slice(1) + "."
    : !s ? "" : s.looking ? "Looking through its pages…" : s.shows === 1 ? "It has 1 show with a cover." : "It has " + s.shows + " shows with a cover.";
}
siteEl.addEventListener("input", () => { siteWrong = ""; siteState.textContent = ""; });
document.getElementById("site-form").addEventListener("submit", async e => {
  e.preventDefault();
  const j = await post("/api/home/site", { address: siteEl.value }).catch(() => ({ ok: false, error: "Hindsight did not answer" }));
  siteWrong = j.ok ? "" : j.error;
  if (!j.ok) { drawSite(); return; }
  if (!siteEl.value.trim()) siteDlg.close();
  // Until it has looked, so the count and the covers appear as soon as they're known.
  do {
    await refresh();
    drawSite();
    await new Promise(r => setTimeout(r, 700));
  } while (S.atHome && data.site && data.site.looking);
  await refresh();
  drawSite();
});

// ---- drawing ----

// Its picture, or a card made from its date and place. Colour goes by place.
function Art({ s }) {
  const d = day(s);
  let hue = 0;
  for (const c of key(s.venue || s.name.replace(/\d/g, ""))) hue = (hue * 31 + c.charCodeAt(0)) % 360;
  const src = s.art && "/api/home/art?path=" + encodeURIComponent(s.path) + "&v=" + s.art;
  return html`<div class="home-art" style=${"--hue:" + hue}>
    <strong>${d.getDate()}</strong><em>${d.toLocaleDateString([], { month: "short", year: "numeric" })}<br />${s.venue}</em>
    ${src && html`<img key=${src} src=${src} alt="" loading="lazy" onError=${e => e.target.remove()} />`}
  </div>`;
}

const facts = s => [s.venue, s.parts.length ? recordings(s.parts.length) : "", s.tracks.length ? count(s.tracks.length) : "", length(s.seconds) || size(s.bytes)].filter(Boolean).join(", ");

// The way to the recordings behind a finished set.
const MadeFrom = ({ s }) => s.made_from.length > 0
  && html`<button class="made-from" type="button" onClick=${() => openParts(s)}>Made from ${recordings(s.made_from.length)}</button>`;

function Job({ s }) {
  const live = isLive(s) ? data.live : null;
  const what = live ? [s.venue, count(live.tracks) + " so far"].filter(Boolean).join(", ") : facts(s);
  return html`<li class="job">
    <${Art} s=${s} />
    <div class="job-words"><b>${s.title}</b><div class="job-what">${what}</div><${MadeFrom} s=${s} /></div>
    <div class="job-state">${live
      ? html`${live.paused ? "Paused: Shazam is throttling" : live.done === null ? "Getting ready…" : "Identifying, about " + about(live.seconds_left) + " left"}
          <progress value=${live.done || 0} aria-label="Identified so far"></progress>`
      : html`${s.parts.length ? "Needs joining into one" : NEEDS[s.stage]}${s.cloud && html`<div class="job-what">In iCloud</div>`}${s.changes && html`<div class="job-what">${s.changes}</div>`}`}</div>
    <div class="job-do">
      ${live && html`<button class="tbtn" type="button" onClick=${stopRun}>Stop…</button>`}
      ${!live && s.stage === "new" && html`<button class="xbtn" type="button" title="Not a set: leave it out" aria-label=${"Leave out " + s.title} onClick=${() => hide(s, true)}><${Icon} name="x" /></button>`}
      ${!live && s.stage === "changed" && html`<button class="tool" type="button" onClick=${() => open(s)}>Open</button>`}
      <button class=${"tool" + (live || s.parts.length ? "" : " primary")} type="button" onClick=${() => (!live && s.stage === "changed" ? exportAgain(s) : open(s))}>${live ? "Watch"
        : s.parts.length ? "Recordings…"
        : s.stage === "new" ? "Identify…" : s.stage === "started" ? "Carry on…" : s.stage === "changed" ? "Export…" : "Review"}</button>
    </div>
  </li>`;
}

function Card({ s, words }) {
  // Which track the search found, when it wasn't the set's own name.
  const heard = words.length ? s.tracks.find(t => words.every(w => fold(t).includes(w))) : null;
  return html`<li class="card">
    <button type="button" onClick=${() => open(s)} title=${(s.parts.length ? s.parts.map(p => p.name).join(", ") : s.name) + "\n" + NEEDS[s.stage]}>
      <${Art} s=${s} />
      <b>${s.title}</b><span>${heard || facts(s)}</span>
      ${s.cloud && html`<span class="card-cloud">In iCloud</span>`}
    </button>
    ${s.stage === "published" && html`<button class="made-from" type="button" title="The published MP3's address, size and duration" onClick=${() => publishedDetails(s)}>Published details</button>`}
    <${MadeFrom} s=${s} />
    ${s.hidden && html`<button class="tbtn" type="button" onClick=${() => hide(s, false)}>Put back</button>`}
  </li>`;
}

const fold = t => t.toLowerCase().normalize("NFD").replace(/\p{M}/gu, "");

function Side({ sets, hidden, places }) {
  const nav = (id, label, icon, n) => html`<button key=${id} class="nav" type="button" aria-current=${view === id ? "page" : null}
    onClick=${() => { view = id; draw(); main.scrollTop = 0; }}><${Icon} name=${icon} /><span>${label}</span><span class="nav-n">${n || ""}</span></button>`;
  return html`${Object.entries(VIEWS).map(([id, v]) => nav(id, v.label, v.icon, sets.filter(v.has).length))}
    ${hidden.length > 0 && nav("hidden", "Left out", "x", hidden.length)}
    ${places.length > 0 && html`<h2>Places</h2>${places.map(v => nav("venue:" + v.key, v.name, "disc", v.n))}`}
    <h2>Folders</h2>
    ${data.folders.map(f => html`<div key=${f.path} class="folder" title=${f.path}><${Icon} name="folder" /><span>${f.name}${f.missing && html`<small>Not there now</small>`}</span>
      <button class="xbtn" type="button" title="Stop showing this folder's sets" aria-label=${"Stop showing " + f.name} onClick=${() => send("/api/home/folder/remove", { path: f.path })}><${Icon} name="x" /></button></div>`)}
    <button class="nav" type="button" onClick=${() => addFolder()}><${Icon} name="plus" /><span>Add a folder…</span></button>
    <h2>Settings</h2>
    <button class="nav" type="button" onClick=${() => openPublishSettings()}><${Icon} name="upload" /><span>Publishing…</span></button>
    <button class="nav" type="button" onClick=${openSite}><${Icon} name="image" /><span>Covers…</span></button>`;
}

function Sets({ sets, hidden, places }) {
  const words = fold(find.value).split(/\s+/).filter(Boolean);
  const place = view.startsWith("venue:") && view.slice(6);
  let shown = view === "hidden" ? hidden : sets.filter(place ? s => key(s.venue) === place : VIEWS[view].has);
  if (words.length) shown = shown.filter(s => {
    const all = [s.title, s.name, s.venue, ...s.tracks].map(fold);
    return words.every(w => all.some(t => t.includes(w)));
  });
  // What needs doing is at the top of everything; a search or a view is just its sets.
  const jobs = view === "all" && !words.length ? shown.filter(s => isLive(s) || WAITING.includes(s.stage)) : [];
  jobs.sort((a, b) => isLive(b) - isLive(a));
  const years = new Map();
  for (const s of shown) {
    if (jobs.includes(s)) continue;
    const y = s.date.slice(0, 4);
    if (!years.has(y)) years.set(y, []);
    years.get(y).push(s);
  }
  return html`
    ${(notice || failed) && html`<p class="home-notice">${notice || failed}</p>`}
    ${!data.folders.length && html`<div class="drop-box"><${Icon} name="waveform" />
      <h2>Where do you keep your sets?</h2>
      <p>Choose the folder and they'll all be here, with new recordings as you add them. Hindsight reads them where they are.</p>
      <button class="tool primary" type="button" onClick=${() => addFolder()}>Choose a folder…</button>
      <p>Or drop a recording here to start on just that one.</p></div>`}
    ${jobs.length > 0 && html`<h2>In progress</h2><ul class="jobs">${jobs.map(s => html`<${Job} key=${s.path} s=${s} />`)}</ul>`}
    ${[...years].map(([y, all]) => html`<h2 key=${"h" + y}>${y}</h2><ul key=${y} class="cards">${all.map(s => html`<${Card} key=${s.path} s=${s} words=${words} />`)}</ul>`)}
    ${data.folders.length > 0 && !shown.length && html`<p class="home-none">${words.length ? "No set or track matches “" + find.value.trim() + "”."
      : view === "all" ? "There are no sets in " + (data.folders.length > 1 ? "these folders" : "this folder") + " yet." : "Nothing here now."}</p>`}`;
}

function draw() {
  if (!S.atHome) return;
  if (!data) {
    heading.textContent = "All sets";
    render(failed && html`<p class="home-notice">${failed}</p>`, main);
    return;
  }
  let sets = data.sets.filter(s => !s.hidden || isLive(s));
  const hidden = data.sets.filter(s => s.hidden && !isLive(s));
  // A run on a recording from somewhere else is still in progress.
  const live = data.live;
  if (live && !data.sets.some(isLive)) {
    sets = [{ path: live.audio, name: live.name, title: live.name, venue: "", date: new Date().toLocaleDateString("sv"), stage: "started", tracks: [], parts: [], made_from: [], bytes: 0 }, ...sets];
  }
  const places = venues(sets);
  if ((view === "hidden" && !hidden.length) || (view.startsWith("venue:") && !places.some(v => "venue:" + v.key === view))) view = "all";
  heading.textContent = view === "hidden" ? "Left out" : VIEWS[view] ? VIEWS[view].label : places.find(v => "venue:" + v.key === view).name;
  render(html`<${Side} sets=${sets} hidden=${hidden} places=${places} />`, side);
  render(html`<${Sets} sets=${sets} hidden=${hidden} places=${places} />`, main);
}

find.oninput = draw;
find.onkeydown = e => { if (e.key === "Escape" && find.value) { find.value = ""; draw(); } };
document.getElementById("home-open").onclick = chooseRecording;
document.getElementById("home-btn").onclick = goHome;

// The keyboard here, for keys.js: true when the key was one of these.
export function homeKey(e) {
  const cmd = (e.metaKey || e.ctrlKey) && !e.altKey && !e.shiftKey;
  if (cmd && ["f", "k"].includes(e.key.toLowerCase())) { find.focus(); find.select(); return true; }
  return false;
}
