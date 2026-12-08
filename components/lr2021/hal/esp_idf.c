// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/*
 * The HAL on ESP-IDF (lr2021_hal_esp_idf.h): ESP-IDF's SPI master with DMA, NSS driven by the peripheral; BUSY and
 * NRESET plain GPIOs; the IRQ a GPIO with a rising-edge interrupt.
 */
#include "lr2021_hal_esp_idf.h"

#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_timer.h"
#include "driver/spi_master.h"
#include "esp_private/spi_master_internal.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define MAX_FIFO_FRAME 1028 /* a 1 KB FIFO transfer and its two status bytes, to 4 */
#define DMA_MIN 32          /* frames this long or longer go by interrupt: the task sleeps while DMA moves them */

typedef struct {
    lr2021_esp_cfg_t cfg;
    spi_device_handle_t spi;
    bool own_bus;
    SemaphoreHandle_t irq_sem; /* given by the IRQ pin's rising edge */
    uint32_t bounces;          /* transfers whose rx the SPI driver had to bounce */
    uint32_t worst_us;         /* the longest transfer since lr2021_hal_esp_worst_us last asked */
    int input_delay_ns;        /* the last set_clock's, to put the device back after an SCT run */
} esp_hal_t;

static IRAM_ATTR lr2021_err_t xfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len, size_t rx_len)
{
    esp_hal_t *h = ctx;
    if (!h->spi)
        return LR2021_ERR_INVALID_STATE; /* a clock change failed */
    if (rx_len && (((uintptr_t)rx | rx_len) & 3)) {
        /* The driver allocates an internal DMA buffer for this one, and IDF 5.5's clean-up copies from NULL when
         * that allocation fails: refuse it while internal DMA memory is short. (The largest block costs a heap
         * walk: callers that read often keep their frames a multiple of 4.) */
        if (heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL) < rx_len + 64)
            return LR2021_ERR_NO_MEM;
        h->bounces++;
    }
    spi_transaction_t t = {.length = len * 8, .rxlength = rx_len * 8, .tx_buffer = tx, .rx_buffer = rx_len ? rx : NULL};
    /* Short frames poll (an interrupt's latency is longer than the frame); long ones block on the transfer's
     * interrupt while the SPI's DMA fills rx. */
    const int64_t t0 = esp_timer_get_time();
    esp_err_t e = len >= DMA_MIN ? spi_device_transmit(h->spi, &t) : spi_device_polling_transmit(h->spi, &t);
    const uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
    if (us > h->worst_us)
        h->worst_us = us;
    return e;
}

static IRAM_ATTR int busy(void *ctx) { return gpio_get_level(((esp_hal_t *)ctx)->cfg.busy); }

static lr2021_err_t nreset(void *ctx, int level) { return gpio_set_level(((esp_hal_t *)ctx)->cfg.nreset, level); }

static void IRAM_ATTR irq_isr(void *arg)
{
    BaseType_t woke = pdFALSE;
    xSemaphoreGiveFromISR(((esp_hal_t *)arg)->irq_sem, &woke);
    if (woke)
        portYIELD_FROM_ISR();
}

static IRAM_ATTR bool wait_irq(void *ctx, int timeout_ms)
{
    esp_hal_t *h = ctx;
    if (!h->irq_sem)
        return false;
    xSemaphoreTake(h->irq_sem, 0); /* an edge from before: the level says what's pending now */
    if (gpio_get_level(h->cfg.irq))
        return true;
    TickType_t t = pdMS_TO_TICKS(timeout_ms);
    if (!t && timeout_ms > 0)
        t = 1; /* under a tick: one tick */
    return xSemaphoreTake(h->irq_sem, t) == pdTRUE || gpio_get_level(h->cfg.irq);
}

static IRAM_ATTR int irq(void *ctx)
{
    esp_hal_t *h = ctx;
    return h->cfg.irq >= 0 ? gpio_get_level(h->cfg.irq) : -1;
}

static esp_err_t add_device(esp_hal_t *h, int hz, int input_delay_ns)
{
    spi_device_interface_config_t dev = {.mode = 0, .clock_speed_hz = hz, .spics_io_num = h->cfg.nss,
                                         .queue_size = 1, .cs_ena_pretrans = 1, .input_delay_ns = input_delay_ns};
    return spi_bus_add_device(h->cfg.spi_host, &dev, &h->spi);
}

static lr2021_err_t set_clock(void *ctx, int hz, int input_delay_ns)
{
    esp_hal_t *h = ctx;
    if (h->spi) {
        esp_err_t e = spi_bus_remove_device(h->spi);
        if (e != ESP_OK)
            return e;
        h->spi = NULL;
    }
    h->cfg.clock_hz = hz;
    h->input_delay_ns = input_delay_ns;
    return add_device(h, hz, input_delay_ns);
}

static esp_err_t bus_init(esp_hal_t *h, int max_transfer_sz)
{
    spi_bus_config_t bus = {.mosi_io_num = h->cfg.mosi, .miso_io_num = h->cfg.miso, .sclk_io_num = h->cfg.sck,
                            .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = max_transfer_sz};
    return spi_bus_initialize(h->cfg.spi_host, &bus, SPI_DMA_CH_AUTO);
}

#if SOC_SPI_SCT_SUPPORTED
/* The bus again with descs DMA descriptors (each segment of an SCT takes two: its conf buffer and its frame) and a
 * half-duplex device, which SCT mode needs; the normal device and bus back at the end. */
