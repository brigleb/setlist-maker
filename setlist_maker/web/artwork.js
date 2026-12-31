// Row thumbnails, the artwork panel and picker, uploads, the episode cover, Embed.

import { GRADS, S, TL } from "./state.js";
import { audio, el, epArtist, epDate, epTitle, icon, toast } from "./dom.js";
import { begin, during } from "./activity.js";
import { trackName } from "./util.js";
import { setDirty } from "./history.js";
import { render, save } from "./main.js";
import { keepFocus, sheet } from "./dialog.js";
import { startOf } from "./edits.js";
import { selectTrack } from "./grid.js";
import { renderInspector } from "./inspector.js";

// Generate visible rows first: 60-track sets are network-bound on a miss.
// One observer for every thumb; whenVisible() returns the unsubscribe a
// component's effect cleanup calls, so an unmounted row leaves nothing behind.
const onVisible = new WeakMap();
const artObserver = new IntersectionObserver((entries) => {
  for (const e of entries) {
    if (!e.isIntersecting) continue;
    const cb = onVisible.get(e.target);
    artObserver.unobserve(e.target);
    onVisible.delete(e.target);
    if (cb) cb();
  }
}, { rootMargin: "200px" });  // start just before the row scrolls into view

export function whenVisible(node, cb) {
  onVisible.set(node, cb);
  artObserver.observe(node);
  return () => { artObserver.unobserve(node); onVisible.delete(node); };
}

// The artwork dialog (#61). `artDialog.open` is the one "is it showing?" test.
export const artDialog = sheet(document.getElementById("art-dialog"));
export const overlayImg = document.getElementById("artwork-large");
export const artNote = document.getElementById("artwork-note");
export const artGrid = document.getElementById("artwork-grid");
export const artUrlEl = document.getElementById("art-url");
export const artCoverBtn = document.getElementById("art-cover");
// The track the panel is showing, held as an object reference rather than a
// position: addBelow()/commit() can re-sort the array while the panel is open.
export let artTrack = null;
// Which tile the grid marks as in use. Seeded from the server's own `current`
// flag rather than compared against artTrack.coverart_url: the server offers
// the in-use cover at the size the picker uses, so a Shazam URL saved at 400px
// arrives as the 600px one, and comparing raw strings marks nothing.
export let artCurrentUrl = null;
export let artProbeSeq = 0;   // orders overlapping paste-a-URL probes; see useTypedUrl

// The app saves a choice by itself; the Python editor needs telling.
const toKeep = () => S.app ? "." : " — Save to keep it.";

export function setPickNote(url) {
  artNote.textContent = url
    ? "Chosen" + toKeep()
    : "Found automatically" + toKeep();
  artNote.hidden = false;
}

// Which tracks have artwork to curate: the named ones, saved or not (a live
// run's names can still change, so only its saved ones). Rejected tracks are
// left out of the chapters, so out of the walk.
const isSaved = t => t.index !== undefined && t.index !== null;
export const hasArtwork = t => !!(t.artist || t.title) && (isSaved(t) || !S.liveMode);
const walkable = t => hasArtwork(t) && !t.rejected;

// Every way into the dialog comes here. Clicking the picture while a name is
// still being typed commits it first (the fields commit on losing focus), so
// the check is made now rather than when the button was drawn.
export function openArtwork(t) {
  if (hasArtwork(t)) showArtwork(t);
  else toast("Name this track first, then its artwork is looked up");
}

