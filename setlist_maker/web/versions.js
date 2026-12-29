// Autosave's other half (Hindsight only): the set's earlier versions, opened
// from its name in the toolbar. The server keeps one where each stretch of
// editing starts, at each export, and around a run (crates/editor/src/versions.rs).
// Preview shows one as it would be; going back keeps the present as a version.

import { S } from "./state.js";
import { el, toast } from "./dom.js";
import { sheet } from "./dialog.js";
import { load, settle } from "./main.js";

const $ = id => document.getElementById(id);
const dlg = sheet($("versions-dialog"));
const list = $("ver-list"), one = $("ver-one"), title = $("ver-title"), back = $("ver-back"), go = $("ver-go");
let shown = null;  // the version being previewed
let seq = 0;       // answers to an older question are dropped

const KINDS = { identified: "As first identified", exported: "Exported", replaced: "Before identifying again" };
const tracks = n => n + (n === 1 ? " track" : " tracks");

function when(at) {
  const d = new Date(at), today = new Date();
  const time = d.toLocaleTimeString([], { hour: "numeric", minute: "2-digit" });
  const days = Math.round((new Date(today).setHours(0, 0, 0, 0) - new Date(at).setHours(0, 0, 0, 0)) / 864e5);
  const day = days === 0 ? "Today" : days === 1 ? "Yesterday"
    : d.toLocaleDateString([], { weekday: days < 7 ? "long" : undefined, month: days < 7 ? undefined : "short",
      day: days < 7 ? undefined : "numeric", year: d.getFullYear() === today.getFullYear() ? undefined : "numeric" });
  return day + ", " + time;
}

const ask = path => fetch(path).then(r => r.json()).catch(() => ({ ok: false, error: "the editor did not answer" }));

export async function openVersions() {
  if (!S.app || S.liveMode || dlg.open || !S.tracks.length) return;
  if (!(await settle())) return;  // what's on screen is what "Now" says
  if (await showList()) dlg.showModal();
}

async function showList() {
  const mine = ++seq;
  const j = await ask("/api/versions");
  if (mine !== seq) return false;
  if (!j.ok) { toast(j.error, { kind: "error" }); return false; }
  shown = null;
  title.textContent = "Earlier versions";
  back.hidden = go.hidden = one.hidden = true;
  $("ver-intro").hidden = list.hidden = false;
  const row = (head, v, button) => {
    const li = el("li", "ver");
    const words = el("div", "ver-words");
    words.append(el("div", "ver-when", head), el("div", "ver-what", [v.kind && KINDS[v.kind], v.changes || (button && v.kind === "edited" && "Before these changes"), tracks(v.tracks)].filter(Boolean).join(" · ")));
    li.append(words);
    if (button) li.append(button);
    return li;
  };
  list.replaceChildren(row("Now", j.now), ...j.versions.map(v => {
    const b = el("button", "tbtn", "Preview");
    b.type = "button";
    b.setAttribute("aria-label", "Preview " + when(v.at));
    b.onclick = () => preview(v.at);
    return row(when(v.at), v, b);
  }));
  $("ver-none").hidden = j.versions.length > 0;
  return true;
}

const CHANGES = { renamed: "different name", moved: "different start", added: "not in the set now", artwork: "different artwork" };
async function preview(at) {
  const mine = ++seq;
  const j = await ask("/api/versions?at=" + at);
  if (mine !== seq || !dlg.open) return;
  if (!j.ok) { toast(j.error, { kind: "error" }); return; }
  shown = j;
  title.textContent = when(j.at);
  back.hidden = go.hidden = one.hidden = false;
  $("ver-intro").hidden = $("ver-none").hidden = list.hidden = true;
  go.disabled = j.same;
  const differ = j.tracks.filter(t => t.change).length;
  $("ver-sum").textContent = tracks(j.tracks.length) + ". " + (j.same ? "The same as now."
    : [differ ? differ + " differ from now" : "", j.gone ? tracks(j.gone) + " you have now " + (j.gone === 1 ? "isn't" : "aren't") + " in it" : ""]
      .filter(Boolean).join(", ") || "The tracks are the same as now; the details, cover or description differ.");
  $("ver-tracks").replaceChildren(...j.tracks.map(t => {
    const li = el("li", t.change ? "differs" : "");
    const name = el("span", "ver-name");
    name.append(el("b", null, t.artist || (t.title ? "Unknown artist" : "Unidentified")), t.title ? " " + t.title : "");
    li.append(el("span", "ver-time", t.time), name);
    if (t.change) li.append(el("span", "ver-change", CHANGES[t.change]));
    return li;
  }));
  one.scrollTop = 0;
  (go.disabled ? back : go).focus();
}

back.onclick = async () => { if (await showList()) (list.querySelector("button") || dlg.querySelector("[data-close]")).focus(); };
go.onclick = async () => {
  if (!shown) return;
  const at = shown.at;
  go.disabled = true;
  const j = await fetch("/api/versions/restore", { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify({ at }) })
    .then(r => r.json()).catch(() => ({ ok: false, error: "the editor did not answer" }));
  if (!j.ok) { go.disabled = false; toast(j.error, { kind: "error" }); return; }
  dlg.close();
  await load();
  toast("Back to " + when(at) + ". What you had is kept as a version.");
};
dlg.addEventListener("close", () => { seq++; shown = null; });
$("set-menu").onclick = () => openVersions();
