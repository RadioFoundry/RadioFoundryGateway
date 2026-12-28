// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/*
 * The web page and its API (esp_http_server):
 *   GET  /                the page (gzipped, embedded)
 *   GET  /lang/<code>.js  a language pack of the page (gzipped, embedded; CONFIG_RDOF_WEB_LANGS)
 *   GET  /api/status      what the board is doing (JSON): the board, then a "roamer" and an "sdr" object for
 *                         the radios it runs
 *   GET  /api/config      the settings: the box config JSON as stored plus wifi (no passwords) and ntp
 *                         (export; ?download=1 to save it)
 *   POST /api/config      new settings JSON (import): checked, wifi and ntp to their
 *                         components, the rest stored, then a restart
 *   GET  /api/resolved    the settings as resolved (one line per setting group), and the SDR's tuner plan
 *   GET  /api/log         the log ring (text)
 *   GET  /api/lastheard   ?since=N: the recent calls, RF and NET, newest first (JSON; heard.c)
 *   GET  /api/tasks       each task's core, priority and share of a core since the last ask (text; with the FreeRTOS
 *                         run-time stats built in)
 *   GET  /api/coredump    the core dump in flash; DELETE erases it (crash.c, with /api/crash in a test build)
 *   POST /api/selftest    restart and run the SDR's CPU self-test first (CONFIG_RDOF_SDR)
 *   POST /api/spike       restart and run the USB spike once the RTL-SDR is in (CONFIG_RDOF_SDR)
 *   GET  /api/spectrum    ?since=N: the SDR's display spectrum rows newer than row N (JSON, each row base64,
 *                         one byte a bin, -2 x dBFS, lowest frequency first); asking keeps it running 10 s
 *   POST /api/ota         a new app image as the body (CONFIG_RDOF_OTA)
 *   POST /api/restart
 *   POST /api/power_off   the board off, as the power key turns it off (CONFIG_RDOF_POWER_KEY_GPIO)
 * status, config, resolved, log, lastheard and restart are the shared API's (rdof/webapi.h): the board is its
 * platform here, and api_shared hands each request over;
 * and the components' own: /api/clock, /api/time, /api/clock/settings and /netclock.js (netclock_http.h),
 * /api/wifi, /api/wifi/networks, /api/wifi/scan and /wifilist.js (wifilist_http.h).
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


#include "app.h"
#include "mem.h"
#include "heard.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "gnss.h"
#if CONFIG_RDOF_SDR
#include "sdr_fe.h"
#endif
#include "esp_attr.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "netclock.h"
#include "netclock_http.h"
#include "rdof/json.h"
#include "rdof/webapi.h"
#if RDOF_WEB_PACKS
#include "rdof/webpacks.h"
#endif
#include "wifilist_http.h"
#if CONFIG_RDOF_OTA
#include "esp_ota_ops.h"
#endif
#if CONFIG_RDOF_SDR
#include "mbedtls/base64.h"
#endif

static const char *TAG = "web";

extern const uint8_t page_start[] asm("_binary_index_html_gz_start");
extern const uint8_t page_end[] asm("_binary_index_html_gz_end");

static esp_err_t get_page(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    return httpd_resp_send(req, (const char *)page_start, page_end - page_start);
}

#if RDOF_WEB_PACKS
static esp_err_t get_lang(httpd_req_t *req)
{
    const size_t n = strcspn(req->uri, "?");
    for (const rdof_web_pack_t *p = rdof_web_packs; p->path; p++) {
        if (strlen(p->path) != n || memcmp(p->path, req->uri, n))
            continue;
        httpd_resp_set_type(req, "text/javascript; charset=utf-8");
        httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
        httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
        return httpd_resp_send(req, (const char *)p->gz, (ssize_t)p->len);
    }
    return httpd_resp_send_404(req);
}
#endif

static const char *reset_name(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON: return "power on";
    case ESP_RST_EXT: return "reset pin";
    case ESP_RST_SW: return "restart";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT: return "interrupt watchdog";
    case ESP_RST_TASK_WDT: return "task watchdog";
    case ESP_RST_WDT: return "watchdog";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_SDIO: return "sdio";
    case ESP_RST_USB: return "usb";
    case ESP_RST_JTAG: return "jtag";
    default: return "unknown";
    }
}

#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
/* Each core's busy share: 1 less its idle task's share of the time since the last sample. A sample is at least 2 s
 * long, so several viewers polling the page see the same figures rather than short, noisy windows. */
static void cpu_json(rdof_json_t *j)
{
    static int64_t t0;
    static uint32_t idle0[CONFIG_FREERTOS_NUMBER_OF_CORES];
    static double busy[CONFIG_FREERTOS_NUMBER_OF_CORES];
    static bool have;
    const int64_t now = esp_timer_get_time();
    if (now - t0 >= 2000000) {
        for (int c = 0; c < CONFIG_FREERTOS_NUMBER_OF_CORES; c++) {
            TaskStatus_t ts;
            vTaskGetInfo(xTaskGetIdleTaskHandleForCore(c), &ts, pdFALSE, eReady);
            const uint32_t idle = (uint32_t)ts.ulRunTimeCounter; /* esp_timer us */
            if (t0) {
                const double b = 1.0 - (double)(uint32_t)(idle - idle0[c]) / (double)(now - t0);
                busy[c] = b < 0 ? 0 : b;
                have = true;
            }
            idle0[c] = idle;
        }
        t0 = now;
    }
    if (!have)
        return;
    char a[48];
    int n = 0;
    for (int c = 0; c < CONFIG_FREERTOS_NUMBER_OF_CORES; c++)
        n += snprintf(a + n, sizeof a - (size_t)n, "%s%.3f", c ? "," : "[", busy[c]);
    snprintf(a + n, sizeof a - (size_t)n, "]");
    rdof_json_raw(j, "cpu", a);
}
#endif

/* ── the shared API (rdof/webapi.h): the board as its platform ─────────────── */

static void restart_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

static void fw_board(void *ctx, rdof_webapi_board_t *b)
{
    const esp_app_desc_t *app = esp_app_get_description();
    b->name = g_roles.box;
    b->version = app->version; /* git describe --always --tags --dirty, from ESP-IDF */
    b->idf = app->idf_ver;
    b->uptime_s = esp_timer_get_time() / 1000000;
    b->reset = reset_name(esp_reset_reason());
}

