// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/*
 * The HAL on ESP-IDF (hal/esp_idf.c): ESP-IDF's SPI master with DMA (NSS driven by the peripheral), BUSY and
 * NRESET plain GPIOs, the IRQ a GPIO with a rising-edge interrupt.
 *
 * The handle (lr2021_config_t.mem) must be internal, DMA-capable RAM: MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA.
 */
#ifndef LR2021_HAL_ESP_IDF_H
#define LR2021_HAL_ESP_IDF_H

#include <stdbool.h>

#include "driver/spi_master.h"
#include "lr2021_hal.h"
#include "soc/soc_caps.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int spi_host;          /* SPI2_HOST or SPI3_HOST */
    int sck, mosi, miso, nss, busy, nreset;
    int irq;               /* the GPIO a DIO with IRQs drives, -1 for none */
    int pa_en;             /* a GPIO driven high while open (a front-end supply), -1 for none */
    int clock_hz;          /* 16 MHz at most (3.7.2); 0: 16 MHz */
    bool bus_initialized;  /* the app set up the bus already (shared with other devices) */
} lr2021_esp_cfg_t;

/* Set up the bus and pins into *hal. */
lr2021_err_t lr2021_hal_esp_open(const lr2021_esp_cfg_t *cfg, lr2021_hal_t *hal);
/* Transfers whose answer wasn't 4-aligned or a multiple of 4 long, so ESP-IDF's SPI driver allocated an internal DMA
 * buffer for it (the IRQ word, a register read). hal is one lr2021_hal_esp_open filled. */
uint32_t lr2021_hal_esp_bounces(const lr2021_hal_t *hal);
/* The longest transfer since the last call, in microseconds: what a reader that lost samples was waiting on. */
uint32_t lr2021_hal_esp_worst_us(lr2021_hal_t *hal);

#if SOC_SPI_SCT_SUPPORTED
/* SPI segmented transfers (ESP-IDF's SCT mode) on the HAL's own bus: the bus set up again with descs DMA descriptors
 * and *dev a half-duplex device with queue SCTs pending and cmd_bits / addr_bits command and address phases (sent
 * from each segment's conf buffer, so its DMA data can stay a multiple of 4 bytes: SCT's DMA stream needs that), in
 * SCT mode. hal's own transfers fail until _sct_end puts
 * the normal device back; call it after any _sct_begin, failed or not. *step: how far _sct_begin got (0 nothing
 * changed, 1 device removed, 2 bus freed, 3 bus set up, 4 device added). Not with a bus the app shares. */
esp_err_t lr2021_hal_esp_sct_begin(lr2021_hal_t *hal, int descs, int queue, int cmd_bits, int addr_bits,
                                  spi_device_handle_t *dev, int *step);
esp_err_t lr2021_hal_esp_sct_end(lr2021_hal_t *hal, spi_device_handle_t dev);
#endif

#ifdef __cplusplus
}
#endif

#endif