export function showArtwork(t, opts) {
  artTrack = t;
  artUrlEl.value = "";
  if (t._art) {
    // An unsaved pick has to survive closing and reopening the panel, and
    // outranks the server's idea of the cover in use.
    artCurrentUrl = t.coverart_url || null;
    setPickNote(t.coverart_url);
  } else {
    artCurrentUrl = null;
    artNote.hidden = true;
  }
  showLarge(t);
  artSearch.value = searchText(t);
  const i = S.tracks.indexOf(t);
  document.getElementById("art-title").textContent = trackName(t);
  document.getElementById("art-sub").textContent = (i < 0 ? "" : "Track " + (i + 1) + " · ")
    + TL.fmt(startOf(t)) + (t.rejected ? " · merged, so not in the chapters" : "");
  document.getElementById("art-prev").disabled = !stepTarget(-1);
  document.getElementById("art-next").disabled = !stepTarget(1);
  syncCoverButton();
  // The other covers load with the dialog now, rather than behind a button:
  // the server caches each track's answer, so a reopened track costs nothing.
  // A step waits a moment first, so holding ⌘] across the set doesn't start
  // a lookup for every track it passes.
  clearTimeout(altTimer);
  if (altAbort) altAbort.abort();
  artGrid.innerHTML = '<div class="status">Searching iTunes, Deezer and Cover Art Archive…</div>';
  if (opts && opts.step) altTimer = setTimeout(() => { if (artTrack === t) loadAlternates(t); }, 250);
  else loadAlternates(t);
  if (!artDialog.open) artDialog.showModal();
}
// The big picture. It says which of the three it is while there's nothing to
// show: still looking, nothing found, or nobody could be asked. The <img> is
// only visible once it has loaded, so it is never the browser's broken image.
const artState = document.getElementById("art-state");
function largeState(text) {
  overlayImg.hidden = true;
  artState.hidden = false;
  artState.replaceChildren(text === LOOKING ? icon("loader", "spin") : icon("image"), el("span", null, text));
}
const LOOKING = "Looking for artwork…";
const NOTHING = "No artwork found. Pick one, search again, or upload your own.";
const UNREACHABLE = "Nothing found, but not every artwork source could be reached. Search again to retry.";
function showLarge(t) {
  largeState(LOOKING);
  const url = t._art && t.coverart_url ? artSrc(t.coverart_url) : "/api/artwork" + artQuery(t);
  if (overlayImg.getAttribute("src") === url && overlayImg.complete && overlayImg.naturalWidth) shown();
  else overlayImg.src = url;
}
function shown() {
  overlayImg.hidden = false;
  artState.hidden = true;
}
overlayImg.addEventListener("load", shown);
overlayImg.addEventListener("error", async () => {
  const t = artTrack, url = overlayImg.getAttribute("src");
  if (!t || !url) return;
  const why = url.startsWith("/api/artwork?") ? await missing(url) : "none";
  if (t !== artTrack || overlayImg.getAttribute("src") !== url) return;
  largeState(why === "unreachable" ? UNREACHABLE : NOTHING);
});

// ---- is there art? ----
// A CSS background can't say it failed, so the inspector asks here: "looking",
// "none", "unreachable", or null for found (or nothing to say yet). Keyed by
// the picture's own URL, which changes with everything that could change the
// answer; the browser shares one request between this and the thumbs.
const artStates = new Map();
export function artStatus(t) {
  if (S.liveMode || !hasArtwork(t) || (t._art && t.coverart_url)) return null;
  const url = "/api/artwork/source" + artQuery(t);
  if (!artStates.has(url)) {
    artStates.set(url, null);
    const settle = state => { artStates.set(url, state); renderInspector(); };
    // Cached art arrives at once; saying "looking" for those would only flicker.
    const slow = setTimeout(() => settle("looking"), 300);
    const img = new Image();
    img.onload = () => { clearTimeout(slow); if (artStates.get(url)) settle(null); };
    img.onerror = async () => { const why = await missing(url); clearTimeout(slow); settle(why); };
    img.src = url;
  }
  return artStates.get(url);
}
// Why a picture didn't load, which only the status says: 404 is every source
// answering no, anything else is worth another try.
async function missing(url) {
  try {
    return (await fetch(url)).status === 404 ? "none" : "unreachable";
  } catch (e) { return "unreachable"; }
}