static bool fw_memory(void *ctx, rdof_webapi_mem_t *m)
{
    m->has_heap = true;
    m->heap_free = (long long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    m->psram_free = (long long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    return true;
}

static bool fw_clock(void *ctx, rdof_webapi_clock_t *c)
{
    c->source = netclock_source_name(netclock_source());
    return true;
}

static bool fw_settings_ok(void *ctx, const char **error)
{
    *error = g_cfg_error;
    return g_cfg_ok;
}

/* /api/status's board fields: the shared code writes name to reset, the memory numbers, settings_ok and
 * settings_error, clock and caps; these go between, in the order the page has always had them. */
static void fw_status(void *ctx, rdof_json_t *j, rdof_webapi_at_t at)
{
    switch (at) {
    case RDOF_WEBAPI_AT_BOARD:
        rdof_json_bool(j, "safe_mode", g_board.safe_mode);
        if (site_warning()[0])
            rdof_json_str(j, "settings_warning", site_warning());
        flash_watch_json(j);
        power_status_json(j); /* the power key and the battery, when the board has them (power.c) */
        crash_status_json(j); /* the core dump in flash, if any (crash.c) */
        break;
    case RDOF_WEBAPI_AT_MEMORY:
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
        cpu_json(j); /* each core's busy share */
#endif
        mem_status_json(j); /* the plan: each role's claims, internal / DMA / PSRAM free and largest, the margin */
        break;
    case RDOF_WEBAPI_AT_NETWORK:
        rdof_json_bool(j, "wifi", g_board.wifi_up);
        rdof_json_bool(j, "ap_mode", g_board.ap_mode);
        rdof_json_str(j, "ip", g_board.ip);
        break;
    case RDOF_WEBAPI_AT_RADIOS:
#if CONFIG_GNSS_UART_RX_GPIO >= 0
    {
        EXT_RAM_BSS_ATTR static char g[900]; /* the GNSS receiver's status (gnss.h); one status at a time (the web server's task) */
        if (gnss_status_json(g, sizeof g))
            rdof_json_raw(j, "gnss", g);
    }
#endif
    {
        EXT_RAM_BSS_ATTR static char apps[2048]; /* one status at a time, as gnss above */
        if (site_apps_json(apps, sizeof apps))
            rdof_json_raw(j, "apps", apps);
    }
        rdof_json_bool(j, "usb_either", g_board.usb_either);
#if CONFIG_RDOF_ROAMER
        rdof_json_bool(j, "build_roamer", true);
#endif
#if CONFIG_RDOF_SDR
        rdof_json_bool(j, "build_sdr", true);
        rdof_json_str(j, "selftest", g_sstat.selftest);
        rdof_json_str(j, "spike", g_sstat.spike);
#endif
#if CONFIG_RDOF_ROAMER
        if (g_roles.has_radio)
            roamer_status_json(j);
#endif
#if CONFIG_RDOF_SDR
        if (g_roles.has_sdr)
            sdr_status_json(j);
#endif
#if CONFIG_RDOF_IPGW
        ipgw_status_json(j);
#endif
        site_status_json(j);
#if CONFIG_RDOF_ROAMER
        mn_status_json(j);
#endif
        break;
    }
}

static char *fw_settings_get(void *ctx)
{
    return settings_export();
}

static bool fw_settings_save(void *ctx, char *text, size_t len, char *error, size_t cap)
{
    return settings_save(text, len, error, cap);
}

/* Text added to a reply of cap bytes at *o; what doesn't fit is cut, and *o stays below cap. */
static void put(char *j, size_t cap, size_t *o, const char *fmt, ...)
{
    if (*o + 1 >= cap)
        return;
    va_list ap;
    va_start(ap, fmt);
    const int k = vsnprintf(j + *o, cap - *o, fmt, ap);
    va_end(ap);
    if (k > 0)
        *o = *o + (size_t)k < cap ? *o + (size_t)k : cap - 1;
}

static size_t fw_resolved(void *ctx, char *buf, size_t cap)
{
    size_t n = 0;
    put(buf, cap, &n, "%s runs: ", g_roles.box);
    for (int k = 0; k < g_roles.nradios; k++)
        put(buf, cap, &n, "%s%s", k ? ", " : "", g_roles.radios[k]);
    put(buf, cap, &n, "%s%s%s\n", g_roles.nradios && g_roles.has_sdr ? ", " : "", g_roles.has_sdr ? g_roles.sdr : "",
        g_board.usb_either ? " (both on USB: whichever is plugged in)" : "");
#if CONFIG_RDOF_ROAMER
    if (g_roles.has_radio && n < cap - 2) {
        put(buf, cap, &n, "\n%s:\n", g_roles.radio);
        n += roamer_resolved(buf + n, cap - n);
    }
#endif
#if CONFIG_RDOF_SDR
    if (g_roles.has_sdr && n < cap - 2) {
        put(buf, cap, &n, "\n%s:\n", g_roles.sdr);
        n += sdr_resolved(buf + n, cap - n);
    }
#endif
    if (site_on() && n < cap - 64) {
        put(buf, cap, &n, "\nthe site, as it runs (paths, policies, talkgroups):\n");
        n += site_resolved(buf + n, cap - n);
    }
    return n;
}

static size_t fw_log(void *ctx, char *out, size_t cap)
{
    return logring_read(out, cap);
}

/* The recent calls changed after since (heard.c). */
static size_t fw_lastheard(void *ctx, uint32_t since, char *out, size_t cap)
{
    return heard_json(since, out, cap);
}

static void fw_restart(void *ctx)
{
    xTaskCreate(restart_task, "restart", 2048, NULL, 5, NULL);
}

/* The answers' buffers in PSRAM when there is some. */
static void *fw_alloc(size_t n)
{
    void *b = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return b ? b : malloc(n);
}

static const rdof_webapi_platform_t WEB = {
    .caps = RDOF_WEBAPI_CAP_RESTART | RDOF_WEBAPI_CAP_WIFI | RDOF_WEBAPI_CAP_COREDUMP | RDOF_WEBAPI_CAP_BOARD_MEM |
            RDOF_WEBAPI_CAP_NETCLOCK | RDOF_WEBAPI_CAP_LINKS | RDOF_WEBAPI_CAP_SETTINGS | RDOF_WEBAPI_CAP_SETTINGS_EDIT
#if CONFIG_RDOF_OTA
            | RDOF_WEBAPI_CAP_OTA
#endif
#if CONFIG_FREERTOS_USE_TRACE_FACILITY && CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
            | RDOF_WEBAPI_CAP_TASKS
#endif
    ,
    .board = fw_board,
    .memory = fw_memory,
    .clock = fw_clock,
    .status_json = fw_status,
    .status_cap = 14848, /* two roamers with SCTP and jitter status, the SDR, the IP gateway, the memory plan */
    .settings_ok = fw_settings_ok,
    .settings_get = fw_settings_get,
    .settings_save = fw_settings_save,
    .settings_resolved = fw_resolved,
    .log_cap = (size_t)CONFIG_RDOF_LOG_RING_KB * 1024 + 1,
    .resolved_cap = 16384, /* a version 3 site's view */
    .log_read = fw_log,
    .lastheard = fw_lastheard,
    .restart = fw_restart,
    .alloc_fn = fw_alloc,
};

static httpd_err_code_t err_code(int status)
{
    switch (status) {
    case 400: return HTTPD_400_BAD_REQUEST;
    case 403: return HTTPD_403_FORBIDDEN;
    case 404: return HTTPD_404_NOT_FOUND;
    case 501: return HTTPD_501_METHOD_NOT_IMPLEMENTED;
    default: return HTTPD_500_INTERNAL_SERVER_ERROR;
    }
}

/* Every route in rdof_webapi_routes: the request to the shared code, its answer back. */
static esp_err_t api_shared(httpd_req_t *req)
{
    char path[32], q[48];
    size_t k = strcspn(req->uri, "?");
    if (k >= sizeof path)
        k = sizeof path - 1;
    memcpy(path, req->uri, k);
    path[k] = 0;
    const bool hasq = httpd_req_get_url_query_str(req, q, sizeof q) == ESP_OK;
    const bool post = req->method == HTTP_POST;
    char *body = NULL;
    const size_t len = post ? req->content_len : 0;
    if (post && rdof_webapi_body_ok(path, len)) {
        body = fw_alloc(len + 1);
        if (!body)
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
        size_t total = 0;
        while (total < len) {
            int n = httpd_req_recv(req, body + total, len - total);
            if (n == HTTPD_SOCK_ERR_TIMEOUT)
                continue;
            if (n <= 0) {
                free(body);
                return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "read failed");
            }
            total += (size_t)n;
        }
        body[total] = 0;
    }
    rdof_webapi_resp_t r;
    if (!rdof_webapi_handle(&WEB, post ? "POST" : "GET", path, hasq ? q : NULL, body, len, &r)) {
        free(body);
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "not here");
    }
    free(body);
    esp_err_t e;
    if (r.status >= 400) {
        e = httpd_resp_send_err(req, err_code(r.status), r.body);
    } else {
        char disp[96];
        httpd_resp_set_type(req, r.type);
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        if (r.filename[0]) {
            snprintf(disp, sizeof disp, "attachment; filename=\"%s\"", r.filename);
            httpd_resp_set_hdr(req, "Content-Disposition", disp);
        }
        e = httpd_resp_send(req, r.body, (ssize_t)r.len);
    }
    rdof_webapi_done(&WEB, &r);
    if (r.restart)
        rdof_webapi_restart(&WEB);
    return e;
}

