// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
// The page's translations. tools/i18n.py puts it at the head of each pack, before the pack's own
// rdofPack(code, tag, {English: translation}); the first pack to load sets it up. For the page and its scripts:
//   rdofT(s)          the translation of s, or s
//   rdofApplyLang()   translate the text nodes, titles and placeholders on the page (after adding static HTML)
//   rdof-langchange   an event on document: the language changed, draw again
// For pick.js: rdofUse(code) switches ("en": back to the English), false when that pack isn't loaded; with a second
// argument it only says whether it's loaded.
if (!window.rdofPack) {
  const packs = {en: ['en', Object.create(null)]};
  const was = new WeakMap(); // a node: [its English, the translation written there]
  const said = new Map();    // what rdofT gave in this language, spaces and all: its English
  let table = packs.en[1];
  window.rdofPack = (code, tag, t) => { packs[code] = [tag, Object.assign(Object.create(null), t)]; };
  window.rdofT = s => {
    const r = table[s];
    if (r == null) return s;
    said.set(r, s);
    return r;
  };
  const node = (n, note) => {
    const now = n.nodeValue, old = was.get(n), [, lead, text, trail] = now.match(/^(\s*)([^]*?)(\s*)$/);
    if (!text || old && old[1] == now && note) return;
    const known = old && old[1] == now, by = known ? null : said.get(now) ?? (said.has(text) ? lead + said.get(text) + trail : null);
    if (by != null) was.set(n, [by, now]); // rdofT's own: right as it is in this language
    if (by != null || note) return;
    const en = known ? old[0] : now;
    const r = table[en] ?? table[en.trim().replace(/\s+/g, ' ')], to = r == null ? en : r == table[en] ? r : lead + r + trail;
    was.set(n, [en, to]);
    if (to != now) n.nodeValue = to;
  };
  const walk = note => {
    const w = document.createTreeWalker(document.body, NodeFilter.SHOW_TEXT);
    while (w.nextNode())
      if (!w.currentNode.parentNode.closest('script,style,textarea,pre,[translate=no]')) node(w.currentNode, note);
    for (const a of ['title', 'placeholder'])
      for (const e of document.querySelectorAll('[' + a + ']')) node(e.getAttributeNode(a), note);
  };
  window.rdofApplyLang = () => walk();
  window.rdofUse = (code, ask) => {
    if (!packs[code] || ask) return !!packs[code];
    walk(1); // note the English of what rdofT gave and the page may not draw again, while it's known
    said.clear();
    [document.documentElement.lang, table] = packs[code];
    document.dispatchEvent(new CustomEvent('rdof-langchange'));
    rdofApplyLang();
    return true;
  };
}