// Look again for a track that had none: a new URL, so every picture of it asks
// again, and `retry`, so the server forgets that it found nothing.
const retries = new WeakMap();
export function retryArtwork(t) {
  const was = retries.get(t);
  retries.set(t, { n: (was ? was.n : 0) + 1, v: S.artVersion });
  render();
  if (t === artTrack) showLarge(t);
}
// Back online: whatever couldn't be looked up is asked for again.
window.addEventListener("online", () => {
  if (S.liveMode || !S.tracks.length) return;
  S.artVersion++;
  render();
  if (artTrack && !overlayImg.naturalWidth) showLarge(artTrack);
});

// ---- the search box ----
// Holds the track's own names, and searches for whatever it's changed to.
const artSearch = document.getElementById("art-q");
const searchText = t => [t.artist, t.title].filter(Boolean).join(" ");
function searchAgain() {
  const t = artTrack, typed = artSearch.value.trim();
  if (!t) return;
  if (!typed) artSearch.value = searchText(t);
  const own = !typed || typed === searchText(t);
  loadAlternates(t, { retry: true, q: own ? "" : typed });
  if (own && !(t._art && t.coverart_url) && !overlayImg.naturalWidth) retryArtwork(t);
}
document.getElementById("art-search").addEventListener("submit", e => { e.preventDefault(); searchAgain(); });

let altTimer = null;
// The lookup for the track on show. Leaving that track aborts it: the browser
// allows six connections to this server, and lookups left queued behind the
// network would hold them, so a Save would wait for covers nobody is looking at.
let altAbort = null;

// ⌘[ / ⌘] and the ‹ › buttons: the previous or next track with artwork,
// without closing, so a whole set can be curated in one pass. The selection
// follows, so the list and inspector stay on the track being looked at.
function stepTarget(d) {
  const i = S.tracks.indexOf(artTrack);
  if (i < 0) return null;
  for (let j = i + d; j >= 0 && j < S.tracks.length; j += d) if (walkable(S.tracks[j])) return S.tracks[j];
  return null;
}
export function stepArtwork(d) {
  const t = stepTarget(d);
  if (!t) return;
  artProbeSeq++;  // a paste still loading belongs to the track being left
  selectTrack(t, { keepTab: true });
  showArtwork(t, { step: true });
  // Stepping rebuilds the grid, and a focused tile goes with it; at either end
  // of the set the button just pressed is disabled, and a disabled button
  // loses its focus. Either way the dialog would stop hearing its own keys.
  const want = document.getElementById(d < 0 ? "art-prev" : "art-next");
  const other = document.getElementById(d < 0 ? "art-next" : "art-prev");
  const at = document.activeElement;
  if (!artDialog.contains(at) || at.disabled) (want.disabled ? other : want).focus();
}
document.getElementById("art-prev").onclick = () => stepArtwork(-1);
document.getElementById("art-next").onclick = () => stepArtwork(1);

export function closeArtwork() {
  if (artDialog.open) artDialog.close();
}
artDialog.addEventListener("close", () => {
  clearTimeout(altTimer);
  if (altAbort) altAbort.abort();
  overlayImg.removeAttribute("src");
  artGrid.replaceChildren();
  artTrack = null;
  artProbeSeq++;
});