#if CONFIG_RDOF_SDR
#if CONFIG_RDOF_LR2021_LAB
/* The LR2021's memory, read only: ?addr=0x...&len=bytes (a multiple of 4, at most 256 KB), as the CPU's
 * little-endian words. For the ROM dump (docs/spec/lr2021-iq.md); the reader loses samples meanwhile. */
static esp_err_t get_lr2021_mem(httpd_req_t *req)
{
    char q[64], v[16];
    uint32_t addr = 0, len = 256;
    if (httpd_req_get_url_query_str(req, q, sizeof q) == ESP_OK) {
        if (httpd_query_key_value(q, "addr", v, sizeof v) == ESP_OK)
            addr = (uint32_t)strtoul(v, NULL, 0);
        if (httpd_query_key_value(q, "len", v, sizeof v) == ESP_OK)
            len = (uint32_t)strtoul(v, NULL, 0);
    }
    if (len == 0 || len % 4 || len > 256 * 1024 || addr % 4 || addr > 0x1000000 - len)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "addr and len: multiples of 4, len 4 to 256 KB, under 16 MB");
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    static uint32_t w[256]; /* httpd's one task */
    static uint8_t b[1024];
    for (uint32_t off = 0; off < len; off += sizeof b) {
        int n = (int)((len - off < sizeof b ? len - off : sizeof b) / 4);
        if (fe_lr2021_read_mem(addr + off, w, n)) {
            httpd_resp_send_chunk(req, NULL, 0);
            return ESP_FAIL; /* the client sees a short body */
        }
        for (int i = 0; i < n; i++)
            for (int k = 0; k < 4; k++)
                b[4 * i + k] = (uint8_t)(w[i] >> (8 * k));
        if (httpd_resp_send_chunk(req, (const char *)b, 4 * n) != ESP_OK)
            return ESP_FAIL;
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}
#endif

#if CONFIG_RDOF_SDR && CONFIG_RDOF_LR2021_LAB
static int unhex(const char *s, uint8_t *out, int cap)
{
    int n = 0;
    for (; s[0] && s[1] && n < cap; s += 2) {
        char t[3] = {s[0], s[1], 0}, *e;
        out[n++] = (uint8_t)strtoul(t, &e, 16);
        if (*e)
            return -1;
    }
    return *s ? -1 : n;
}

/* POST /api/lr2021/hold?on=1[&keep=1][&patch=1|2] or on=0: lend the chip out for experiments (the reader stops; keep
 * leaves it receiving as it was, else it's reset to standby; patch=1 resets it and loads Semtech's patch RAM, patch=2
 * ours in its place, lr2021_patch_load_rdof) or give
 * it back (reset, and a new session starts). */
static esp_err_t post_lr2021_hold(httpd_req_t *req)
{
    char q[48], v[8];
    bool on = true, keep = false;
    int patch = 0;
    if (httpd_req_get_url_query_str(req, q, sizeof q) == ESP_OK) {
        if (httpd_query_key_value(q, "on", v, sizeof v) == ESP_OK)
            on = atoi(v) != 0;
        if (httpd_query_key_value(q, "keep", v, sizeof v) == ESP_OK)
            keep = atoi(v) != 0;
        if (httpd_query_key_value(q, "patch", v, sizeof v) == ESP_OK)
            patch = atoi(v);
    }
    if (fe_lr2021_hold(on, keep, patch))
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, fe_lr2021_error());
    return httpd_resp_sendstr(req, on ? "held\n" : "released\n");
}

/* POST /api/lr2021/dmr_rx?mhz=F[&family=bs|ms] (held, with patch=2): set the chip up to receive DMR bursts of a
 * family with its own 4-FSK modem (lr2021_fsk4_dmr_rx); then /api/lr2021/packet?op=rx&max=13 takes them. */
static esp_err_t post_lr2021_dmr_rx(httpd_req_t *req)
{
    char q[64], v[16];
    double mhz = 0;
    int family = LR2021_DMR_BS;
    if (httpd_req_get_url_query_str(req, q, sizeof q) == ESP_OK) {
        if (httpd_query_key_value(q, "mhz", v, sizeof v) == ESP_OK)
            mhz = strtod(v, NULL);
        if (httpd_query_key_value(q, "family", v, sizeof v) == ESP_OK)
            family = strcmp(v, "ms") == 0 ? LR2021_DMR_MS : strcmp(v, "bs") == 0 ? LR2021_DMR_BS : -1;
    }
    if (mhz < 100 || mhz > 1100 || family < 0)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "mhz: the frequency; family: bs or ms");
    if (!fe_lr2021_held())
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "not held");
    if (fe_lr2021_dmr_rx(mhz * 1e6, family))
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, fe_lr2021_error());
    return httpd_resp_sendstr(req, "ok\n");
}

/* POST /api/lr2021/wake (held only): wake the chip from SetSleep, which /cmd can't (it waits for BUSY low first). */
static esp_err_t post_lr2021_wake(httpd_req_t *req)
{
    if (!fe_lr2021_held())
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "not held");
    if (fe_lr2021_wake())
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, fe_lr2021_error());
    return httpd_resp_sendstr(req, "awake\n");
}

/* POST /api/lr2021/cmd?f=HEX[&n=N] or ?fifo=1&n=N: a command frame (held only), and for n > 0 its n-byte answer;
 * fifo=1 reads n bytes of the RX FIFO directly. JSON back:
 * ok, the answer, the status after it (cmd code, mode), the error. */
static esp_err_t post_lr2021_cmd(httpd_req_t *req)
{
    EXT_RAM_BSS_ATTR static char q[600], v[560]; /* httpd's one task */
    EXT_RAM_BSS_ATTR static uint8_t f[260], out[256];
    char nv[8];
    int n = 0, len = -1;
    if (httpd_req_get_url_query_str(req, q, sizeof q) == ESP_OK) {
        if (httpd_query_key_value(q, "f", v, sizeof v) == ESP_OK)
            len = unhex(v, f, sizeof f);
        if (httpd_query_key_value(q, "n", nv, sizeof nv) == ESP_OK)
            n = atoi(nv);
        if (httpd_query_key_value(q, "fifo", nv, sizeof nv) == ESP_OK && atoi(nv)) /* a direct RX FIFO read */
            len = unhex("0001", f, sizeof f);
    }
    if (len < 2 || n < 0 || n > 256)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "f: a frame in hex (2 to 260 bytes); n: 0 to 256");
    uint8_t status[2] = {0xFF, 0xFF};
    int r = fe_lr2021_cmd(f, (size_t)len, out, (size_t)n, status);
    EXT_RAM_BSS_ATTR static char j[700];
    int o = snprintf(j, sizeof j, "{\"ok\":%s,\"held\":%s,\"rx\":\"", r ? "false" : "true",
                     fe_lr2021_held() ? "true" : "false");
    for (int i = 0; i < n && o < (int)sizeof j - 3; i++)
        o += snprintf(j + o, sizeof j - o, "%02X", out[i]);
    snprintf(j + o, sizeof j - o, "\",\"cmd\":%u,\"mode\":%u,\"error\":\"%s\"}\n", status[0], status[1],
             r ? fe_lr2021_error() : "");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, j);
}

