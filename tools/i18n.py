#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
"""The web page's translations (docs/translating.md): a gettext catalog a language, esp_idf/main/web/lang/<code>.po,
with the English as the key (msgid). The languages are the catalogs that exist.

    tools/i18n.py --check [FILE.po...]    exit 1 when a catalog can't be built; also says what isn't translated, what
                                          is marked fuzzy and what the pages no longer hold (all shown in English, or
                                          unused: no error). By default every catalog
    tools/i18n.py --missing FILE.po       the pages' text the catalog doesn't have, as entries to append to it (>>; the
                                          header first when it's new or empty). Text a page puts together at run time
                                          can escape it
    tools/i18n.py --build PAGE OUT.html OUT.c FILE.po...
                                          the page with the language picker, and the packs' C table (packs.cmake)

A pack is a gzipped script, run.js and the catalog's text. An entry with an empty msgstr or marked fuzzy is left out:
the page shows its English. It runs on Python 3.5 (the Pluto's build container)."""
import gzip
import html.parser
import io
import json
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WEB = os.path.join(ROOT, "esp_idf", "main", "web")
LANG_DIR = os.path.join(WEB, "lang")
PAGES = [os.path.join(WEB, "index.html"), os.path.join(WEB, "mini.html")]
SCRIPTS = [os.path.join(ROOT, "components", "netclock", "web", "netclock.js"),
           os.path.join(ROOT, "components", "wifilist", "web", "wifilist.js")]
CODE = re.compile(r"[a-z]{2,3}(_[A-Za-z]{2,4})?$")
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

def unquote(s, where):
    if not re.match(r'"(?:[^"\\]|\\.)*"$', s):
        raise I18nError("%s: expected one quoted string (a quote inside it is \\\")" % where)

    def esc(m):
        if m.group(1) not in ESC:
            raise I18nError("%s: unknown escape \\%s" % (where, m.group(1)))
        return ESC[m.group(1)]
    return re.sub(r"\\(.)", esc, s[1:-1])


def read_po(path):
    """(headers, [(msgid, msgstr, fuzzy)]) of a catalog, in its order"""
    entries, lines = [], {}
    cur = field = None
    fuzzy = False

    def end(where):
        if cur is None:
            return
        if "msgstr" not in cur:
            raise I18nError("%s: %r has no msgstr" % (where, cur["msgid"]))
        first = lines.setdefault(cur["msgid"], cur["line"])
        if first != cur["line"]:
            raise I18nError("%s:%d: %r is there already, on line %d" % (path, cur["line"], cur["msgid"], first))
        entries.append((cur["msgid"], cur["msgstr"], cur["fuzzy"]))

    n = 0
    for n, line in enumerate(read(path).splitlines(), 1):
        where = "%s:%d" % (path, n)
        s = line.strip()
        if s.startswith("#"):
            if s.startswith("#,") and "fuzzy" in re.split(r"[,\s]+", s):
                fuzzy = True
            continue
        if not s:
            continue
        m = re.match(r"(\w+(?:\[\d+\])?)\s*(\".*)$", s)
        if m and m.group(1) == "msgid":
            end(where)
            cur = {"msgid": unquote(m.group(2), where), "line": n, "fuzzy": fuzzy}
            field, fuzzy = "msgid", False
        elif m and m.group(1) == "msgstr":
            if cur is None or field != "msgid":
                raise I18nError("%s: msgstr without a msgid" % where)
            field = "msgstr"
            cur[field] = unquote(m.group(2), where)
        elif m:
            raise I18nError("%s: %s isn't supported (the English is the key: msgid and msgstr only)"
                            % (where, m.group(1)))
        elif s.startswith('"') and field:
            cur[field] += unquote(s, where)
        else:
            raise I18nError("%s: can't read %r" % (where, s))
    end("%s:%d" % (path, n))
    headers = {}
    if entries and entries[0][0] == "":
        for h in entries.pop(0)[1].split("\n"):
            k, colon, v = h.partition(":")
            if colon:
                headers[k.strip()] = v.strip()
    return headers, entries


def catalog(path):
    """A catalog, checked: (code, the page's lang tag, the language's own name, entries)"""
    code = os.path.splitext(os.path.basename(path))[0]
    headers, entries = read_po(path)
    if not CODE.match(code) or code == "en":
        raise I18nError("%s: a catalog's name is its language code: zh.po, pt_BR.po" % path)
    lang, name = headers.get("Language", ""), headers.get("X-Language-Name", "")
    if not CODE.match(lang) or lang.split("_")[0] != code.split("_")[0]:
        raise I18nError('%s: the header needs "Language: %s\\n"' % (path, code))
    if not name:
        raise I18nError('%s: the header needs "X-Language-Name: ...\\n", the language\'s own name' % path)
    for msgid, msgstr, _ in entries:
        if not msgid.strip():
            raise I18nError("%s: an entry with no English" % path)
        if "<" in msgstr and "<" not in msgid:
            raise I18nError("%s: %r: a translation can't add \"<\" (the page may read it as HTML)" % (path, msgid))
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
    return "{" + ",".join(to_json(k) + ":" + to_json(v) for k, v, fuzzy in entries if v and not fuzzy and v != k) + "}"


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
        self.out += [v for k, v in attrs if k in ("title", "placeholder") and v]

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
    out = []
    for s in found:
        if re.search(r"[A-Za-z]", s) and s not in out:
            out.append(s)
    return out


def quote(s):
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n").replace("\t", "\\t") + '"'


HEADER = """# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# The web page's text in NAME (docs/translating.md). An empty msgstr shows the English.
msgid ""
msgstr ""
"Project-Id-Version: RadioFoundry Gateway\\n"
"Language: CODE\\n"
"X-Language-Name: NAME\\n"
"MIME-Version: 1.0\\n"
"Content-Type: text/plain; charset=UTF-8\\n"
"Content-Transfer-Encoding: 8bit\\n"
"""


def missing(path):
    have = set()
    out = ""
    if os.path.exists(path) and os.path.getsize(path):
        have = {e[0] for e in read_po(path)[1]}
    else:
        out = HEADER.replace("CODE", os.path.splitext(os.path.basename(path))[0])
    return out + "".join("\nmsgid %s\nmsgstr \"\"\n" % quote(s) for s in said() if s not in have)


def check(paths):
    flat = " ".join(" ".join(js_text(read(p)) for p in PAGES + SCRIPTS).split())
    for path in paths:
        code, _, name, entries = catalog(path)
        notes = [("not translated", [k for k, v, _ in entries if not v]),
                 ("marked fuzzy", [k for k, v, fuzzy in entries if v and fuzzy]),
                 ("not in the pages", [k for k, _, _ in entries if " ".join(k.split()) not in flat])]
        print("%s (%s): %d entries, a pack of %d bytes" % (code, name, len(entries), len(pack(catalog(path)))))
        for what, keys in notes:
            for k in keys:
                print("    %s: %r" % (what, k))


def main(argv):
    try:
        if argv[:1] == ["--check"]:
            names = sorted(f for f in os.listdir(LANG_DIR) if f.endswith(".po"))
            check(argv[1:] or [os.path.join(LANG_DIR, f) for f in names])
        elif argv[:1] == ["--missing"] and len(argv) == 2:
            sys.stdout.buffer.write(missing(argv[1]).encode("utf-8"))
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
