// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
// The page's language picker and packs, as built (node test_weblang.js DIR, with page.html and web_packs.c of
// fixtures/weblang), on a small stand-in for the browser's document.
'use strict';
const assert = require('assert'), fs = require('fs'), path = require('path'), vm = require('vm');
const zlib = require('zlib');
const dir = process.argv[2];
const page = fs.readFileSync(path.join(dir, 'page.html'), 'utf8');
const c = fs.readFileSync(path.join(dir, 'web_packs.c'), 'utf8');
const packs = {};
for (const m of c.matchAll(/\{"([^"]+)", p(\d+),/g)) {
  const bytes = c.match(new RegExp('p' + m[2] + '\\[\\] = \\{([^}]*)\\}'))[1].match(/\d+/g).map(Number);
  packs[m[1]] = zlib.gunzipSync(Buffer.from(bytes)).toString();
}
assert.deepStrictEqual(Object.keys(packs), ['/lang/xx.js', '/lang/yy.js']);
const pick = page.match(/<script>\n([^]*?)<\/script>/)[1];

class Text { constructor(v) { this.nodeValue = v; } }
class El {
  constructor(tag, attrs = {}, ...kids) {
    this.tag = tag; this.attrs = {}; this.kids = [];
    for (const k in attrs) this.attrs[k] = new Text(attrs[k]);
    kids.forEach(k => this.append(typeof k == 'string' ? new Text(k) : k));
  }
  append(k) { k.parentNode = this; this.kids.push(k); if (this.onappend) this.onappend(k); }
  after(k) { const p = this.parentNode; k.parentNode = p; p.kids.splice(p.kids.indexOf(this) + 1, 0, k); }
  closest(sel) {
    for (let e = this; e; e = e.parentNode)
      if (sel.split(',').includes(e.tag) || (e.translate === false && sel.includes('[translate=no]'))) return e;
    return null;
  }
  getAttributeNode(a) { return this.attrs[a]; }
  all() { return this.kids.flatMap(k => k instanceof El ? [k, ...k.all()] : [k]); }
  get text() { return this.all().filter(k => k instanceof Text).map(k => k.nodeValue).join('|'); }
}
class Select extends El { // a value with no option reads "", as in a browser
  constructor() { super('select'); this.v = ''; }
  add(o) { this.append(o); if (this.kids.length == 1) this.v = o.value; }
  set value(v) { this.v = this.kids.some(o => o.value == v) ? String(v) : ''; }
  get value() { return this.v; }
}

// The page opened: its static text, and one cell it draws with t() at each language change, one it writes once
function open(storage, {storageFails = false, bad = {}} = {}) {
  const b = {asked: [], waiting: [], events: 0, storage};
  const h1 = new El('h1', {}, 'RadioFoundry Gateway');
  b.nav = new El('a', {title: 'Zoom out (-)'}, '\n  Overview ');
  b.help = new El('p', {}, 'This board runs\n  no radio or SDR.');
  b.log = new El('pre', {}, 'Overview');
  b.empty = new El('h2', {}, 'Clock');
  b.drawn = new El('td', {}, '');
  b.once = new El('td', {}, '');
  const body = new El('body', {}, h1, b.nav, b.help, b.log, b.empty, b.drawn, b.once);
  const head = new El('head');
  head.onappend = s => { b.asked.push(s.src); b.waiting.push(s); };
  const on = [];
  b.w = {
    document: {
      body, head, documentElement: {lang: 'en'},
      createElement: t => t == 'select' ? new Select() : new El(t),
      querySelector: () => h1,
      querySelectorAll: s => body.all().filter(e => e instanceof El && e.attrs[s.slice(1, -1)]),
      createTreeWalker: () => {
        const l = body.all().filter(k => k instanceof Text); let i = -1;
        return {nextNode() { this.currentNode = l[++i]; return this.currentNode; }};
      },
      addEventListener: (_, f) => on.push(f),
      dispatchEvent: e => { assert.equal(e.type, 'rdof-langchange'); b.events++; on.forEach(f => f()); },
    },
    CustomEvent: class { constructor(type) { this.type = type; } },
    NodeFilter: {SHOW_TEXT: 4},
    Option: class extends El { constructor(name, value) { super('option', {}, name); this.value = value; } },
  };
  Object.defineProperty(b.w, 'localStorage', {get() { if (storageFails) throw new Error('denied'); return storage; }});
  b.w.window = b.w;
  vm.createContext(b.w);
  vm.runInContext(pick, b.w);
  b.t = s => b.w.rdofT ? b.w.rdofT(s) : s; // the page's t()
  const draw = () => { b.drawn.kids[0].nodeValue = '5 s' + b.t(' ago; ') + b.t('Channel') + b.t('nothing'); };
  b.w.document.addEventListener('rdof-langchange', draw);
  draw();
  b.sel = body.kids[1];
  b.pick = v => { b.sel.value = v; b.sel.onchange(); };
  b.load = (i = 0) => { // the i-th script waiting comes, or fails
    const [s] = b.waiting.splice(i, 1), src = s.src in bad ? bad[s.src] : packs[s.src];
    if (src == null) return s.onerror();
    try { vm.runInContext(src, b.w); } catch (e) {}
    s.onload();
  };
  b.texts = () => [b.nav.text, b.nav.attrs.title.nodeValue, b.help.text, b.log.text, b.empty.text, b.drawn.text];
  return b;
}
const EN = ['\n  Overview ', 'Zoom out (-)', 'This board runs\n  no radio or SDR.', 'Overview', 'Clock',
            '5 s ago; Channelnothing'];