/* GET /api/lr2021/capture?n=BYTES (held only, 4 MB at most): the RX FIFO read flat out, as the chip makes it.
 * Headers: X-Overflows, X-Microseconds (the capture's time). */
static esp_err_t get_lr2021_capture(httpd_req_t *req)
{
    char q[48], v[16];
    size_t n = 65536;
    if (httpd_req_get_url_query_str(req, q, sizeof q) == ESP_OK &&
        httpd_query_key_value(q, "n", v, sizeof v) == ESP_OK)
        n = strtoul(v, NULL, 0) & ~3u;
    if (!n || n > 4 * 1024 * 1024)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "n: 4 bytes to 4 MB");
    uint8_t *buf = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
    if (!buf)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    size_t got = 0;
    unsigned ovf = 0;
    int64_t us = 0;
    if (fe_lr2021_capture(buf, n, &got, &ovf, &us)) {
        free(buf);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "not held, or the SPI failed");
    }
    static char h1[16], h2[24];
    snprintf(h1, sizeof h1, "%u", ovf);
    snprintf(h2, sizeof h2, "%lld", (long long)us);
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "X-Overflows", h1);
    httpd_resp_set_hdr(req, "X-Microseconds", h2);
    esp_err_t e = httpd_resp_send(req, (const char *)buf, got);
    free(buf);
    return e;
}

/* A request's body into PSRAM (at most cap bytes, NUL after it): NULL if it's empty, too big or didn't come. */
static uint8_t *recv_body(httpd_req_t *req, size_t cap)
{
    if (req->content_len == 0 || req->content_len > cap)
        return NULL;
    uint8_t *b = heap_caps_malloc(req->content_len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    for (size_t got = 0; b && got < req->content_len;) {
        int n = httpd_req_recv(req, (char *)b + got, req->content_len - got);
        if (n == HTTPD_SOCK_ERR_TIMEOUT)
            continue;
        if (n <= 0) {
            free(b);
            return NULL;
        }
        got += (size_t)n;
    }
    if (b)
        b[req->content_len] = 0;
    return b;
}

/* POST /api/lr2021/seq (held only), body: one frame a line in hex, or RESET (NRESET and the chip's boot): sent in
 * order, each timed on the board to BUSY low. JSON back: per frame us, cmd, mode; stops at the first that fails. */
static esp_err_t post_lr2021_seq(httpd_req_t *req)
{
    enum { MAXF = 64 };
    char *b = (char *)recv_body(req, 16384);
    if (!b)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body: frames in hex, one a line (16 KB at most)");
    EXT_RAM_BSS_ATTR static uint8_t fr[MAXF][260];
    static const uint8_t *fp[MAXF];
    static size_t len[MAXF];
    static int64_t us[MAXF];
    static uint8_t stat[MAXF][2];
    int n = 0;
    for (char *save = NULL, *l = strtok_r(b, "\r\n", &save); l && n < MAXF; l = strtok_r(NULL, "\r\n", &save)) {
        while (*l == ' ')
            l++;
        if (!*l || *l == '#')
            continue;
        int k = strcmp(l, "RESET") == 0 ? 0 : unhex(l, fr[n], sizeof fr[n]);
        if (k < 0 || k == 1) {
            free(b);
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "a line isn't a frame in hex or RESET");
        }
        fp[n] = fr[n];
        len[n++] = (size_t)k;
    }
    free(b);
    int ran = fe_lr2021_seq(fp, len, n, us, stat);
    if (ran < 0)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "not held");
    const size_t cap = 192 + 64 * (size_t)n; /* the error text, then each frame's */
    char *j = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    if (!j)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    size_t o = 0;
    put(j, cap, &o, "{\"ran\":%d,\"of\":%d,\"error\":\"%s\",\"frames\":[", ran, n, ran < n ? fe_lr2021_error() : "");
    for (int i = 0; i < n && i <= ran && i < n; i++)
        put(j, cap, &o, "%s{\"us\":%lld,\"cmd\":%u,\"mode\":%u}", i ? "," : "", (long long)us[i], stat[i][0], stat[i][1]);
    put(j, cap, &o, "]}\n");
    httpd_resp_set_type(req, "application/json");
    esp_err_t e = httpd_resp_sendstr(req, j);
    free(j);
    return e;
}

/* POST /api/lr2021/tx?prefill=B&total=B&chunk=B&timeout=T&max_ms=M&poll_us=U&keep_fifo=1&no_settx=1&trace_all=1
 * (held only), body: the bytes for the TX FIFO (256 KB at most): a raw transmit run (fe_lr2021_tx). The setup is
 * the caller's (/cmd, /seq). JSON back: the timings, the flags, and the trace of the FIFO level and IRQs. */
static esp_err_t post_lr2021_tx(httpd_req_t *req)
{
    EXT_RAM_BSS_ATTR static char q[1024], av[800]; /* httpd's one task */
    char v[40];
    static fe_lr2021_tx_opts_t o;
    o = (fe_lr2021_tx_opts_t){.prefill = 1020, .max_ms = 2000};
    if (httpd_req_get_url_query_str(req, q, sizeof q) == ESP_OK) {
#define OPT(name, field) if (httpd_query_key_value(q, name, v, sizeof v) == ESP_OK) o.field = strtoul(v, NULL, 0)
        OPT("prefill", prefill);
        OPT("total", total);
        OPT("chunk", chunk);
        OPT("timeout", timeout);
        OPT("max_ms", max_ms);
        OPT("poll_us", poll_us);
        OPT("keep_fifo", keep_fifo);
        OPT("no_settx", no_settx);
        OPT("trace_all", trace_all);
        OPT("runs", runs);
#undef OPT
        int k;
        if (httpd_query_key_value(q, "start", v, sizeof v) == ESP_OK &&
            (k = unhex(v, o.start, sizeof o.start)) >= 2)
            o.start_len = (size_t)k;
        /* at=US:HEX,US:HEX (time order) */
        if (httpd_query_key_value(q, "at", av, sizeof av) == ESP_OK) {
            for (char *save = NULL, *it = strtok_r(av, ",", &save); it && o.n_at < FE_LR2021_TX_AT;
                 it = strtok_r(NULL, ",", &save)) {
                char *c = strchr(it, ':');
                if (!c)
                    break;
                *c = 0;
                k = unhex(c + 1, o.at[o.n_at].frame, sizeof o.at[o.n_at].frame);
                if (k < 2)
                    break;
                o.at[o.n_at].us = (uint32_t)strtoul(it, NULL, 0);
                o.at[o.n_at++].len = (size_t)k;
            }
        }
    }
    if (o.max_ms > 30000)
        o.max_ms = 30000;
    uint8_t *b = recv_body(req, 256 * 1024);
    if (!b)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body: 1 byte to 256 KB for the TX FIFO");
    fe_lr2021_tx_result_t *r = heap_caps_malloc(sizeof *r, MALLOC_CAP_SPIRAM);
    const size_t cap = 2048 + 48 * FE_LR2021_TX_TRACE;
    char *j = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    if (!r || !j) {
        free(b);
        free(r);
        free(j);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    }
    int rc = fe_lr2021_tx(b, req->content_len, &o, r);
    free(b);
    size_t k = 0;
    put(j, cap, &k,
        "{\"ok\":%s,\"error\":\"%s\",\"settx_us\":%lld,\"done_us\":%lld,\"left_tx_us\":%lld,\"all_in_us\":%lld,"
        "\"end_us\":%lld,\"sent\":%u,\"refills\":%u,\"timed_out\":%s,\"rx_flags\":%u,\"tx_flags\":%u,"
        "\"irq\":%lu,\"mode\":%u,\"start_cmd\":%u,\"runs\":%d,\"trace\":[",
        rc ? "false" : "true", rc ? fe_lr2021_error() : "", (long long)r->settx_us, (long long)r->done_us,
        (long long)r->left_tx_us, (long long)r->all_in_us, (long long)r->end_us, (unsigned)r->sent,
        r->refills, r->timed_out ? "true" : "false", r->rx_flags, r->tx_flags, (unsigned long)r->irq,
        r->mode, r->start_cmd, r->runs);
    for (int i = 0; i < r->n_trace; i++)
        put(j, cap, &k, "%s[%lu,%u,%u,%lu]", i ? "," : "", (unsigned long)r->trace[i].us, r->trace[i].level,
            r->trace[i].mode, (unsigned long)r->trace[i].irq);
    put(j, cap, &k, "],\"run_us\":[");
    for (int i = 0; i < r->runs; i++)
        put(j, cap, &k, "%s[%lld,%lld]", i ? "," : "", (long long)r->run_start_us[i], (long long)r->run_done_us[i]);
    put(j, cap, &k, "],\"at\":[");
    for (int i = 0; i < o.n_at; i++)
        put(j, cap, &k, "%s[%lld,%u,%u]", i ? "," : "", (long long)r->at_us[i], r->at_status[i][0], r->at_status[i][1]);
    put(j, cap, &k, "]}\n");
    free(r);
    httpd_resp_set_type(req, "application/json");
    esp_err_t e = httpd_resp_sendstr(req, j);
    free(j);
    return e;
}

