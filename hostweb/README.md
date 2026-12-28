# hostweb

The firmware's web page for a host (Linux / macOS) tool: watch a running `rdofradio` live in a browser, and edit its
settings. Off by default.

```sh
cmake -S . -B build/rel -DRDOF_BUILD_TESTS=OFF -DCMAKE_BUILD_TYPE=Release -DRDOF_HOST_WEB=ON && cmake --build build/rel
build/rel/rdofradio ... --web 8080          # http://127.0.0.1:8080/
```

- POSIX sockets and pthreads, no other dependency.
- The firmware doesn't use it; it has its own server (esp_http_server). Both route the shared API to the same
  handlers in `common/src/webapi.c` (`rdof/webapi.h`), and each gives it a platform: a struct of optional function
  pointers and capability flags.
- One thread serves one connection at a time, bound to 127.0.0.1 unless told otherwise. There is no
  authentication: bind to another address only on a network you trust. A client that stalls holds it up to 2 s.

## What it serves

- `/`, `/netclock.js`, `/wifilist.js`: the firmware's own files (`web/index.html` and the two
  components' scripts), embedded at build time by `embed.cmake`, not copied. The page loads the two scripts only
  when the status says the server has them, so here it doesn't.
- `/lang/<code>.js`: a language pack of the page, sent gzipped, for each language of the build's `RDOF_WEB_LANGS`
  (`all` by default; `none`: English only, no picker). [translating.md](../docs/translating.md).
- The shared routes (`rdof_webapi_handle`):
  - `GET /api/status` (below).
  - `GET /api/lastheard` and `GET /api/log`: the last heard list and a 64 KB log ring.
  - `GET / POST /api/config`, `GET /api/resolved`, `POST /api/restart`: when the tool gives settings hooks
    (`rdof_hostweb_settings`). Read only, a POST answers 403. A POST is checked by the tool's own `save`; saved,
    the answer is "saved; restarting" and the tool's `restart` hook runs after it goes out.
- `GET /api/spectrum?since=N[&sdr=K]`: the spectrum and waterfall, as the board's.
  - SDR K's rows (default 0) newer than row N: 512 bins, base64, dBFS times -2.
  - `channels`: the status's receive, transmit and monitored channels (SDR K > 0: that SDR's channels), with `in`
    set for those in the span.
  - The tool makes an SDR's rows (`rdof_hostweb_spectrum_row_sdr`) only while `rdof_hostweb_spectrum_wanted_sdr`:
    the page asked for that SDR in the last 10 s. With more than one SDR the page has a picker and shows one at a
    time.
  - A row in pieces (`rdof_hostweb_spectrum_pieces`: an FPGA channelizer's channels, each its own bins) adds
    `pieces`, `[{f0, n, bw, pass}]` in the row's order (`f0` the low edge of the first bin, Hz; `pass` the channel
    filter's cutoff either side of the piece's center, 0 none); `bins` is then the pieces' total, up to
    `RDOF_HOSTWEB_SPECTRUM_MAX`.
- `GET /api/trunk`: a trunked site's registered radios and activity, the last document the tool published
  (`rdof_hostweb_trunk`; 501 before one). The tool rebuilds it often only while `rdof_hostweb_trunk_wanted`: the
  page asked in the last 10 s, or none is published yet. Format in
  [interfaces-http.md](../docs/spec/fw/interfaces-http.md) §7b.
- `GET /api/crash`: the supervisor's record of the last exit, as text (404: none); `DELETE /api/crash` erases it.
  Only with `rdof_hostweb_last_exit`.
- `POST /api/ota`: a new program as the body, with `rdof_hostweb_ota` (a path, a size cap, the tool's check of the
  image, and a hook that stops the tool). Checked (400 with the reason), written whole to the path, answered
  "updated; restarting" as the board's; then the tool stops for its supervisor to start the new one (rdofradio's
  `--ota FILE` and the Pluto bundle's `run.sh`). Without it, 501.
- Every other `/api/` path, and every other POST / DELETE, answers 501 with `{"error":"not on this platform", ...}`:
  core dump, Wi-Fi, the firmware's clock, tasks.
- Any request whose `Host` isn't an address, a local name (one label, or `.local`, `.lan`, `.home`, `.internal`,
  `.home.arpa`, `.localdomain`) or one of `rdof_hostweb_hosts`'s names answers 403, as on the board
  (`rdof_webapi_host_ok`). rdofradio passes the settings' `web_hosts`; behind a reverse proxy that passes its own
  name, list that name there.
- A request with a method other than GET, HEAD or OPTIONS that carries an `Origin` header answers 403 unless the
  Origin's host[:port] is the `Host` header's or one of `X-Forwarded-Host`'s (`rdof_webapi_origin_ok`), as on the
  board.

### The status