// The dialog's own keys. The page's keyboard map stands down while a dialog
// is open (see keys.js), so these are the only shortcuts that apply here.
artDialog.addEventListener("keydown", e => {
  const cmd = (e.metaKey || e.ctrlKey) && !e.altKey && !e.shiftKey;
  if (cmd && (e.key === "[" || e.key === "]")) {
    e.preventDefault();
    stepArtwork(e.key === "[" ? -1 : 1);
    return;
  }
  // Arrows walk the candidate grid once a tile has focus, or from the dialog
  // itself; Enter on a tile is the button's own click.
  const tiles = [...artGrid.querySelectorAll(".alt")];
  if (!tiles.length || e.altKey || e.metaKey || e.ctrlKey) return;
  const at = tiles.indexOf(document.activeElement);
  const inField = document.activeElement && document.activeElement.tagName === "INPUT";
  if (inField || !["ArrowLeft", "ArrowRight", "ArrowUp", "ArrowDown"].includes(e.key)) return;
  e.preventDefault();
  if (at < 0) { (tiles.find(x => x.classList.contains("current")) || tiles[0]).focus(); return; }
  // Columns from the layout, so it follows the grid's auto-fill at any width.
  const cols = Math.max(1, tiles.filter(x => x.offsetTop === tiles[0].offsetTop).length);
  const step = { ArrowLeft: -1, ArrowRight: 1, ArrowUp: -cols, ArrowDown: cols }[e.key];
  const next = tiles[at + step];
  if (next) next.focus();
});

export function syncCoverButton() {
  const on = !!(artTrack && artTrack.episode_cover);
  const rejected = !!(artTrack && artTrack.rejected);
  artCoverBtn.firstElementChild.replaceWith(icon("star", on ? "fill" : ""));
  artCoverBtn.classList.toggle("on", on);
  // A rejected track is absent from the output, and from the sidecar the star
  // is stored in, so it cannot be the cover. The server refuses the star for
  // one; this stops the page offering a choice that would silently evaporate.
  artCoverBtn.disabled = rejected;
  artCoverBtn.title = rejected
    ? "A rejected track cannot be the episode cover"
    : on
      ? "This track's artwork is the episode cover"
      : "Use this track's artwork as the episode cover";
}

// Exactly one track can be the episode cover, so starring one clears the
// rest. The server re-applies the same rule on save, so a stale page cannot
// leave two starred in the sidecar.
// The picker's button and the menus' "Set as episode cover" both come here.
export function setEpisodeCover(t, on) {
  if (!t || t.rejected || S.liveMode) return;
  S.tracks.forEach(x => { x.episode_cover = false; });
  t.episode_cover = on;
  // One episode cover: starring a track replaces an uploaded one.
  if (on && hasUploadedCover()) S.coverChoice = null;
  setDirty(true);
  syncCoverButton();
  render();
}
artCoverBtn.onclick = () => { if (artTrack) setEpisodeCover(artTrack, !artTrack.episode_cover); };

