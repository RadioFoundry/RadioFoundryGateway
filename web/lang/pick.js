// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
// The language picker. tools/i18n.py puts it in the page, before its first script, when the image carries a pack:
// after the heading, English and each pack. The choice is localStorage.rdof_lang ("en" by default). A pack
// (/lang/<code>.js, run.js and the catalog's text) loads when its language is picked; one that doesn't load leaves
// the page in English.
(() => {
  const sel = document.createElement('select');
  for (const [code, name] of [['en', 'English'], ...LANGS]) sel.add(new Option(name, code));
  const use = (code, keep) => {
    const done = () => {
      if (sel.value != code) return; // another was picked meanwhile
      if (!(window.rdofUse ? rdofUse(code) : code == 'en')) { sel.value = 'en'; return use('en'); }
      if (keep) try { localStorage.rdof_lang = code; } catch (e) {}
    };
    if (code == 'en' || window.rdofUse && rdofUse(code, 1)) return done();
    const s = document.createElement('script');
    s.src = '/lang/' + code + '.js';
    s.onload = s.onerror = done;
    document.head.append(s);
  };
  sel.title = 'Language';
  sel.translate = false;
  sel.onchange = () => use(sel.value, 1);
  document.querySelector('h1').after(sel);
  let was;
  try { was = localStorage.rdof_lang; } catch (e) {}
  sel.value = was;
  if (sel.value != was) sel.value = 'en'; // none kept, or a language this image doesn't have
  use(sel.value);
})();
