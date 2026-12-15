"use strict";
/* Interface language.
 *
 * The interface is written in German and stays that way in the source; English
 * is a dictionary on top (i18n-en.js, German text -> English text). Two kinds
 * of text reach the page:
 *
 *  - Fixed text, in index.html or assigned by app.js as a whole string. It is
 *    translated where it lands: every element whose content is text and inline
 *    markup only (a "unit": a heading, a paragraph with a <b> in it, a button,
 *    an option) is looked up by its innerHTML with whitespace collapsed. A
 *    MutationObserver does the same for everything app.js inserts later, so
 *    app.js needs no change for fixed text.
 *  - Text with values in it. That goes through T("… {1} …", value) in app.js,
 *    since no fixed key can match it after the values are filled in.
 *
 * Text without an entry stays German. tools/i18n_check.py (make lint) lists
 * what is missing, so a new feature cannot quietly ship half-translated.
 */

const LANG = (() => {
  let v = null;
  try { v = localStorage.getItem("lang"); } catch { /* private mode */ }
  if (v === "de" || v === "en") return v;
  return /^de\b/i.test(navigator.language || "de") ? "de" : "en";
})();

const I18N_DICT = (LANG === "en" && typeof I18N_EN === "object") ? I18N_EN : null;

/* Look up one German text. Values are filled into {1}, {2}, … after the
   lookup, so English can put them in a different order. */
function T(key, ...args) {
  let s = (I18N_DICT && Object.prototype.hasOwnProperty.call(I18N_DICT, key)) ? I18N_DICT[key] : key;
  if (args.length) s = s.replace(/\{(\d+)\}/g, (m, n) => (n - 1 < args.length ? String(args[n - 1]) : m));
  return s;
}

/* German or English singular/plural: Tn(n, "Gerät", "Geräte"). The English
   forms come from the dictionary under the same two keys. */
function Tn(n, one, many) {
  return T(n === 1 ? one : many, n);
}

function i18nSetLang(v) {
  try { localStorage.setItem("lang", v); } catch { /* ignore */ }
  location.reload();
}

(() => {
  document.documentElement.lang = LANG;
  for (const sel of document.querySelectorAll(".lang-sel")) {
    sel.value = LANG;
    sel.addEventListener("change", () => i18nSetLang(sel.value));
  }
  if (!I18N_DICT) return;

  const INLINE = new Set(["B", "I", "EM", "STRONG", "CODE", "A", "SPAN", "SMALL",
    "KBD", "SUP", "SUB", "BR", "ABBR", "U", "S", "MARK", "Q", "TIME", "VAR", "WBR"]);
  const SKIP = new Set(["SCRIPT", "STYLE", "TEXTAREA", "INPUT"]);
  const ATTRS = ["title", "placeholder", "aria-label", "alt"];
  const norm = (s) => s.replace(/\s+/g, " ").trim();
  const has = (k) => Object.prototype.hasOwnProperty.call(I18N_DICT, k);
  /* Optional: collect what found no entry, for tools and for checking a page
     by hand: localStorage.setItem("i18n-debug", "1"), then window.i18nMissing. */
  let debug = false;
  try { debug = localStorage.getItem("i18n-debug") === "1"; } catch { /* ignore */ }
  const missing = new Set();
  window.i18nMissing = missing;
  const german = /[äöüßÄÖÜ]|\b(der|die|das|und|nicht|ist|ein|eine|mit|für|von|auf|wird|oder|kein|keine|noch|nur|bei|aus|zu|im|den|dem|des)\b/;
  const miss = (k) => { if (debug && german.test(k)) missing.add(k); };

  /* A unit: text and inline elements only, with some text in it. */
  function inlineOnly(el) {
    for (const c of el.children) {
      if (!INLINE.has(c.tagName.toUpperCase()) || !inlineOnly(c)) return false;
    }
    return true;
  }
  const isUnit = (el) => inlineOnly(el) && el.textContent.trim() !== "";

  function attrs(el) {
    for (const a of ATTRS) {
      const v = el.getAttribute(a);
      if (v && v.trim()) {
        const k = norm(v);
        if (has(k)) { if (I18N_DICT[k] !== v) el.setAttribute(a, I18N_DICT[k]); }
        else miss(k);
      }
    }
  }

  function walk(el) {
    if (el.nodeType !== 1 || SKIP.has(el.tagName.toUpperCase()) || el.getAttribute("translate") === "no") return;
    attrs(el);
    if (isUnit(el)) {
      const k = norm(el.innerHTML);
      if (has(k)) {
        if (el.innerHTML !== I18N_DICT[k]) el.innerHTML = I18N_DICT[k];
        for (const c of el.querySelectorAll("*")) attrs(c);
        return;
      }
      /* A unit that misses as a whole may still hold translatable pieces,
         e.g. a status line "<b>MQTT</b> getrennt" built from parts. */
      const tk = norm(el.textContent);
      if (tk !== k && has(tk) && !el.children.length) { el.textContent = I18N_DICT[tk]; return; }
      miss(k);
    }
    for (const n of [...el.childNodes]) {
      if (n.nodeType === 3) {
        const k = norm(n.nodeValue);
        if (!k) continue;
        if (has(k)) {
          const v = n.nodeValue.replace(/\S[\s\S]*\S|\S/, I18N_DICT[k]);
          if (v !== n.nodeValue) n.nodeValue = v;
        } else if (!isUnit(el)) miss(k);
      } else if (n.nodeType === 1) {
        walk(n);
      }
    }
  }

  walk(document.body);
  document.title = T(document.title);

  const pending = new Set();
  let queued = false;
  const flush = () => {
    queued = false;
    const els = [...pending];
    pending.clear();
    for (const el of els) if (el.isConnected) walk(el);
  };
  new MutationObserver((list) => {
    for (const m of list) {
      const el = m.type === "characterData" ? m.target.parentElement : m.target;
      if (el) pending.add(el);
    }
    if (!queued) { queued = true; queueMicrotask(flush); }
  }).observe(document.body, { subtree: true, childList: true, characterData: true, attributes: true, attributeFilter: ATTRS });

  for (const fn of ["alert", "confirm", "prompt"]) {
    const orig = window[fn].bind(window);
    window[fn] = (msg, ...rest) => orig(typeof msg === "string" && has(norm(msg)) ? I18N_DICT[norm(msg)] : msg, ...rest);
  }
})();
