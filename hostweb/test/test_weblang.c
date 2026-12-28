// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/* The language packs over HTTP. Built twice (host-tests/web.cmake): against a server with the packs of
 * host-tests/fixtures/weblang (RDOF_WEB_PACKS), and against one that's English only, whose page is the firmware's
 * file as it is (PAGE). */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "rdof/hostweb.h"
#if RDOF_WEB_PACKS
#include "rdof/webpacks.h"
#endif

static int fails, checks;
#define CHECK(c)                                                         \
    do {                                                                 \
        checks++;                                                        \
        if (!(c)) {                                                      \
            fails++;                                                     \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);          \
        }                                                                \
    } while (0)

static char out[256 * 1024];

/* The answer in out, its length in *n; the body, after the headers (which end in a NUL) */
static const char *ask(int port, const char *method, const char *path, size_t *n)
{
    char req[256];
    snprintf(req, sizeof req, "%s %s HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", method, path);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    size_t got = 0;
    if (!connect(fd, (struct sockaddr *)&a, sizeof a)) {
        (void)!write(fd, req, strlen(req));
        ssize_t r;
        while (got < sizeof out - 1 && (r = read(fd, out + got, sizeof out - 1 - got)) > 0)
            got += (size_t)r;
    }
    close(fd);
    out[got] = 0;
    char *body = strstr(out, "\r\n\r\n");
    if (!body) {
        *n = 0;
        return out;
    }
    body[2] = 0;
    body += 4;
    *n = got - (size_t)(body - out);
    return body;
}

int main(void)
{
    int port = rdof_hostweb_start("127.0.0.1", 0, "bench");
    CHECK(port > 0);
    size_t n;
    const char *body = ask(port, "GET", "/", &n);
    CHECK(!strncmp(out, "HTTP/1.1 200 ", 13));
    CHECK(strstr(body, "RadioFoundry Gateway") != NULL);
    CHECK(!strstr(out, "Content-Encoding"));
#if RDOF_WEB_PACKS
    CHECK(strstr(body, "rdof_lang") && strstr(body, "[\"xx\","));
    int packs = 0;
    for (const rdof_web_pack_t *p = rdof_web_packs; p->path; p++, packs++) {
        char len[64];
        snprintf(len, sizeof len, "\r\nContent-Length: %zu\r\n", p->len);
        body = ask(port, "GET", p->path, &n);
        CHECK(!strncmp(out, "HTTP/1.1 200 ", 13));
        CHECK(strstr(out, "\r\nContent-Type: text/javascript; charset=utf-8\r\n") != NULL);
        CHECK(strstr(out, "\r\nContent-Encoding: gzip\r\n") != NULL);
        CHECK(strstr(out, len) != NULL);
        CHECK(n == p->len && !memcmp(body, p->gz, n));
        CHECK(n > 2 && (uint8_t)body[0] == 0x1f && (uint8_t)body[1] == 0x8b);
        ask(port, "HEAD", p->path, &n);
        CHECK(strstr(out, len) != NULL && n == 0);
    }
    CHECK(packs == 2);
#else
    FILE *f = fopen(PAGE, "rb");
    CHECK(f != NULL);
    if (f) {
        static char want[sizeof out];
        const size_t w = fread(want, 1, sizeof want, f);
        fclose(f);
        CHECK(n == w && !memcmp(body, want, w));
    }
    CHECK(!strstr(body, "rdof_lang"));
    ask(port, "GET", "/lang/xx.js", &n);
    CHECK(!strncmp(out, "HTTP/1.1 404 ", 13));
#endif
    ask(port, "GET", "/lang/zz.js", &n);
    CHECK(!strncmp(out, "HTTP/1.1 404 ", 13));
    ask(port, "GET", "/lang/", &n);
    CHECK(!strncmp(out, "HTTP/1.1 404 ", 13));
    rdof_hostweb_stop();
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