/* POST /api/lr2021/packet?op=tx|rx&timeout=&max_ms=&fifo=&poll_us=&max=  One packet with the chip's modem (set up
 * first by /api/lr2021/seq): tx sends the body; rx answers with the packet in hex. */
static esp_err_t post_lr2021_packet(httpd_req_t *req)
{
    char q[160], v[16];
    lr2021_packet_cfg_t c = {.max_ms = 5000};
    bool tx = true;
    size_t max = 1024;
    if (httpd_req_get_url_query_str(req, q, sizeof q) == ESP_OK) {
        if (httpd_query_key_value(q, "op", v, sizeof v) == ESP_OK)
            tx = strcmp(v, "rx") != 0;
        if (httpd_query_key_value(q, "timeout", v, sizeof v) == ESP_OK)
            c.timeout = (uint32_t)strtoul(v, NULL, 0);
        if (httpd_query_key_value(q, "max_ms", v, sizeof v) == ESP_OK)
            c.max_ms = atoi(v);
        if (httpd_query_key_value(q, "fifo", v, sizeof v) == ESP_OK)
            c.fifo_bytes = strtoul(v, NULL, 0);
        if (httpd_query_key_value(q, "poll_us", v, sizeof v) == ESP_OK)
            c.poll_us = atoi(v);
        if (httpd_query_key_value(q, "max", v, sizeof v) == ESP_OK)
            max = strtoul(v, NULL, 0);
    }
    if (c.max_ms > 30000)
        c.max_ms = 30000;
    if (max > 4096)
        max = 4096;
    uint8_t *b;
    size_t n;
    if (tx) {
        if (!(b = recv_body(req, 4096)))
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body: the payload, 1 byte to 4 KB");
        n = req->content_len;
    } else {
        if (!(b = heap_caps_malloc(max, MALLOC_CAP_SPIRAM)))
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
        n = max;
    }
    lr2021_packet_result_t r = {0};
    esp_err_t e = ESP_OK;
    size_t got = 0;
    int rc = fe_lr2021_packet(tx, b, n, &got, &c, &r, &e);
    const size_t cap = 320 + 2 * got; /* the error text, the numbers, the packet in hex */
    char *j = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    if (!j) {
        free(b);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    }
    size_t k = 0;
    put(j, cap, &k, "{\"ok\":%s,\"error\":\"%s\",\"irq\":%lu,\"len\":%u,\"done_us\":%lld,\"timed_out\":%s,"
                    "\"crc_error\":%s,\"data\":\"",
        rc == 0 && e == ESP_OK ? "true" : "false", rc || e != ESP_OK ? fe_lr2021_error() : "",
        (unsigned long)r.irq, (unsigned)r.len, (long long)r.done_us, r.timed_out ? "true" : "false",
        r.crc_error ? "true" : "false");
    for (size_t i = 0; !tx && i < got; i++)
        put(j, cap, &k, "%02x", b[i]);
    put(j, cap, &k, "\"}\n");
    free(b);
    httpd_resp_set_type(req, "application/json");
    esp_err_t se = httpd_resp_sendstr(req, j);
    free(j);
    return se;
}

/* POST /api/lr2021/txmode?mode=cw|freq|phase|iqphase|polar|fsk4&hz=&calib=&dbm=&ramp=&duty=&slices=&fallback=
 *   &rate=&fdev=&shape=&rxbw=&n=&timeout=&max_ms=&chunk=&pll=&how=&seg=&gap=&head=  plus, for polar, float=1&rmin=&peak=&table=w12|none, and for
 *   fsk4, dmr=1. The driver's TX modes (lr2021_tx.h) on the held chip; the body is the FIFO bytes (whole runs of n
 *   samples), or for float=1 float32 I then Q that the board turns into polar samples itself. */
