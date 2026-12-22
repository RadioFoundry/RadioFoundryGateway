# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
"""tools/i18n.py: catalogs read and refused, the packs and the page made from them, and the repo's own catalogs."""
import gzip
import json
import os
import re
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import i18n  # noqa: E402

HEAD = 'msgid ""\nmsgstr ""\n"Language: xx\\n"\n"X-Language-Name: Test\\n"\n\n'


class Catalogs(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.dir.cleanup)

    def po(self, text, name="xx.po"):
        path = os.path.join(self.dir.name, name)
        with open(path, "wb") as f:
            f.write(text if isinstance(text, bytes) else text.encode("utf-8"))
        return path

    def table(self, body):
        """The pack's table for a catalog with this body"""
        js = gzip.decompress(i18n.pack(i18n.catalog(self.po(HEAD + body)))).decode("utf-8")
        m = re.search(r'\nrdofPack\("xx","xx",(\{.*\})\);\n$', js)
        return json.loads(m.group(1))

    def refused(self, text, why, name="xx.po"):
        with self.assertRaises(i18n.I18nError) as e:
            i18n.catalog(self.po(text, name))
        self.assertIn(why, str(e.exception))

    def test_strings(self):
        self.assertEqual(self.table('msgid " ago; "\nmsgstr "前；"\n'), {" ago; ": "前；"})
        self.assertEqual(self.table(r'msgid "a \"b\" \\n\n\tc"' '\n' r'msgstr "\\\"\t"' '\n'),
                         {'a "b" \\n\n\tc': '\\"\t'})
        self.assertEqual(self.table('msgid ""\n"one "\n"two"\nmsgstr ""\n"un "\n"deux"\n'), {"one two": "un deux"})
        self.assertEqual(self.table("msgid \"it's\"\r\nmsgstr \"c'est\"\r\n"), {"it's": "c'est"})

    def test_left_out(self):
        self.assertEqual(self.table('msgid "a"\nmsgstr ""\n\n#, c-format, fuzzy\nmsgid "b"\nmsgstr "B"\n\n'
                                    '#. note\n#: file.html\nmsgid "c"\nmsgstr "C"\n\nmsgid "same"\nmsgstr "same"\n'
                                    '\n#~ msgid "old"\n#~ msgstr "OLD"\n'), {"c": "C"})

    def test_bad_entries(self):
        for body, why in (('msgid "a"\nmsgstr "1"\n\nmsgid "a"\nmsgstr "2"\n', "is there already, on line 6"),
                          ('msgid "a"\nmsgstr "x\n', "quoted string"),
                          ('msgid "a"\nmsgstr "x" y\n', "quoted string"),
                          ('msgid "a"\nmsgstr "x"y"\n', "quoted string"),
                          ('msgid "a"\nmsgstr "\\q"\n', "unknown escape"),
                          ('msgid "a"\n', "has no msgstr"),
                          ('msgid "a"\nmsgid "b"\nmsgstr "x"\n', "has no msgstr"),
                          ('msgid "a"\nmsgstr "x"\nmsgstr "y"\n', "without a msgid"),
                          ('msgctxt "K"\nmsgid "a"\nmsgstr "x"\n', "msgctxt isn't supported"),
                          ('msgid "a"\nmsgid_plural "b"\nmsgstr[0] "x"\n', "msgid_plural isn't supported"),
                          ("'a': 'b',\n", "can't read"),
                          ('msgid " "\nmsgstr "x"\n', "no English"),
                          ('msgid "a"\nmsgstr "<b>x"\n', "can't add"),
                          ):
            with self.subTest(body=body):
                self.refused(HEAD + body, why)

    def test_bad_files(self):
        self.refused(HEAD, "language code", "Chinese.po")
        self.refused(HEAD, "language code", "en.po")
        self.refused(HEAD, "Language: yy", "yy.po")
        self.refused('msgid "a"\nmsgstr "b"\n', "Language: xx")
        self.refused(HEAD.replace("X-Language-Name", "Name"), "X-Language-Name")
        self.refused("", "Language: xx")
        self.refused(HEAD.encode() + b'msgid "a"\nmsgstr "\xff"\n', "utf-8")
        with self.assertRaises(i18n.I18nError):
            i18n.catalog(os.path.join(self.dir.name, "zz.po"))

    def test_region(self):
        cat = i18n.catalog(self.po(HEAD.replace(": xx", ": xx_YY")))
        self.assertEqual(cat[:3], ("xx", "xx-YY", "Test"))

    def test_page(self):
        cats = [i18n.catalog(self.po(HEAD.replace("Test", "</script>")))]
        page = i18n.with_picker("<body><h1>x</h1><script>1</script></body>", cats)
        self.assertEqual(page.count("</script>"), 2)
        self.assertIn('["xx","\\u003c/script>"]', page)
        self.assertNotIn("LANGS", page)
        for bad in ("<h1></h1><script>", "<body><script></script><h1>", "<body><h1></h1>"):
            with self.assertRaises(i18n.I18nError):
                i18n.with_picker(bad, cats)

    def test_missing(self):
        path = os.path.join(self.dir.name, "xx.po")
        text = i18n.missing(path)
        self.assertEqual(i18n.missing(self.po("")), text)  # tools/i18n.py --missing xx.po >> xx.po
        path = self.po(text.replace("NAME", "Test"))
        msgids = [e[0] for e in i18n.catalog(path)[3]]
        for s in ("Overview", "Zoom out (-)", "This board runs no radio or SDR.", "Wi-Fi networks"):
            self.assertIn(s, msgids)
        self.assertEqual(i18n.missing(path), "")

    def test_repo_catalogs(self):
        self.assertEqual(i18n.main(["--check"]), 0)


if __name__ == "__main__":
    unittest.main()