| Part | What |
|---|---|
| the board | name, uptime, `version` "host", `reset` "start" or "restart" |
| memory | the process's and the system's: `rss`, `rss_peak`, `mem_total`, `mem_avail` (mach on macOS, `/proc` on Linux) |
| clock | the system clock as the OS's NTP client keeps it: `clock` "os" and `clock_os`, read with `ntp_adjtime` |
| `cpu`, `cpu_process` | each core's busy share and the program's since the last status (`/proc/stat` on Linux, mach on macOS) |
| the radio | a repeater or roamer card |
| `sdrs` | a card each as the board's SDR has, with the board's names where they mean the same (`rtl`, `rtl_open`, `receiving`, `sample_rate`, `center_hz`, `gain_db`, `cpu_load`, `cpu_stages`, `mqtt`, `hblink_peers`, `channels`) and a host's own (`samples_per_s`, `overflows`, `read_errors`, `lost_ms`, `tx_hz`, `tx_on`, ...) |
| `modems` | a card each for a radio or modem on a port (a RadioFoundry radio's hotspot, an MMDVM): `kind`, `role`, `port`, `open`, `ready`, `version`, `state`, `error`, and its counters |
| `host`, `slots`, `parrot` | extra cards; `slots` has each slot's call src / dst / group / BER / RSSI |
| `last_exit` | with `rdof_hostweb_last_exit`: how the last run ended, from the supervisor's record: `rc` (the shell's status), `signal` and `signal_name` when a signal ended it, `at` (Unix s), `last_line` (the log's last line before it). The page's crash card shows it |
| `caps` | what this server has (below) |

Up to four SDRs and four modems (`rdof_hostweb_sdr_t`, `rdof_hostweb_modem_t` in the status).

`caps` can hold `ota`, `restart`, `wifi`, `tasks`, `coredump`, `board_mem`, `sys_mem`, `netclock`, `os_clock`,
`links`, `settings`, `settings_edit`, `spectrum`, `crash`, `trunk`. The page shows what's set and hides the rest; a status
without `caps` is firmware with everything. Here:

- always `sys_mem` and `os_clock`;
- `settings`, `settings_edit` (writable) and `restart` with the settings hooks;
- `ota` with `rdof_hostweb_ota`;
- `spectrum` when the status says the tool makes one;
- `crash` with `rdof_hostweb_last_exit`;
- `trunk` once the tool published a trunked site's view.

## API (`rdof/hostweb.h`)

| Call | What |
|---|---|
| `rdof_hostweb_start(addr, port, name)` | start; port 0 picks a free one; returns the port or -1 |
| `rdof_hostweb_stop()` | stop and join |
| `rdof_hostweb_status(&st)` | publish a snapshot: copied under a `trylock`, dropped if the server is reading (the next one replaces it) |
| `rdof_hostweb_logf(fmt, ...)` | a line for the log, stamped UTC |
| `rdof_hostweb_tracker_json(role, radio, channel, json)` | a call tracker's JSON line, for last heard |
| `rdof_hostweb_net_call(role, radio, action, call, duration)` | a call going out ("start" / "end"), for last heard |
| `rdof_hostweb_spectrum_wanted()` / `rdof_hostweb_spectrum_row(row, bins, center, rate, row_ms)` | the page's spectrum: make rows only while wanted |
| `rdof_hostweb_spectrum_wanted_sdr(k)` / `rdof_hostweb_spectrum_row_sdr(k, ...)` | the same for the status's SDR k (the calls above are SDR 0's) |
| `rdof_hostweb_trunk_wanted()` / `rdof_hostweb_trunk(json)` | the Trunked site tab: publish the view (at most `RDOF_HOSTWEB_TRUNK_MAX`, else dropped), often only while wanted |
| `rdof_hostweb_ota(&o)` | `POST /api/ota`: where the image goes, its size cap, the tool's check and its stop (NULL: none) |
| `rdof_hostweb_last_exit(path)` | the file a supervisor records the last exit in (format in `rdof/hostweb.h`): `last_exit`, `/api/crash` |
| `rdof_hostweb_settings(&hooks)` | the settings: `get`, `save`, `resolved`, `restart`, `writable`, `source` |
| `rdof_hostweb_save_file(path, text, len, err, cap)` | write a file whole or not at all (a temporary file, fsync, rename) |
| `rdof_hostweb_reexec(argv)` | start the program again with the same command line (after it has stopped cleanly) |

- The publishing calls are thread safe and do nothing when the server isn't running. None does I/O or waits on a
  socket: the real-time loop can call them.
- The settings hooks run on the server's thread. `restart` should only ask (set a flag); the tool stops its loop,
  puts its transmitter down, stops the server and calls `rdof_hostweb_reexec`.
- The listening socket is close-on-exec, so the new process can bind the same port.

## Build and test

`RDOF_HOST_WEB=ON` links `rdof_hostweb` into `rdofradio` and defines `RDOF_HOST_WEB` for it (`sdr/cli/tools.cmake`),
which turns on `--web [ADDR:]PORT`.

`rdof_hostweb_tests` always builds and runs under ctest, as do `rdof_weblang_*_tests` (the language packs). To try the page with no radio:

```sh
cmake -S host-tests -B build/web -DRDOF_HOST_WEB=ON && cmake --build build/web
build/web/rdof_hostweb_tests --serve [PORT] [FILE]
```

It serves moving fake state for a browser: two SDRs, each with a spectrum; `RDOF_HOSTWEB_LAST_EXIT=FILE` for the
crash card. With FILE its settings are that file (editable; a save logs the restart it would do); without one there
are none.