static esp_err_t post_lr2021_txmode(httpd_req_t *req)
{
    EXT_RAM_BSS_ATTR static char q[512];
    char v[24];
    lr2021_tx_setup_t s = {.mode = LR2021_TX_FREQ, .standby_first = true, .ramp_code = 4, .pa_lf_duty = 4,
                           .pa_lf_slices = 2, .fallback = LR2021_FALLBACK_STBY_RC, .rate = 48000, .fdev_hz = 2048,
                           .rx_bw = 0x1C};
    double dbm = -9.5, rmin = 0.2, peak = 0;
    uint32_t timeout = 64000;
    int max_ms = 5000, is_float = 0, dmr = 0, table = 1, chunk = 0, pll = 0, how = 0, seg = 0, gap = 0, head = 1;
    if (httpd_req_get_url_query_str(req, q, sizeof q) == ESP_OK) {
#define NUM(name) (httpd_query_key_value(q, name, v, sizeof v) == ESP_OK)
        if (NUM("mode")) {
            static const char *const names[] = {"cw", "freq", "phase", "iqphase", "polar", "fsk4"};
            for (int i = 0; i < 6; i++)
                if (!strcmp(v, names[i]))
                    s.mode = (lr2021_tx_mode_t)i;
        }
        if (NUM("hz")) s.freq_hz = (uint32_t)strtoul(v, NULL, 0);
        if (NUM("calib")) s.calib_fe = atoi(v);
        if (NUM("dbm")) dbm = atof(v);
        if (NUM("ramp")) s.ramp_code = (uint8_t)atoi(v);
        if (NUM("duty")) s.pa_lf_duty = (uint8_t)atoi(v);
        if (NUM("slices")) s.pa_lf_slices = (uint8_t)atoi(v);
        if (NUM("fallback")) s.fallback = (uint8_t)atoi(v);
        if (NUM("rate")) s.rate = (uint32_t)strtoul(v, NULL, 0);
        if (NUM("fdev")) s.fdev_hz = (uint32_t)strtoul(v, NULL, 0);
        if (NUM("shape")) s.shape = (uint8_t)strtoul(v, NULL, 0);
        if (NUM("rxbw")) s.rx_bw = (uint8_t)strtoul(v, NULL, 0);
        if (NUM("n")) s.n = (uint16_t)strtoul(v, NULL, 0);
        if (NUM("timeout")) timeout = (uint32_t)strtoul(v, NULL, 0);
        if (NUM("max_ms")) max_ms = atoi(v);
        if (NUM("float")) is_float = atoi(v);
        if (NUM("rmin")) rmin = atof(v);
        if (NUM("peak")) peak = atof(v);
        if (NUM("table")) table = strcmp(v, "none") != 0;
        if (NUM("dmr")) dmr = atoi(v);
        if (NUM("chunk")) chunk = atoi(v);
        if (NUM("pll")) pll = atoi(v);
        if (NUM("how")) how = atoi(v);
        if (NUM("seg")) seg = atoi(v);
        if (NUM("gap")) gap = atoi(v);
        if (NUM("head")) head = atoi(v);
#undef NUM
    }
    s.power_code = lr2021_tx_power_code(dbm);
    if (max_ms > 30000)
        max_ms = 30000;
    if (!s.freq_hz)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "hz: the (corrected) frequency");
    uint8_t *b = NULL;
    size_t n = 0;
    if (pll > 0) { /* pll=RATE: the body is int16 Hz offsets, written to the PLL's word at RATE */
        b = recv_body(req, 256 * 1024);
        if (!b)
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body: int16 Hz, 1 byte to 256 KB");
        static fe_lr2021_pll_fm_t r;
        const int rc = fe_lr2021_pll_fm(&s, (const int16_t *)b, req->content_len / 2, (uint32_t)pll, how, seg, gap,
                                        head, &r);
        free(b);
        char j[512];
        snprintf(j, sizeof j,
                 "{\"ok\":%s,\"error\":\"%s\",\"sent\":%u,\"late_max_us\":%d,\"late_mean_us\":%.1f,"
                 "\"write_max_us\":%d,\"write_mean_us\":%.1f,\"air_us\":%lld,\"cpu_us\":%lld,\"scts\":%u,"
                 "\"gap\":%d,\"busy_seen\":%u,\"busy_max_ns\":%d,\"busy_mean_ns\":%.0f,\"status\":\"0x%04x\",\"step\":%d,\"esp_err\":\"%s\",\"rate\":%.1f}\n",
                 rc ? "false" : "true", rc ? fe_lr2021_error() : "", r.sent, r.late_max_us,
                 r.sent ? (double)r.late_sum_us / r.sent : 0.0, r.write_max_us,
                 r.sent ? (double)r.write_sum_us / r.sent : 0.0, (long long)r.air_us, (long long)r.cpu_us, r.scts,
                 r.gap, r.busy_seen, r.busy_max_ns, r.busy_seen ? (double)r.busy_sum_ns / r.busy_seen : 0.0,
                 (unsigned)r.status, r.step, esp_err_to_name(r.esp_err), r.rate_x10 / 10.0);
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, j);
    }
    if (s.mode != LR2021_TX_CW) {
        b = recv_body(req, 256 * 1024);
        if (!b)
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body: 1 byte to 256 KB");
        n = req->content_len;
        if (is_float && s.mode == LR2021_TX_IQ_POLAR) { /* float32 I, Q -> int8 I, Q in place (8 bytes to 2) */
            size_t ns = n / 8;
            float *iq = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
            if (!iq) {
                free(b);
                return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
            }
            memcpy(iq, b, n);
            lr2021_polar_iq8(iq, ns, (float)peak, (float)rmin, table ? &lr2021_am_w12_920 : NULL, (int8_t *)b);
            free(iq);
            n = 2 * ns;
        }
        if (dmr && s.mode == LR2021_TX_FSK4)
            lr2021_fsk4_from_dmr(b, n);
        if (!s.n) {
            const int bps = lr2021_tx_sample_bytes(s.mode);
            size_t samples = n / (size_t)(bps ? bps : 1);
            s.n = (uint16_t)(samples > LR2021_TX_MAX_RUN ? LR2021_TX_MAX_RUN : samples);
        }
    }
    lr2021_tx_stream_stats_t st = {0};
    int setup_ok = 0;
    int rc = fe_lr2021_tx_mode(&s, b, n, timeout, max_ms, chunk, &st, &setup_ok);
    free(b);
    char j[512];
    snprintf(j, sizeof j,
             "{\"ok\":%s,\"error\":\"%s\",\"setup_ok\":%d,\"n\":%u,\"bytes\":%u,\"runs\":%d,\"sent\":%u,\"refills\":%u,"
             "\"tx_flags\":%u,\"early\":%s,\"timed_out\":%s,\"air_us\":%lld}\n",
             rc ? "false" : "true", rc ? fe_lr2021_error() : "", setup_ok, s.n, (unsigned)n, st.runs, (unsigned)st.sent,
             st.refills, st.tx_flags, st.early ? "true" : "false", st.timed_out ? "true" : "false",
             (long long)(st.end_us ? st.end_us - st.key_us : 0));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, j);
}

/* POST /api/lr2021/spi?hz=N[&delay=NS]: the SPI clock (past 16 MHz is out of spec); without hz, just say it. */
static esp_err_t post_lr2021_spi(httpd_req_t *req)
{
    char q[48], v[16];
    int hz = 0, delay = 0;
    if (httpd_req_get_url_query_str(req, q, sizeof q) == ESP_OK) {
        if (httpd_query_key_value(q, "hz", v, sizeof v) == ESP_OK)
            hz = atoi(v);
        if (httpd_query_key_value(q, "delay", v, sizeof v) == ESP_OK)
            delay = atoi(v);
    }
    int r = fe_lr2021_spi(hz, delay);
    char out[48];
    snprintf(out, sizeof out, r < 0 ? "failed\n" : "%d Hz\n", r);
    return httpd_resp_sendstr(req, out);
}
#endif

static esp_err_t post_selftest(httpd_req_t *req)
{
    settings_set_flag("selftest");
    httpd_resp_sendstr(req, "restarting to run the self-test (about 20 s; then see the log)");
    xTaskCreate(restart_task, "restart", 2048, NULL, 5, NULL);
    return ESP_OK;
}

static esp_err_t get_rtl_regs(httpd_req_t *req)
{
    EXT_RAM_BSS_ATTR static char buf[4800]; /* httpd's one task */
    size_t n = fe_rtlsdr_regs_json(buf, sizeof buf);
    if (!n)
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no dongle");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, buf, (ssize_t)n);
}

static esp_err_t get_spectrum(httpd_req_t *req)
{
    enum { MAX_ROWS = 16, MAX_BINS = 512 };
    char q[32], v[16];
    uint32_t since = 0;
    if (httpd_req_get_url_query_str(req, q, sizeof q) == ESP_OK &&
        httpd_query_key_value(q, "since", v, sizeof v) == ESP_OK)
        since = (uint32_t)strtoul(v, NULL, 10);
    uint8_t *rows = heap_caps_malloc(MAX_ROWS * MAX_BINS, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    size_t cap = 256 + MAX_ROWS * (MAX_BINS * 4 / 3 + 8);
    char *out = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!rows || !out) {
        free(rows);
        free(out);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    }
    uint32_t seq;
    sdr_spectrum_info_t info;
    int n = sdr_spectrum_rows(since, rows, MAX_ROWS, &seq, &info, NULL);
    size_t len = (size_t)snprintf(out, cap, "{\"seq\":%lu,\"bins\":%d,\"row_ms\":%d,\"rate\":%.0f,\"center\":%.0f,"
                                  "\"rows\":[", (unsigned long)seq, info.bins, info.row_ms, info.rate, info.center_hz);
    for (int i = 0; i < n; i++) {
        size_t w = 0;
        if (i)
            out[len++] = ',';
        out[len++] = '"';
        mbedtls_base64_encode((unsigned char *)out + len, cap - len - 8, &w, rows + (size_t)i * info.bins,
                              (size_t)info.bins);
        len += w;
        out[len++] = '"';
    }
    len += (size_t)snprintf(out + len, cap - len, "]}");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t e = httpd_resp_send(req, out, (ssize_t)len);
    free(rows);
    free(out);
    return e;
}