esp_err_t lr2021_hal_esp_sct_begin(lr2021_hal_t *hal, int descs, int queue, int cmd_bits, int addr_bits,
                                  spi_device_handle_t *dev, int *step)
{
    esp_hal_t *h = hal->ctx;
    *dev = NULL;
    *step = 0;
    if (!h->own_bus || !h->spi)
        return ESP_ERR_INVALID_STATE;
    esp_err_t e = spi_bus_remove_device(h->spi);
    if (e != ESP_OK)
        return e;
    h->spi = NULL;
    *step = 1;
    if ((e = spi_bus_free(h->cfg.spi_host)) != ESP_OK)
        return e;
    *step = 2;
    if ((e = bus_init(h, descs * 4092)) != ESP_OK)
        return e;
    *step = 3;
    spi_device_interface_config_t c = {.mode = 0, .clock_speed_hz = h->cfg.clock_hz, .spics_io_num = h->cfg.nss,
                                       .queue_size = queue, .cs_ena_pretrans = 1, .flags = SPI_DEVICE_HALFDUPLEX,
                                       .command_bits = (uint8_t)cmd_bits, .address_bits = (uint8_t)addr_bits};
    if ((e = spi_bus_add_device(h->cfg.spi_host, &c, dev)) != ESP_OK)
        return e;
    *step = 4;
    return spi_bus_multi_trans_mode_enable(*dev, true);
}

esp_err_t lr2021_hal_esp_sct_end(lr2021_hal_t *hal, spi_device_handle_t dev)
{
    esp_hal_t *h = hal->ctx;
    if (dev) {
        spi_bus_multi_trans_mode_enable(dev, false);
        spi_bus_remove_device(dev);
    }
    if (h->spi)
        return ESP_OK; /* _sct_begin failed before it took the device */
    spi_bus_free(h->cfg.spi_host); /* fails harmlessly when _sct_begin's own free failed or came after */
    esp_err_t e = bus_init(h, MAX_FIFO_FRAME);
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE)
        return e;
    return add_device(h, h->cfg.clock_hz, h->input_delay_ns);
}
#endif

static void hal_close(void *ctx)
{
    esp_hal_t *h = ctx;
    if (h->irq_sem) {
        gpio_isr_handler_remove(h->cfg.irq);
        vSemaphoreDelete(h->irq_sem);
    }
    if (h->spi)
        spi_bus_remove_device(h->spi);
    if (h->own_bus)
        spi_bus_free(h->cfg.spi_host);
    if (h->cfg.pa_en >= 0)
        gpio_set_level(h->cfg.pa_en, 0);
    free(h);
}

static esp_err_t irq_setup(esp_hal_t *h)
{
    gpio_config_t g = {.pin_bit_mask = 1ULL << h->cfg.irq, .mode = GPIO_MODE_INPUT, .intr_type = GPIO_INTR_POSEDGE};
    esp_err_t e = gpio_config(&g);
    if (e != ESP_OK)
        return e;
    e = gpio_install_isr_service(0);
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) /* another driver installed it */
        return e;
    if (!(h->irq_sem = xSemaphoreCreateBinary()))
        return ESP_ERR_NO_MEM;
    return gpio_isr_handler_add(h->cfg.irq, irq_isr, h);
}

lr2021_err_t lr2021_hal_esp_open(const lr2021_esp_cfg_t *cfg, lr2021_hal_t *hal)
{
    esp_hal_t *h = heap_caps_calloc(1, sizeof *h, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!h)
        return LR2021_ERR_NO_MEM;
    h->cfg = *cfg;
    if (h->cfg.clock_hz <= 0 || h->cfg.clock_hz > 16000000)
        h->cfg.clock_hz = 16000000;
    if (cfg->pa_en >= 0) {
        gpio_config_t o = {.pin_bit_mask = 1ULL << cfg->pa_en, .mode = GPIO_MODE_OUTPUT};
        gpio_config(&o);
        gpio_set_level(cfg->pa_en, 1);
    }
    gpio_config_t in = {.pin_bit_mask = 1ULL << cfg->busy, .mode = GPIO_MODE_INPUT};
    gpio_config(&in);
    gpio_config_t rst = {.pin_bit_mask = 1ULL << cfg->nreset, .mode = GPIO_MODE_OUTPUT};
    gpio_config(&rst);
    gpio_set_level(cfg->nreset, 1);
    esp_err_t e = ESP_OK;
    if (!cfg->bus_initialized) {
        e = bus_init(h, MAX_FIFO_FRAME);
        h->own_bus = e == ESP_OK;
    }
    if (e == ESP_OK)
        e = add_device(h, h->cfg.clock_hz, 0);
    if (e == ESP_OK && cfg->irq >= 0)
        e = irq_setup(h);
    if (e != ESP_OK) {
        hal_close(h);
        return e;
    }
    *hal = (lr2021_hal_t){.ctx = h, .xfer = xfer, .busy = busy, .nreset = nreset, .set_clock = set_clock,
                          .close = hal_close};
    if (cfg->irq >= 0) {
        hal->wait_irq = wait_irq;
        hal->irq = irq;
    }
    return LR2021_OK;
}

uint32_t lr2021_hal_esp_bounces(const lr2021_hal_t *hal) { return ((const esp_hal_t *)hal->ctx)->bounces; }

uint32_t lr2021_hal_esp_worst_us(lr2021_hal_t *hal)
{
    esp_hal_t *h = hal->ctx;
    const uint32_t us = h->worst_us;
    h->worst_us = 0;
    return us;
}
