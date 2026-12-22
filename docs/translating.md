# Translating the web page

The web page ([interfaces-http.md](spec/fw/interfaces-http.md) section 9) is written in English. A language is one
gettext catalog, `esp_idf/main/web/lang/<code>.po`, the format RadioFoundry's radio catalogs use, with the English as
the key. The build turns each catalog into a pack the page loads when a reader picks that language. The languages are
the catalogs that exist: there is no list to edit. The Spanish one, `es.po`, is a complete example.

## Add a language

1. Start the catalog with what the pages say. `<code>` is the ISO 639 code (`zh`, `pt_BR`):

   ```sh
   python3 tools/i18n.py --missing esp_idf/main/web/lang/zh.po >> esp_idf/main/web/lang/zh.po
   ```

2. In its header, put the language's own name in place of `NAME` (the picker shows `X-Language-Name`). `Language` is
   the page's `lang` attribute, and may add a region: `zh_CN`.
3. Fill in the `msgstr` lines, in a text editor or a `.po` editor (Poedit, Lokalize).
4. Check it: `python3 tools/i18n.py --check`.
5. See it in a browser, with no radio (the picker is beside the page's heading):

   ```sh
   cmake -S host-tests -B build/web && cmake --build build/web --target rdof_hostweb_tests
   build/web/rdof_hostweb_tests --serve 8080
   ```

After the pages change, run step 1 again (with `>>`, never `>`): it appends what the catalog doesn't have. `--check`
lists the entries that are no longer in the pages. Neither sees text the page puts together at run time.

## Entries

```
msgid " ago; "
msgstr "前；"
```

- **Spaces count.** A `msgid` with a space at an end is a piece the page joins to other text: its translation needs a
  space there only if the language does.
- **Escapes:** `\"` `\\` `\n` `\t` `\r`. A long string can go on over several quoted lines; they are joined.
- **Shown in English:** an entry with an empty `msgstr`, one marked `#, fuzzy`, and text with no entry.
- **Refused by the build:** the same `msgid` twice, `msgctxt`, plural forms, an unknown escape, text that isn't UTF-8,
  a header without `Language` or `X-Language-Name`, and a `<` the English doesn't have (the page may read it as HTML).
- Leave names (HBlink4, MQTT, SCTP), units and JSON keys as they are.

## Which languages an image carries

| Build | Option | Default |
|---|---|---|
| Firmware | `CONFIG_RDOF_WEB_LANGS` | `all` |
| Host tools | CMake `RDOF_WEB_LANGS` | `all` |
| PlutoSDR (`tools/pluto/build.sh`) | `RDOF_PLUTO_LANGS` | `none`: its flash is nearly full |

The value is `all`, `none` or codes (`"zh es"`). An image with no pack has the English page as it is, with no picker,
and builds without Python.

## In the page's code

Static HTML needs nothing: the pack translates each text node, `title` and `placeholder` whose whole text is a
`msgid` (white space collapsed), except in `script`, `style`, `textarea`, `pre` and `translate="no"`. Text a script
writes goes through the pack's functions, which exist only once a pack has loaded:

```js
const t = s => window.rdofT ? window.rdofT(s) : s;
cell.textContent = age + t(' ago; ');                    // each piece is a msgid
document.addEventListener('rdof-langchange', render);    // the language changed: draw again
if (window.rdofApplyLang) window.rdofApplyLang();        // after adding static HTML of your own
```

`--missing` finds `t('...')` and `L('...')` calls with one plain string.