// Lazy and per-track: the server asks every source here instead of stopping
// at the first that answers, so this costs a handful of third-party requests
// and must never run for a track the user did not open.
export async function loadAlternates(t, { retry = false, q = "" } = {}) {
  artGrid.innerHTML = '<div class="status">Searching iTunes, Deezer and Cover Art Archive…</div>';
  if (altAbort) altAbort.abort();
  const ctl = altAbort = new AbortController();
  let data;
  const job = begin("art", "Finding artwork for " + trackName(t));
  ctl.signal.addEventListener("abort", () => job.end());
  try {
    // The live artist/title, not the saved ones: correcting a bad
    // identification and then fixing its cover is one workflow, and searching
    // the stale name would offer covers for the song being corrected away.
    const query = "/api/artwork/options" + artQuery(t)
      + (retry ? "&retry=1" : "") + (q ? "&q=" + encodeURIComponent(q) : "");
    const r = await fetch(query, { signal: ctl.signal });
    if (!r.ok) {
      // A refusal is an answer, not a network failure: say what it was. Only a plain-text
      // reason is shown; the Python server's error pages are HTML.
      const plain = (r.headers.get("content-type") || "").startsWith("text/plain");
      const why = plain ? (await r.text()).trim() : "";
      job.end();
      if (t !== artTrack) return;
      artGrid.innerHTML = "";
      artGrid.append(el("div", "status", "No artwork lookup for this track" + (why ? " (" + why + ")." : ".")));
      return;
    }
    data = await r.json();
    job.end();
  } catch (e) {
    job.end();
    if (ctl.signal.aborted) return;  // the dialog moved on
    artGrid.innerHTML = '<div class="status">Could not reach the artwork sources.</div>';
    return;
  }
  if (t !== artTrack) return;  // the panel moved to another track while we waited
  const found = (data && data.candidates) || [];
  const failed = !!(data && data.error);
  if (!found.length) {
    // "Nothing found" and "the lookup blew up" are different answers, and the
    // second one is worth retrying.
    artGrid.innerHTML = failed
      ? '<div class="status">Could not reach the artwork sources.</div>'
      : '<div class="status">Nothing found. Try other words in the search box.</div>';
    return;
  }
  artGrid.innerHTML = "";
  // The server's flag reflects *saved* state; an unsaved pick made on this
  // page is the better answer and keeps its marker.
  if (!t._art) {
    const inUse = found.find(c => c.current);
    artCurrentUrl = inUse ? inUse.url : null;
  }
  for (const c of found) {
    const tile = document.createElement("button");
    tile.type = "button";
    tile.className = "alt";
    tile.dataset.url = c.url;
    tile.title = c.label ? c.source + " — " + c.label : c.source;
    const img = document.createElement("img");
    img.loading = "lazy";
    img.alt = tile.title;
    // Loaded straight from the source, like the player bar's thumbnail: the
    // covers differ only in the picture, and the identical lower-third they
    // would all be composited under adds nothing to the comparison.
    img.src = artSrc(c.url);
    const cap = document.createElement("span");
    cap.textContent = c.source;  // textContent, not innerHTML — no XSS surface
    tile.append(img, cap);
    tile.onclick = () => chooseArtwork(c.url);
    artGrid.append(tile);
  }
  if (failed) {
    // Some tiles arrived, but not all of them: say so rather than let a short
    // grid read as "this is everything there is".
    const status = document.createElement("div");
    status.className = "status";
    status.textContent = "Some artwork sources could not be reached.";
    artGrid.append(status);
  }
  markCurrentAlt();
  // Focus that was on the grid's "Searching…" (or on a tile of the track just
  // left) went with it: land on the cover in use, ready for the arrows.
  keepFocus(artDialog, artGrid.querySelector(".alt.current") || artGrid.querySelector(".alt"));
}

export function markCurrentAlt() {
  artGrid.querySelectorAll(".alt").forEach(
    el => el.classList.toggle("current", !!artCurrentUrl && el.dataset.url === artCurrentUrl));
}

// A pick lands in coverart_url, which is what the artwork cache keys on and
// what the embed reads. `_art` marks the row as carrying a deliberate choice:
// it is why the save payload includes the URL at all, and why the thumb
// previews the raw image until the server has rebuilt the composite.
export function chooseArtwork(url) {
  if (!artTrack) return;
  artTrack.coverart_url = url || null;
  artTrack._art = true;
  artCurrentUrl = url || null;
  setDirty(true);
  showLarge(artTrack);
  setPickNote(url);
  markCurrentAlt();
  render();
}

document.getElementById("art-auto").onclick = () => chooseArtwork(null);

// ---- uploads ----
// An uploaded image is stored beside the tracklist straight away and comes
// back as an "upload:<hash>.jpg" reference, which is then *chosen* like any
// other cover: an ordinary edit, undoable, written on Save. The body is the
// file itself with its image/* type -- the server refuses anything else, so
// a cross-site form cannot post one.
export function artSrc(url) {
  return url && url.startsWith("upload:") ? "/api/upload/" + url.slice(7) : url;
}

