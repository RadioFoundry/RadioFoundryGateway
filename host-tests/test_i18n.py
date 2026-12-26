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

HEAD = '"_language": "xx", "_name": "Test"'


class Catalogs(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.dir.cleanup)

    def file(self, text, name="xx.json"):
        path = os.path.join(self.dir.name, name)
        with open(path, "wb") as f:
            f.write(text if isinstance(text, bytes) else text.encode("utf-8"))
        return path

    def catalog(self, body, name="xx.json", head=HEAD):
        return self.file("{" + head + body + "}", name)

    def table(self, body):
        """The pack's table for a catalog with this body"""
        js = gzip.decompress(i18n.pack(i18n.catalog(self.catalog(body)))).decode("utf-8")
        m = re.search(r'\nrdofPack\("xx","xx",(\{.*\})\);\n$', js)
        return json.loads(m.group(1))

    def refused(self, path, why):
        with self.assertRaises(i18n.I18nError) as e:
            i18n.catalog(path)
        self.assertIn(why, str(e.exception))

    def test_strings(self):
        self.assertEqual(self.table(', " ago; ": "前；"'), {" ago; ": "前；"})
        self.assertEqual(self.table(r', "a \"b\" \\n\n\tc": "\\\"\t"'), {'a "b" \\n\n\tc': '\\"\t'})

    def test_left_out(self):
        self.assertEqual(self.table(', "a": "", "c": "C", "same": "same"'), {"c": "C"})

    def test_bad_entries(self):
        for body, why in ((', "a": "1", "a": "2"', "'a' is there twice"),
                          (', "_name": "x"', "'_name' is there twice"),
                          (', "a": "x', "line 1"),
                          (', "a": "x",', "line 1"),
                          (', "a": 1', "a translation is a string"),
                          (', "a": {"b": "x"}', "a translation is a string"),
                          (', " ": "x"', "no English"),
                          (', "a": "<b>x"', "can't add"),
                          ):
            with self.subTest(body=body):
                self.refused(self.catalog(body), why)

    def test_bad_files(self):
        self.refused(self.catalog("", "Chinese.json"), "language code")
        self.refused(self.catalog("", "en.json"), "language code")
        self.refused(self.catalog("", "yy.json"), '"_language": "yy"')
        self.refused(self.catalog("", head='"a": "b"'), '"_language": "xx"')
        self.refused(self.catalog("", head='"_language": "xx"'), "_name")
        self.refused(self.catalog("", head='"_language": "xx", "_name": ""'), "_name")
        self.refused(self.file(""), "line 1")
        for text in ("[]", '["ab"]', '"a"', "null"):
            self.refused(self.file(text), "one object")
        self.refused(self.file(b'{"a": "\xff"}'), "utf-8")
        with self.assertRaises(i18n.I18nError):
            i18n.catalog(os.path.join(self.dir.name, "zz.json"))

    def test_region(self):
        cat = i18n.catalog(self.catalog("", head=HEAD.replace('"xx"', '"xx_YY"')))
        self.assertEqual(cat[:3], ("xx", "xx-YY", "Test"))

    def test_page(self):
        cats = [i18n.catalog(self.catalog("", head=HEAD.replace("Test", "</script>")))]
        page = i18n.with_picker("<body><h1>x</h1><script>1</script></body>", cats)
        self.assertEqual(page.count("</script>"), 2)
        self.assertIn('["xx","\\u003c/script>"]', page)
        self.assertNotIn("LANGS", page)
        for bad in ("<h1></h1><script>", "<body><script></script><h1>", "<body><h1></h1>"):
            with self.assertRaises(i18n.I18nError):
                i18n.with_picker(bad, cats)

    def test_update(self):
        path = os.path.join(self.dir.name, "xx.json")
        i18n.update(path)
        self.refused(path, "_name")     # for the translator to fill in
        with open(path, encoding="utf-8") as f:
            text = f.read().replace('"_name": ""', '"_name": "Test"')
        entries = i18n.catalog(self.file(text))[3]
        self.assertEqual({v for _, v in entries}, {""})
        for s in ("Overview", "Zoom out (-)", "This board runs no radio or SDR.", "Wi-Fi networks", "Language"):
            self.assertIn(s, [k for k, _ in entries])
        i18n.update(path)
        with open(path, encoding="utf-8") as f:
            self.assertEqual(f.read(), text)
        # what's there stays, in its order; the rest follows
        i18n.update(self.catalog(', "gone": "x", "Overview": "Öv"'))
        after = i18n.catalog(path)[3]
        self.assertEqual(after[:2], [("gone", "x"), ("Overview", "Öv")])
        self.assertEqual({k for k, _ in after}, {k for k, _ in entries} | {"gone"})

    def test_attributes(self):
        page = i18n.Static()
        page.feed('<body><a title="one\n two">x</a>')
        self.assertEqual(page.out, ["one two", "x"])    # white space as run.js reads it

    def test_repo_catalogs(self):
        self.assertEqual(i18n.main(["--check"]), 0)


if __name__ == "__main__":
    unittest.main()