static esp_err_t post_spike(httpd_req_t *req)
{
    settings_set_flag("spike");
    httpd_resp_sendstr(req, "restarting to run the USB spike once the RTL-SDR is in (about a minute; see the log)");
    xTaskCreate(restart_task, "restart", 2048, NULL, 5, NULL);
    return ESP_OK;
}
#endif

/* A profile: both cores' PCs at each tick for ms (?ms=, default 2000, at most 8000), counted by task and PC */
static esp_err_t get_prof(httpd_req_t *req)
{
    char q[32], v[12];
    int ms = 2000;
    if (httpd_req_get_url_query_str(req, q, sizeof q) == ESP_OK && httpd_query_key_value(q, "ms", v, sizeof v) == ESP_OK)
        ms = atoi(v);
    size_t len = 0;
    char *out = prof_run(ms, &len);
    if (!out) {
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_sendstr(req, "a profile is already running, or no memory\n");
    }
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t e = httpd_resp_send(req, out, (ssize_t)len);
    free(out);
    return e;
}

#if CONFIG_FREERTOS_USE_TRACE_FACILITY && CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
/* Each task's share of a core since the last ask, by its task number (the run-time counter is esp_timer us). */
static esp_err_t get_tasks(httpd_req_t *req)
{
    enum { MAXT = 64 };
    static uint32_t last_run[MAXT], last_num[MAXT];
    static int64_t last_us;
    /* uxTaskGetSystemState reads every task's stack high-water mark (a byte scan of each free stack, about 80 KB)
       inside the kernel's lock: both cores stop about 5 ms, longer than the LR2021 FIFO lasts, so a bench job
       measuring loses samples. Refused then, unless forced. */
    char q[32], v[8];
    const bool force = httpd_req_get_url_query_str(req, q, sizeof q) == ESP_OK &&
                       httpd_query_key_value(q, "force", v, sizeof v) == ESP_OK && v[0] == '1';
    if (bench_line_measuring() && !force) {
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_sendstr(req, "a bench job is measuring: this stops both cores about 5 ms (its stack scan) "
                                       "and loses samples; ?force=1 to ask anyway, or read cpu in /api/status\n");
    }
    TaskStatus_t *ts = heap_caps_malloc(MAXT * sizeof *ts, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *buf = heap_caps_malloc(MAXT * 64 + 64, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ts || !buf) {
        free(ts);
        free(buf);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no memory");
    }
    const int n = (int)uxTaskGetSystemState(ts, MAXT, NULL);
    const int64_t now = esp_timer_get_time();
    const double w = last_us ? (double)(now - last_us) / 100.0 : 0;
    size_t len = (size_t)snprintf(buf, 64, "%.1f s\ntask             core prio   %%  stack free\n", w / 1e4);
    for (int i = 0; i < n; i++) {
        const BaseType_t core = xTaskGetCoreID(ts[i].xHandle);
        uint32_t prev = 0;
        for (int k = 0; k < MAXT; k++)
            if (last_num[k] == ts[i].xTaskNumber) {
                prev = last_run[k];
                break;
            }
        /* stack free: the high-water mark, the least the task has had left since it started (bytes) */
        len += (size_t)snprintf(buf + len, 64, "%-16s %4s %4u %5.1f %6u\n", ts[i].pcTaskName,
                                core == tskNO_AFFINITY ? "any" : core ? "1" : "0", (unsigned)ts[i].uxCurrentPriority,
                                w > 0 ? (double)(uint32_t)(ts[i].ulRunTimeCounter - prev) / w : 0.0,
                                (unsigned)ts[i].usStackHighWaterMark);
    }
    memset(last_num, 0, sizeof last_num);
    for (int i = 0; i < n && i < MAXT; i++) {
        last_num[i] = ts[i].xTaskNumber;
        last_run[i] = (uint32_t)ts[i].ulRunTimeCounter;
    }
    last_us = now;
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t e = httpd_resp_send(req, buf, (ssize_t)len);
    free(ts);
    free(buf);
    return e;
}
#endif

#if CONFIG_RDOF_POWER_KEY_GPIO >= 0
static void power_off_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(500)); /* the answer out first */
    power_off("asked on the web page");
}

static esp_err_t post_power_off(httpd_req_t *req)
{
    httpd_resp_sendstr(req, "turning off; hold the power key to turn it on");
    xTaskCreate(power_off_task, "power_off", 3072, NULL, 5, NULL);
    return ESP_OK;
}
#endif

#if CONFIG_RDOF_OTA
static esp_err_t post_ota(httpd_req_t *req)
{
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    esp_ota_handle_t ota;
    if (!part || esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &ota) != ESP_OK)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no OTA partition");
    static char buf[2048];
    int left = (int)req->content_len;
    ESP_LOGI(TAG, "OTA: %d bytes to %s", left, part->label);
#if CONFIG_RDOF_SDR
    /* the SDR's front end and DSP out of the way while the image comes in (a loaded board starved the upload);
     * a good image restarts the board, a bad one resumes them */
    if (!sdr_pause(true))
        ESP_LOGW(TAG, "OTA: the SDR didn't stop in 2 s");
#define OTA_FAILED() sdr_pause(false)
#else
#define OTA_FAILED() ((void)0)
#endif
    while (left > 0) {
        int n = httpd_req_recv(req, buf, left < (int)sizeof buf ? left : (int)sizeof buf);
        if (n == HTTPD_SOCK_ERR_TIMEOUT)
            continue;
        if (n <= 0 || esp_ota_write(ota, buf, (size_t)n) != ESP_OK) {
            esp_ota_abort(ota);
            OTA_FAILED();
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "write failed");
        }
        left -= n;
    }
    if (esp_ota_end(ota) != ESP_OK || esp_ota_set_boot_partition(part) != ESP_OK) {
        OTA_FAILED();
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "image rejected");
    }
    httpd_resp_sendstr(req, "updated; restarting");
    xTaskCreate(restart_task, "restart", 2048, NULL, 5, NULL);
    return ESP_OK;
}
#endif

/* ── the board's own names and pages: every handler behind the Host and Origin checks ── */

/* Every httpd_register_uri_handler call in the program, the components' too, comes here (CMakeLists.txt wraps it):
 * the handler is registered behind origin_gate, which answers 403 to a request whose Host rdof_webapi_host_ok
 * refuses (not an address, a local name or one in web_hosts), or that rdof_webapi_origin_ok refuses (a method other
 * than GET, HEAD or OPTIONS with an Origin that isn't the board's own), and hands the rest to the handler with its
 * own user_ctx. A WebSocket handler keeps its own handler, and gets ws_origin as its pre-handshake callback: the
 * handshake is refused (403) on the same Host rule, or unless its Origin, when it has one, is the board's own. */
#define WEB_HANDLERS 64 /* httpd_config_t.max_uri_handlers */

esp_err_t __real_httpd_register_uri_handler(httpd_handle_t handle, const httpd_uri_t *uri);