// ---- one picture per track (#60) ----
// Every thumbnail -- the list, the timeline, the inspector, the player bar --
// takes its background from here, so a track shows the same art everywhere.
// It is the cover as found (/api/artwork/source), not the chapter composite:
// the lower-third is unreadable at thumbnail size and belongs to the artwork
// panel, which previews what Embed writes. Two layers, the cover over the
// track's gradient: a cover still loading, or a 404 (no art anywhere), paints
// nothing and the gradient shows through, so there is no load state to keep.
// It is keyed by the names on the page, saved or not (artQuery below), so
// naming a track is what looks its art up. `near` false gives just the
// gradient, for a list row not yet scrolled near the viewport.
export function artFor(t, i, near = true) {
  const grad = GRADS[i % GRADS.length];
  if (t._art && t.coverart_url) return cssUrl(artSrc(t.coverart_url)) + ", " + grad;  // picked, not saved yet
  if (!near || !hasArtwork(t)) return grad;
  return cssUrl("/api/artwork/source" + artQuery(t)) + ", " + grad;
}

// Which art to ask for. The names are the page's, and the server answers with
// what a save would give them: a renamed track drops its old cover. A row
// added in this session has no index. `auto` is the picker's Automatic, not
// saved yet: ignore the URL that is. S.artVersion, bumped by every save and
// load, makes the browser ask again after either.
function artQuery(t) {
  const v = "&v=" + S.artVersion;
  if (S.liveMode) return "?index=" + t.index + v + liveKey(t);
  const again = retries.get(t);
  return "?" + (isSaved(t) ? "index=" + t.index : "new=1")
    + "&artist=" + encodeURIComponent(t.artist || "") + "&title=" + encodeURIComponent(t.title || "")
    + (t._art && !t.coverart_url ? "&auto=1" : "")
    + (again && again.v === S.artVersion ? "&retry=" + again.n : "") + v;
}

// During a live run the page re-reads the list after every sample, and a newly
// found track usually lands among the others and shifts them, so an index names
// another track from one read to the next. Keyed by index alone, a thumb kept
// whatever picture its position had first: the browser reuses an image by URL.
// `at` is the start this page thinks the index has; the server answers for the
// track at that start or not at all, since the run can be a sample ahead of the
// page. The names and URL in `k` make a track renamed in place ask again. The
// editor needs neither: load() and save bump artVersion whenever indices move.
function liveKey(t) {
  let h = 0x811c9dc5;  // FNV-1a
  for (const c of [t.artist, t.title, t.coverart_url].join("\0")) {
    h = Math.imul(h ^ c.codePointAt(0), 0x01000193);
  }
  return "&at=" + t.timestamp + "&k=" + (h >>> 0).toString(36);
}

function cssUrl(u) {
  return "url('" + String(u).replace(/'/g, "%27") + "')";
}

export async function uploadImage(file) {
  if (!file || !(file.type || "").startsWith("image/")) throw new Error("That file is not an image.");
  if (file.size > 25 * 1024 * 1024) throw new Error("That image is over 25 MB.");
  // An image dropped on the app's window comes as a path the editor reads
  // itself (app.js): the native drop gives the page no File.
  const send = file.path
    ? () => fetch("/api/upload/path", { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify({ path: file.path }) })
    // The bytes, not the File: WebKit sends a File or Blob body to the app's own
    // hindsight:// scheme as nothing at all.
    : async () => fetch("/api/upload", { method: "POST", headers: { "Content-Type": file.type }, body: await file.arrayBuffer() });
  const r = await during("upload", "Uploading " + (file.name || "the image") + "…", send);
  const res = await r.json().catch(() => ({}));
  if (!r.ok || !res.ok) throw new Error(res.error ? "Upload failed: " + res.error : "Upload failed (" + r.status + ")");
  return res.ref;
}

// A file dropped anywhere else would make the browser open it in place of the
// editor; outside the two drop zones a drop does nothing.
document.addEventListener("dragover", e => e.preventDefault());
document.addEventListener("drop", e => e.preventDefault());

// Drop targets: stop the browser opening the file, show where it will land.
export function dropZone(node, onFile) {
  node.addEventListener("dragover", e => { e.preventDefault(); node.classList.add("drop"); });
  node.addEventListener("dragleave", () => node.classList.remove("drop"));
  node.addEventListener("drop", e => {
    e.preventDefault();
    node.classList.remove("drop");
    const file = e.dataTransfer.files && e.dataTransfer.files[0];
    if (file) onFile(file);
  });
}

