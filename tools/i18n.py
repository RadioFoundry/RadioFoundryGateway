#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
"""The web page's translations (docs/translating.md): a JSON catalog a language, web/lang/<code>.json, with the
English as the key. The languages are the catalogs that exist.

    tools/i18n.py --check [FILE.json...]  exit 1 when a catalog can't be built; also says what isn't there or translated and what
                                          the pages no longer hold (shown in English, or unused: no error). By default
                                          every catalog
    tools/i18n.py --update FILE.json      add the pages' text the catalog doesn't have, not translated yet; a new file
                                          is made. Text a page puts together at run time can escape it
    tools/i18n.py --build PAGE OUT.html OUT.c FILE.json...
                                          the page with the language picker, and the packs' C table (packs.cmake)

A pack is a gzipped script, run.js and the catalog's text. An entry with an empty translation is left out: the page
shows its English. It runs on Python 3.5 (the Pluto's build container)."""
import gzip
import html.parser
import io
import json
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WEB = os.path.join(ROOT, "web")
LANG_DIR = os.path.join(WEB, "lang")
PAGES = [os.path.join(WEB, "index.html"), os.path.join(WEB, "mini.html")]
SCRIPTS = [os.path.join(ROOT, "components", "netclock", "web", "netclock.js"),
           os.path.join(ROOT, "components", "wifilist", "web", "wifilist.js")]
CODE = re.compile(r"[a-z]{2,3}(_[A-Za-z]{2,4})?$")
HEAD = ("_language", "_name")   # a catalog's own keys
ESC = {"n": "\n", "t": "\t", "r": "\r", "\\": "\\", '"': '"'}


class I18nError(Exception):
    pass


def read(path):
    try:
        with io.open(path, encoding="utf-8-sig") as f:
            return f.read()
    except (OSError, UnicodeDecodeError) as e:
        raise I18nError("%s: %s" % (path, e))


# ---------------------------------------------------------------------------------------------------------------
# Catalogs

def read_json(path):
    """[(key, value)] of a catalog, in its order: one object of strings, each key once"""
    def pairs(items):
        seen = set()
        for k, _ in items:
            if k in seen:
                raise I18nError("%s: %r is there twice" % (path, k))
            seen.add(k)
        return tuple(items)
    try:
        items = json.loads(read(path), object_pairs_hook=pairs)
    except ValueError as e:
        raise I18nError("%s: %s" % (path, e))
    if not isinstance(items, tuple):
        raise I18nError("%s: a catalog is one object: {\"English\": \"translation\", ...}" % path)
    for k, v in items:
        if not isinstance(v, str):
            raise I18nError("%s: %r: a translation is a string" % (path, k))
    return list(items)


def catalog(path):
    """A catalog, checked: (code, the page's lang tag, the language's own name, [(English, translation)])"""
    code = os.path.splitext(os.path.basename(path))[0]
    items = read_json(path)
    head = dict(i for i in items if i[0] in HEAD)
    entries = [i for i in items if i[0] not in HEAD]
    if not CODE.match(code) or code == "en":
        raise I18nError("%s: a catalog's name is its language code: zh.json, pt_BR.json" % path)
    lang, name = head.get("_language", ""), head.get("_name", "")
    if not CODE.match(lang) or lang.split("_")[0] != code.split("_")[0]:
        raise I18nError('%s: it needs "_language": "%s"' % (path, code))
    if not name:
        raise I18nError('%s: it needs "_name", the language\'s own name' % path)
    for en, text in entries:
        if not en.strip():
            raise I18nError("%s: an entry with no English" % path)
        if "<" in text and "<" not in en:
            raise I18nError("%s: %r: a translation can't add \"<\" (the page may read it as HTML)" % (path, en))
    return code, lang.replace("_", "-"), name, entries


# ---------------------------------------------------------------------------------------------------------------
# The packs

def script(name):
    """A script of the lang folder without its comment lines and indentation"""
    lines = [ln.strip() for ln in read(os.path.join(LANG_DIR, name)).splitlines()]
    return "\n".join(re.sub(r"\s+// .*$", "", ln) for ln in lines if ln and not ln.startswith("//")) + "\n"


def to_json(v):
    return json.dumps(v, ensure_ascii=False, separators=(",", ":"))


def table(entries):
    """The pack's object, in the catalog's order: what's translated and differs from the English"""
    return "{" + ",".join(to_json(k) + ":" + to_json(v) for k, v in entries if v and v != k) + "}"


def pack(cat):
    code, tag, _, entries = cat
    js = script("run.js") + "rdofPack(%s,%s,%s);\n" % (to_json(code), to_json(tag), table(entries))
    out = io.BytesIO()
    with gzip.GzipFile(filename="", mode="wb", compresslevel=9, fileobj=out, mtime=0) as f:
        f.write(js.encode("utf-8"))
    return out.getvalue()


def with_picker(page, cats):
    at = page.find("<script", page.find("<body"))
    if "<body" not in page or at < 0 or "<h1" not in page[:at]:
        raise I18nError("the page needs a <body> with an <h1> before its first <script>")
    langs = to_json([[c[0], c[2]] for c in cats]).replace("<", "\\u003c")
    return page[:at] + "<script>\n" + script("pick.js").replace("LANGS", langs) + "</script>\n" + page[at:]


