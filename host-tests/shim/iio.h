// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
/* The part of libiio 0.x's API rdofradio_iio.c calls, for the host test's fake (test_iio.c). */
#ifndef RDOF_SHIM_IIO_H
#define RDOF_SHIM_IIO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

struct iio_context;
struct iio_device;
struct iio_channel;
struct iio_buffer;

void iio_strerror(int err, char *dst, size_t len);
struct iio_context *iio_create_context_from_uri(const char *uri);
struct iio_context *iio_create_default_context(void);
void iio_context_destroy(struct iio_context *ctx);
int iio_context_set_timeout(struct iio_context *ctx, unsigned int timeout_ms);
struct iio_device *iio_context_find_device(const struct iio_context *ctx, const char *name);

struct iio_channel *iio_device_find_channel(const struct iio_device *dev, const char *name, bool output);
unsigned int iio_device_get_channels_count(const struct iio_device *dev);
struct iio_channel *iio_device_get_channel(const struct iio_device *dev, unsigned int index);
ssize_t iio_device_get_sample_size(const struct iio_device *dev);
int iio_device_set_kernel_buffers_count(const struct iio_device *dev, unsigned int nb_buffers);
int iio_device_reg_write(struct iio_device *dev, uint32_t address, uint32_t value);
ssize_t iio_device_attr_read(const struct iio_device *dev, const char *attr, char *dst, size_t len);
ssize_t iio_device_attr_write(const struct iio_device *dev, const char *attr, const char *src);
int iio_device_reg_read(struct iio_device *dev, uint32_t address, uint32_t *value);

bool iio_channel_is_scan_element(const struct iio_channel *chn);
void iio_channel_enable(struct iio_channel *chn);
void iio_channel_disable(struct iio_channel *chn);
const char *iio_channel_find_attr(const struct iio_channel *chn, const char *name);
ssize_t iio_channel_attr_read(const struct iio_channel *chn, const char *attr, char *dst, size_t len);
ssize_t iio_channel_attr_write(const struct iio_channel *chn, const char *attr, const char *src);
int iio_channel_attr_read_longlong(const struct iio_channel *chn, const char *attr, long long *val);
int iio_channel_attr_read_double(const struct iio_channel *chn, const char *attr, double *val);
int iio_channel_attr_write_longlong(const struct iio_channel *chn, const char *attr, long long val);
int iio_channel_attr_write_double(const struct iio_channel *chn, const char *attr, double val);
int iio_channel_attr_write_bool(const struct iio_channel *chn, const char *attr, bool val);

struct iio_buffer *iio_device_create_buffer(const struct iio_device *dev, size_t samples_count, bool cyclic);
void iio_buffer_destroy(struct iio_buffer *buf);
ssize_t iio_buffer_refill(struct iio_buffer *buf);
ssize_t iio_buffer_push(struct iio_buffer *buf);
void *iio_buffer_start(const struct iio_buffer *buf);
void *iio_buffer_end(const struct iio_buffer *buf);
ptrdiff_t iio_buffer_step(const struct iio_buffer *buf);
void *iio_buffer_first(const struct iio_buffer *buf, const struct iio_channel *chn);

#endif