export async function uploadTrackArt(file) {
  const target = artTrack;  // the panel may move on while the upload runs
  artNote.textContent = "Uploading…";
  artNote.hidden = false;
  try {
    const ref = await uploadImage(file);
    if (target && target === artTrack) chooseArtwork(ref);
  } catch (e) {
    if (target === artTrack) artNote.textContent = e.message;
  }
}
export const artFile = document.getElementById("art-file");
document.getElementById("art-upload").onclick = () => artFile.click();
artFile.onchange = () => { if (artFile.files[0]) uploadTrackArt(artFile.files[0]); artFile.value = ""; };
dropZone(artDialog, file => { if (!S.liveMode) uploadTrackArt(file); });

// ---- episode cover ----
// The file <set>_cover.jpg beside the tracklist, embedded as the MP3's cover
// by Embed chapters. S.coverVersion / S.coverChoice: see state.js.
// The MP3's own title (also written as its album) and artist.
for (const el of [epTitle, epArtist, epDate]) {
  el.addEventListener("input", () => setDirty(true));
  el.addEventListener("keydown", e => { if (e.key === "Enter") el.blur(); });
}

export function hasUploadedCover() {
  return typeof S.coverChoice === "string" || (S.coverChoice === undefined && S.coverVersion !== null);
}

export function renderCover() {
  const src = typeof S.coverChoice === "string" ? artSrc(S.coverChoice)
    : S.coverChoice === undefined && S.coverVersion !== null ? "/api/cover?v=" + S.coverVersion : null;
  document.getElementById("ep-remove").hidden = !src;
  document.getElementById("embed").hidden = !S.canEmbed || S.app;  // the app has Export
  document.getElementById("publish").hidden = !S.app || S.liveMode || !S.tracks.length;
  document.getElementById("export").hidden = !S.app || S.liveMode || !S.tracks.length;
  // No uploaded cover: the thumb shows the starred track's art, or a
  // placeholder, and the note says what Embed will use instead (#62).
  const star = S.tracks.find(t => t.episode_cover && !t.rejected);
  const thumb = document.getElementById("ep-thumb");
  thumb.style.backgroundImage = src ? "url('" + src + "')" : star ? artFor(star, S.tracks.indexOf(star)) : "";
  thumb.classList.toggle("auto", !src && !!star);
  thumb.classList.toggle("empty", !src && !star);
  // The sheet shows the picture the MP3 will most likely get, chosen or not.
  const sheetThumb = document.getElementById("ex-thumb"), art = setArt();
  sheetThumb.style.backgroundImage = art;
  sheetThumb.classList.toggle("empty", !art);
  coverNote(src
    ? (typeof S.coverChoice === "string" ? "Your cover" + toKeep() : "Your uploaded cover.")
    : star ? "Uses the artwork of " + trackName(star) + "."
    : "Uses the first track with artwork. Drop an image here to use your own.");
}

function coverNote(words) {
  document.getElementById("ep-note").textContent = document.getElementById("ex-note").textContent = words;
}

// The set's own picture, for the player bar while nothing plays (#62): the
// uploaded cover, else the starred track's art, else the first named track's.
export function setArt() {
  const src = typeof S.coverChoice === "string" ? artSrc(S.coverChoice)
    : S.coverChoice === undefined && S.coverVersion !== null ? "/api/cover?v=" + S.coverVersion : null;
  if (src) return cssUrl(src);
  const star = S.tracks.find(t => t.episode_cover && !t.rejected);
  const t = star || S.tracks.find(x => !x.rejected && (x.artist || x.title));
  return t ? artFor(t, S.tracks.indexOf(t)) : "";
}

