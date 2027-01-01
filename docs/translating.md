# Translating the web page

The web page ([interfaces-http.md](spec/fw/interfaces-http.md) section 9) is written in English. A language is one
JSON file, `web/lang/<code>.json`, with the English text as the key. The build turns each file into a pack, which the
page loads when a reader picks that language. The languages are the files that exist, so there is no list to edit.
`es.json` (Spanish) is a complete example.

## Add a language

1. Create the file with the text of the pages. `<code>` is the ISO 639 code (`zh`, `pt_BR`):

   ```sh
   python3 tools/i18n.py --update web/lang/zh.json
   ```

2. Fill in `_name`, the language's own name, which the picker shows. `_language` is the page's `lang` attribute and may
   add a region: `zh_CN`.
3. Fill in the translations. Save the file as UTF-8.
4. Check the file: `python3 tools/i18n.py --check`.
5. See it in a browser, with no radio (the picker is beside the page's heading):

   ```sh
   cmake -S host-tests -B build/web && cmake --build build/web --target rdof_hostweb_tests
   build/web/rdof_hostweb_tests --serve 8080
   ```

After the pages change, run step 1 again. It adds the text that the file doesn't have, at the end, and keeps the rest.
`--check` lists the entries that are no longer in the pages. Neither command sees text the page puts together at run
time.

## Entries

```json
 " ago; ": "前；",
```

- **Spaces count.** A key with a space at an end is a piece the page joins to other text. Its translation needs a space
  there only if the language does.
- **Escapes** are JSON's: `\"`, `\\`, `\n`, `\t`.
- **Shown in English:** an entry with an empty translation, and text with no entry.
- **Refused by the build:** the same key twice, a value that isn't a string, a file that isn't valid JSON in UTF-8, a
  missing `_language` or `_name`, and a `<` the English doesn't have (the page may read it as HTML).
- Leave names (HBlink4, MQTT, SCTP), units and JSON keys as they are.

## Which languages an image carries

| Build | Option | Default |
|---|---|---|
| Firmware | `CONFIG_RDOF_WEB_LANGS` | `all` |
| Host tools | CMake `RDOF_WEB_LANGS` | `all` |
| PlutoSDR (`tools/pluto/build.sh`) | `RDOF_PLUTO_LANGS` | `none` in the SPI flash build, for room; `all` in the full one |

The value is `all`, `none` or codes (`"zh es"`). An image with no pack has the English page as it is, with no picker,
and builds without Python.

## In the page's code

Static HTML needs nothing: the pack translates each text node, `title` and `placeholder` whose whole text is a
key (white space collapsed), except in `script`, `style`, `textarea`, `pre` and `translate="no"`. Text a script
writes goes through the pack's functions, which exist only once a pack has loaded:

```js
const t = s => window.rdofT ? window.rdofT(s) : s;
cell.textContent = age + t(' ago; ');                    // each piece is a key
document.addEventListener('rdof-langchange', render);    // the language changed: draw again
if (window.rdofApplyLang) window.rdofApplyLang();        // after adding static HTML of your own
```

`--update` finds `t('...')` and `L('...')` calls with one plain string.