const XX = ['\n  Övërvïëw ', 'Zööm öüt (-)', 'Thïs böärd rüns nö rädïö ör SDR.', 'Overview',
            'Clock', '5 s ägö; Çhännëlnothing'];

// English: the picker with each language by its own name, and no pack asked for
let b = open({});
assert.deepStrictEqual(b.sel.kids.map(o => [o.value, o.text]),
                       [['en', 'English'], ['xx', 'Tést <x>'], ['yy', 'Other']]);
assert.equal(b.sel.value, 'en');
assert.deepStrictEqual(b.asked, []);
assert.equal(b.w.rdofT, undefined);
assert.deepStrictEqual(b.texts(), EN);

// Picked: the pack loads, then the text changes and the choice is kept; the menu keeps its names
b.pick('xx');
assert.deepStrictEqual(b.asked, ['/lang/xx.js']);
assert.deepStrictEqual(b.texts(), EN);
assert.equal(b.storage.rdof_lang, undefined);
b.load();
assert.deepStrictEqual(b.texts(), XX);
assert.equal(b.storage.rdof_lang, 'xx');
assert.equal(b.w.document.documentElement.lang, 'xx');
assert.equal(b.events, 1);
assert.equal(b.w.rdofT('Log'), 'Log');                  // empty msgstr
assert.equal(b.w.rdofT('constructor'), 'constructor');
assert.equal(b.w.rdofT(undefined), undefined);

// Text written once with t() while translated, and static HTML added later (a component's), then English again
b.once.kids[0].nodeValue = b.t('Overview');
const late = new El('th', {}, 'Overview');
b.w.document.body.append(late);
b.w.rdofApplyLang();
assert.equal(late.text, 'Övërvïëw');
assert.equal(b.events, 1);
b.pick('en');
assert.deepStrictEqual(b.texts(), EN);
assert.equal(b.once.text, 'Overview');
assert.equal(late.text, 'Overview');
assert.equal(b.storage.rdof_lang, 'en');
assert.equal(b.w.document.documentElement.lang, 'en');

// Again: no second request. From one language to another: from the English, not translated twice
b.pick('xx');
assert.deepStrictEqual(b.asked, ['/lang/xx.js']);
assert.deepStrictEqual(b.texts(), XX);
b.pick('yy');
b.load();
assert.equal(b.nav.text, '\n  Channel ');
assert.equal(b.once.text, 'Channel');
assert.equal(b.help.text, EN[2]);
b.w.rdofApplyLang();
assert.equal(b.nav.text, '\n  Channel ');
b.pick('en');
assert.deepStrictEqual(b.texts(), EN);

// The page draws a cell again at each change: its English, though it reads like another word's translation, stays. A
// piece with spaces at its ends, in a node of its own, stays translated and goes back whole
b = open({});
const add = v => { const e = new El('td', {}, v); b.w.document.body.append(e); return e; };
const state = add('off'), other = add('no'), piece = add(' dropped, ');
b.w.document.addEventListener('rdof-langchange', () => {
  for (const [e, v] of [[state, b.t('off')], [other, 'no']]) { e.kids = []; e.append(new Text(v)); }
});
b.pick('xx');
b.load();
assert.deepStrictEqual([state.text, other.text, piece.text], ['no', 'no', ' drööped, ']);
piece.kids[0].nodeValue = b.t(' dropped, ');
b.w.rdofApplyLang();
assert.equal(piece.text, ' drööped, ');
b.pick('en');
assert.deepStrictEqual([state.text, other.text, piece.text], ['off', 'no', ' dropped, ']);
assert.equal(b.w.rdofT('constructor'), 'constructor');

// A kept choice loads by itself; one this image doesn't have, and storage that's refused, are English
b = open({rdof_lang: 'xx'});
assert.equal(b.sel.value, 'xx');
b.load();
assert.deepStrictEqual(b.texts(), XX);
for (const o of [open({rdof_lang: 'zz'}), open({}, {storageFails: true})]) {
  assert.equal(o.sel.value, 'en');
  assert.deepStrictEqual(o.asked, []);
}
b = open({}, {storageFails: true});
b.pick('xx');
b.load();
assert.deepStrictEqual(b.texts(), XX);

// A pack that doesn't come, or comes cut short: English, and the choice from before stays
for (const src of [null, packs['/lang/xx.js'].slice(0, -20)]) {
  b = open({rdof_lang: 'yy'}, {bad: {'/lang/xx.js': src}});
  b.load();
  b.pick('xx');
  b.load();
  assert.equal(b.sel.value, 'en');
  assert.deepStrictEqual(b.texts(), EN);
  assert.equal(b.storage.rdof_lang, 'yy');
}

// Changed one's mind before the pack came: the last pick wins, in whatever order they come
b = open({});
b.pick('xx');
b.pick('en');
b.load();
assert.deepStrictEqual(b.texts(), EN);
b.pick('xx');
assert.deepStrictEqual(b.texts(), XX);
b = open({});
b.pick('xx');
b.pick('yy');
b.load(1);
b.load(0);
assert.equal(b.nav.text, '\n  Channel ');
assert.equal(b.storage.rdof_lang, 'yy');
console.log('ok');