def build(page, out_page, out_c, paths):
    cats = [catalog(p) for p in paths]
    text = with_picker(read(page), cats)
    c = ["// Generated by tools/i18n.py; do not edit.", '#include "rdof/webpacks.h"']
    rows = []
    for i, cat in enumerate(cats):
        gz = bytearray(pack(cat))
        c.append("static const uint8_t p%d[] = {" % i)
        c += ["    " + "".join("%d," % b for b in gz[k:k + 24]) for k in range(0, len(gz), 24)] + ["};"]
        rows.append('    {"/lang/%s.js", p%d, sizeof p%d},' % (cat[0], i, i))
    c += ["const rdof_web_pack_t rdof_web_packs[] = {"] + rows + ["    {NULL, NULL, 0}};"]
    for path, s in ((out_page, text), (out_c, "\n".join(c) + "\n")):
        with io.open(path, "w", encoding="utf-8", newline="\n") as f:
            f.write(s)


# ---------------------------------------------------------------------------------------------------------------
# What the pages say

class Static(html.parser.HTMLParser):
    """The text, titles and placeholders of a page's HTML, as run.js reads them"""
    def __init__(self):
        html.parser.HTMLParser.__init__(self, convert_charrefs=True)
        self.out, self.skip, self.body = [], None, False

    def handle_starttag(self, tag, attrs):
        self.body = self.body or tag == "body"
        if self.skip is None and tag in ("script", "style", "textarea", "pre"):
            self.skip = tag
        self.out += [" ".join(v.split()) for k, v in attrs if k in ("title", "placeholder") and v]

    def handle_endtag(self, tag):
        if tag == self.skip:
            self.skip = None

    def handle_data(self, data):
        if self.body and self.skip is None:
            self.out.append(" ".join(data.split()))


CALL = re.compile(r"""(?<![\w.$])(?:t|L|rdofT)\(\s*('(?:[^'\\\n]|\\.)*'|"(?:[^"\\\n]|\\.)*")\s*\)""")


def js_text(s):
    return re.sub(r"\\(.)", lambda m: ESC.get(m.group(1), m.group(1)), s)


def said():
    """The text of the pages found in their HTML and their t('...') and L('...') calls, in order, each once"""
    found = []
    for path in PAGES + SCRIPTS:
        src = read(path)
        if path in PAGES:
            p = Static()
            p.feed(src)
            found += p.out
        else:  # a component's own HTML
            for m in re.finditer(r"\.innerHTML = `(<[^`$]*)`", src):
                p = Static()
                p.feed("<body>" + m.group(1))
                found += p.out
        found += [js_text(m.group(1)[1:-1]) for m in CALL.finditer(src)]
    found += [js_text(s) for s in re.findall(r"\.title = '((?:[^'\\\n]|\\.)*)'", read(os.path.join(LANG_DIR, "pick.js")))]
    out = []
    for s in found:
        if re.search(r"[A-Za-z]", s) and s not in out:
            out.append(s)
    return out


def update(path):
    """The pages' text the catalog lacks added at its end, as the file is written: a string a line"""
    items = read_json(path) if os.path.exists(path) else []
    if not items:
        items = [("_language", os.path.splitext(os.path.basename(path))[0]), ("_name", "")]
    have = {k for k, _ in items}
    items += [(s, "") for s in said() if s not in have]
    rows = [" %s: %s" % (json.dumps(k, ensure_ascii=False), json.dumps(v, ensure_ascii=False)) for k, v in items]
    with io.open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("{\n" + ",\n".join(rows) + "\n}\n")


def check(paths):
    files = PAGES + SCRIPTS + [os.path.join(LANG_DIR, "pick.js")]
    flat = " ".join(" ".join(js_text(read(p)) for p in files).split())
    for path in paths:
        code, _, name, entries = catalog(path)
        have = {k for k, _ in entries}
        notes = [("not in the catalog (--update adds it)", [s for s in said() if s not in have]),
                 ("not translated", [k for k, v in entries if not v]),
                 ("not in the pages", [k for k, _ in entries if " ".join(k.split()) not in flat])]
        print("%s (%s): %d entries, a pack of %d bytes" % (code, name, len(entries), len(pack(catalog(path)))))
        for what, keys in notes:
            for k in keys:
                print("    %s: %r" % (what, k))


def main(argv):
    try:
        if argv[:1] == ["--check"]:
            names = sorted(f for f in os.listdir(LANG_DIR) if f.endswith(".json"))
            check(argv[1:] or [os.path.join(LANG_DIR, f) for f in names])
        elif argv[:1] == ["--update"] and len(argv) == 2:
            update(argv[1])
        elif argv[:1] == ["--build"] and len(argv) > 4:
            build(argv[1], argv[2], argv[3], argv[4:])
        else:
            sys.stderr.write(__doc__ + "\n")
            return 2
    except I18nError as e:
        sys.stderr.write("i18n.py: %s\n" % e)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
