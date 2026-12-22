// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/* The web page's language packs, a C table tools/i18n.py makes at build time from the catalogs
 * (esp_idf/main/web/lang). Only in a build that carries one, with RDOF_WEB_PACKS defined. The servers send a pack
 * as it is, from flash. */
#ifndef RDOF_WEBPACKS_H
#define RDOF_WEBPACKS_H
#include <stddef.h>
#include <stdint.h>
typedef struct {
    const char *path; /* "/lang/<code>.js" */
    const uint8_t *gz;
    size_t len;
} rdof_web_pack_t;
extern const rdof_web_pack_t rdof_web_packs[]; /* ends with a NULL path */
#endif