export async function uploadCover(file) {
  if (S.liveMode) return;
  coverNote("Uploading…");
  try {
    S.coverChoice = await uploadImage(file);
    S.tracks.forEach(t => { t.episode_cover = false; });  // one episode cover
    setDirty(true);
    render();
    toast("Episode cover set" + (S.app ? "" : " — Save to keep it"));
  } catch (e) {
    renderCover();
    toast(e.message, { kind: "error" });
  }
}
export const epFile = document.getElementById("ep-file");
document.getElementById("ep-upload").onclick = () => epFile.click();
epFile.onchange = () => { if (epFile.files[0]) uploadCover(epFile.files[0]); epFile.value = ""; };
dropZone(document.getElementById("episode"), uploadCover);
document.getElementById("ep-remove").onclick = () => {
  // Removing an upload that was never saved is back to "no change".
  S.coverChoice = S.coverVersion === null ? undefined : null;
  setDirty(true);
  render();
};

// Everything `setlist-maker chapters` does, from the saved tracklist -- so an
// unsaved page is saved first. The MP3 is rewritten in place while the
// player may be streaming it, so playback stops and reloads around it.
export let embedding = false;
document.getElementById("embed").onclick = () => embedChapters();
export async function embedChapters() {
  if (S.liveMode || embedding) return;
  if (S.dirty && !(await save())) return;
  const btn = document.getElementById("embed");
  embedding = true;
  btn.disabled = true;
  btn.textContent = "Embedding…";
  const job = begin("embed", "Writing chapters into the MP3…");
  const at = audio.currentTime || 0, wasPlaying = !audio.paused;
  audio.pause();
  try {
    const r = await fetch("/api/chapters", { method: "POST", headers: { "Content-Type": "application/json" }, body: "{}" });
    const res = await r.json().catch(() => ({}));
    if (res.ok) {
      toast("Embedded " + res.chapters + " chapters, " + res.images + " images"
        + (res.cover ? " and the episode cover" : "") + " into the MP3");
    } else {
      toast("Embed failed: " + (res.error || r.status), { kind: "error" });
    }
  } catch (e) {
    toast("Embed failed: the editor's server did not answer", { kind: "error" });
  } finally {
    job.end();
    embedding = false;
    btn.disabled = false;
    btn.textContent = "Embed chapters in MP3";
    reloadAudio(at, wasPlaying);
  }
}

// The file under the player was rewritten: load it again, where it was.
export function reloadAudio(at = audio.currentTime || 0, play = !audio.paused) {
  audio.src = "/api/audio?v=" + Date.now();
  audio.addEventListener("loadedmetadata", () => {
    audio.currentTime = at;
    if (play) audio.play();
  }, { once: true });
}
document.getElementById("art-url-use").onclick = () => useTypedUrl();
artUrlEl.addEventListener("keydown", e => {
  if (e.key === "Enter") { e.preventDefault(); useTypedUrl(); }
});

// Load the URL here before pinning it. The server falls through its waterfall
// when a cover URL fails to download, so a dead link would not error -- it
// would quietly composite some other source's art under this track's name.
export function useTypedUrl() {
  const url = artUrlEl.value.trim();
  if (!url) return;
  if (!/^https?:\/\//i.test(url)) {
    artNote.textContent = "Artwork URLs must start with http:// or https://.";
    artNote.hidden = false;
    return;
  }
  artNote.textContent = "Loading that image…";
  artNote.hidden = false;
  // Captured, like loadAlternates does: the probe resolves asynchronously, so
  // pinning to whatever artTrack happens to be by then would land the URL on a
  // different track (or on none, if the panel was closed meanwhile). The
  // sequence number covers the other direction -- two pastes for the *same*
  // track, where a slower first probe would otherwise land last and win.
  const target = artTrack;
  const seq = ++artProbeSeq;
  const live = () => seq === artProbeSeq && target === artTrack;
  const probe = new Image();
  probe.onload = () => { if (live()) chooseArtwork(url); };
  probe.onerror = () => {
    if (live()) artNote.textContent = "That URL did not load as an image.";
  };
  probe.src = url;
}