typedef struct {
    esp_err_t (*handler)(httpd_req_t *r);
    void *user_ctx;
} gated_t;

EXT_RAM_BSS_ATTR static gated_t gated[WEB_HANDLERS];
static int ngated;

/* A header's value into out, or NULL if the request has none ("" if it doesn't fit). */
static const char *req_header(httpd_req_t *req, const char *name, char *out, size_t cap)
{
    if (!httpd_req_get_hdr_value_len(req, name))
        return NULL;
    if (httpd_req_get_hdr_value_str(req, name, out, cap) != ESP_OK)
        out[0] = 0;
    return out;
}

#define HOST_REFUSED "this name isn't the board's own: use its address, a .local name, or add the name to web_hosts"

/* The Host header into out (*host NULL when there's none); false when the board doesn't answer to it
   (rdof_webapi_host_ok), or it doesn't fit in cap. */
static bool host_ok(httpd_req_t *req, char *out, size_t cap, const char **host)
{
    const size_t n = httpd_req_get_hdr_value_len(req, "Host");
    *host = req_header(req, "Host", out, cap);
    return n < cap && rdof_webapi_host_ok(*host, g_web_hosts);
}

static esp_err_t origin_gate(httpd_req_t *req)
{
    const gated_t *g = req->user_ctx;
    req->user_ctx = g->user_ctx;
    char origin[128], host[128], fwd[128];
    const char *h;
    if (!host_ok(req, host, sizeof host, &h))
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, HOST_REFUSED);
    if (!rdof_webapi_origin_ok(http_method_str((enum http_method)req->method),
                               req_header(req, "Origin", origin, sizeof origin), h,
                               req_header(req, "X-Forwarded-Host", fwd, sizeof fwd)))
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "a page of another origin can't send this here");
    return g->handler(req);
}

#if CONFIG_HTTPD_WS_SUPPORT && !CONFIG_HTTPD_WS_PRE_HANDSHAKE_CB_SUPPORT
#error "web.c checks a WebSocket handshake's Origin: CONFIG_HTTPD_WS_PRE_HANDSHAKE_CB_SUPPORT=y"
#endif

/* A WebSocket handshake is a GET, but it opens a two-way link: it's asked as a POST is. */
static esp_err_t ws_origin(httpd_req_t *req)
{
    char origin[128], host[128], fwd[128];
    const char *h;
    if (!host_ok(req, host, sizeof host, &h)) {
        httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, HOST_REFUSED);
        return ESP_FAIL;
    }
    if (rdof_webapi_origin_ok("POST", req_header(req, "Origin", origin, sizeof origin), h,
                              req_header(req, "X-Forwarded-Host", fwd, sizeof fwd)))
        return ESP_OK;
    httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "a page of another origin can't open this here");
    return ESP_FAIL;
}

esp_err_t __wrap_httpd_register_uri_handler(httpd_handle_t handle, const httpd_uri_t *uri)
{
    if (uri && uri->is_websocket) {
        httpd_uri_t u = *uri;
        if (!u.ws_pre_handshake_cb)
            u.ws_pre_handshake_cb = ws_origin;
        return __real_httpd_register_uri_handler(handle, &u);
    }
    if (!uri || !uri->handler)
        return __real_httpd_register_uri_handler(handle, uri);
    if (ngated >= WEB_HANDLERS)
        return ESP_ERR_HTTPD_HANDLERS_FULL;
    gated_t *g = &gated[ngated];
    *g = (gated_t){uri->handler, uri->user_ctx};
    httpd_uri_t u = *uri;
    u.handler = origin_gate;
    u.user_ctx = g;
    const esp_err_t e = __real_httpd_register_uri_handler(handle, &u);
    if (e == ESP_OK)
        ngated++;
    return e;
}

void web_start(void)
{
    httpd_handle_t server;
    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    c.max_uri_handlers = WEB_HANDLERS;
#if CONFIG_RDOF_BENCH
    c.uri_match_fn = bench_uri_match; /* wildcards, and the bench API's /radios/{name}/link */
#else
    c.uri_match_fn = httpd_uri_match_wildcard;
#endif
    c.max_open_sockets = 8;    /* a page keeps several keep-alive connections open... */
    c.lru_purge_enable = true; /* ...so when they run out, the oldest idle one goes: a second viewer still gets in */
    c.stack_size = 8192;
    c.core_id = 0;
    if (httpd_start(&server, &c) != ESP_OK) {
        ESP_LOGE(TAG, "can't start the web server");
        return;
    }
    const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = get_page},
#if RDOF_WEB_PACKS
        {.uri = "/lang/*", .method = HTTP_GET, .handler = get_lang},
#endif
        {.uri = "/api/prof", .method = HTTP_GET, .handler = get_prof},
#if CONFIG_FREERTOS_USE_TRACE_FACILITY && CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
        {.uri = "/api/tasks", .method = HTTP_GET, .handler = get_tasks},
#endif
#if CONFIG_RDOF_SDR
        {.uri = "/api/selftest", .method = HTTP_POST, .handler = post_selftest},
        {.uri = "/api/spike", .method = HTTP_POST, .handler = post_spike},
        {.uri = "/api/spectrum", .method = HTTP_GET, .handler = get_spectrum},
        {.uri = "/api/rtl/regs", .method = HTTP_GET, .handler = get_rtl_regs},
#if CONFIG_RDOF_LR2021_LAB
        {.uri = "/api/lr2021/mem", .method = HTTP_GET, .handler = get_lr2021_mem},
        {.uri = "/api/lr2021/hold", .method = HTTP_POST, .handler = post_lr2021_hold},
        {.uri = "/api/lr2021/cmd", .method = HTTP_POST, .handler = post_lr2021_cmd},
        {.uri = "/api/lr2021/capture", .method = HTTP_GET, .handler = get_lr2021_capture},
        {.uri = "/api/lr2021/spi", .method = HTTP_POST, .handler = post_lr2021_spi},
        {.uri = "/api/lr2021/seq", .method = HTTP_POST, .handler = post_lr2021_seq},
        {.uri = "/api/lr2021/tx", .method = HTTP_POST, .handler = post_lr2021_tx},
        {.uri = "/api/lr2021/txmode", .method = HTTP_POST, .handler = post_lr2021_txmode},
        {.uri = "/api/lr2021/packet", .method = HTTP_POST, .handler = post_lr2021_packet},
        {.uri = "/api/lr2021/dmr_rx", .method = HTTP_POST, .handler = post_lr2021_dmr_rx},
        {.uri = "/api/lr2021/wake", .method = HTTP_POST, .handler = post_lr2021_wake},
#endif
#endif
#if CONFIG_RDOF_OTA
        {.uri = "/api/ota", .method = HTTP_POST, .handler = post_ota},
#endif
#if CONFIG_RDOF_POWER_KEY_GPIO >= 0
        {.uri = "/api/power_off", .method = HTTP_POST, .handler = post_power_off},
#endif
    };
    for (size_t i = 0; i < sizeof uris / sizeof uris[0]; i++)
        httpd_register_uri_handler(server, &uris[i]);
    for (const rdof_webapi_route_t *w = rdof_webapi_routes; w->path; w++) {
        const httpd_uri_t u = {.uri = w->path, .method = strcmp(w->method, "POST") ? HTTP_GET : HTTP_POST,
                               .handler = api_shared};
        httpd_register_uri_handler(server, &u);
    }
    crash_register(server);
#if CONFIG_RDOF_BENCH
    bench_api_register(server);
#endif
    netclock_http_register(server);
    wifilist_http_register(server);
}
