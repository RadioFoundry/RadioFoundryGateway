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
  const packs = {en: ['en', {}]};
  const was = new WeakMap(); // a node: [its English, the translation written there]
  const said = new Map();    // what rdofT gave: its English, for text the page wrote and doesn't draw again
  let table = {};
  window.rdofPack = (code, tag, t) => { packs[code] = [tag, Object.assign(Object.create(null), t)]; };
  window.rdofT = s => {
    const r = table[s];
    if (r == null) return s;
    said.set(r.trim(), s.trim());
    return r;
  };
  const node = n => {
    const now = n.nodeValue, old = was.get(n), [, lead, text, trail] = now.match(/^(\s*)([^]*?)(\s*)$/);
    if (!text) return;
    const en = old && old[1] == now ? old[0] : said.has(text) ? lead + said.get(text) + trail : now;
    const r = table[en.trim().replace(/\s+/g, ' ')], to = r == null ? en : lead + r + trail;
    was.set(n, [en, to]);
    if (to != now) n.nodeValue = to;
  };
  window.rdofApplyLang = () => {
    const w = document.createTreeWalker(document.body, NodeFilter.SHOW_TEXT);
    while (w.nextNode())
      if (!w.currentNode.parentNode.closest('script,style,textarea,pre,[translate=no]')) node(w.currentNode);
    for (const a of ['title', 'placeholder'])
      for (const e of document.querySelectorAll('[' + a + ']')) node(e.getAttributeNode(a));
  };
  window.rdofUse = (code, ask) => {
    if (!packs[code] || ask) return !!packs[code];
    [document.documentElement.lang, table] = packs[code];
    document.dispatchEvent(new CustomEvent('rdof-langchange'));
    rdofApplyLang();
    return true;
  };
}
