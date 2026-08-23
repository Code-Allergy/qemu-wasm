/*
 * rKernel browser in-memory block protocol
 *
 * Copyright (c) 2026 rKernel contributors
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This protocol is deliberately browser-specific.  Emscripten's POSIX file
 * backend routes QEMU block requests through a generic worker thread.  The
 * browser build has already placed its immutable boot media in MEMFS, so load
 * each file once and service the guest's block requests directly from memory.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "qobject/qdict.h"
#include "block/block-io.h"
#include "block/block_int.h"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#define RK_WEB_EXPORT EMSCRIPTEN_KEEPALIVE
#else
#define RK_WEB_EXPORT
#endif

enum {
    RK_WEB_BLOCK_OVMF_CODE,
    RK_WEB_BLOCK_OVMF_VARS,
    RK_WEB_BLOCK_DISK,
    RK_WEB_BLOCK_COUNT,
};

typedef struct RkWebBlockImage {
    uint8_t *data;
    int64_t length;
} RkWebBlockImage;

static RkWebBlockImage rk_web_block_images[RK_WEB_BLOCK_COUNT];

typedef struct BDRVRkMemState {
    uint8_t *data;
    int64_t length;
} BDRVRkMemState;

static void rkmem_parse_filename(const char *filename, QDict *options,
                                 Error **errp)
{
    bdrv_parse_filename_strip_prefix(filename, "rkmem:", options);
}

RK_WEB_EXPORT uintptr_t rk_web_block_allocate(unsigned int slot, size_t length)
{
    RkWebBlockImage *image;
    uint8_t *data;

    if (slot >= RK_WEB_BLOCK_COUNT || length > INT64_MAX) {
        return 0;
    }

    data = g_try_malloc(length);
    if (!data) {
        return 0;
    }

    image = &rk_web_block_images[slot];
    g_free(image->data);
    image->data = data;
    image->length = length;
    return (uintptr_t)data;
}

static int rkmem_image_slot(const char *filename)
{
    if (!strcmp(filename, "/rkernel/OVMF_CODE.fd")) {
        return RK_WEB_BLOCK_OVMF_CODE;
    }
    if (!strcmp(filename, "/rkernel/OVMF_VARS.fd")) {
        return RK_WEB_BLOCK_OVMF_VARS;
    }
    if (!strcmp(filename, "/rkernel/disk.img")) {
        return RK_WEB_BLOCK_DISK;
    }
    return -1;
}

static int rkmem_open(BlockDriverState *bs, QDict *options, int flags,
                      Error **errp)
{
    BDRVRkMemState *s = bs->opaque;
    const char *filename = qdict_get_try_str(options, "filename");
    RkWebBlockImage *image;
    int slot;

    if (!filename || !filename[0]) {
        error_setg(errp, "rkmem requires a MEMFS filename");
        return -EINVAL;
    }

    slot = rkmem_image_slot(filename);
    if (slot < 0) {
        error_setg(errp, "unrecognized rkmem image '%s'", filename);
        return -ENOENT;
    }
    image = &rk_web_block_images[slot];
    if (!image->data) {
        error_setg(errp, "rkmem image '%s' was not registered", filename);
        return -ENOENT;
    }
    qdict_del(options, "filename");

    s->data = image->data;
    s->length = image->length;
    bs->supported_write_flags = BDRV_REQ_FUA;
    return 0;
}

static int64_t coroutine_fn rkmem_co_getlength(BlockDriverState *bs)
{
    BDRVRkMemState *s = bs->opaque;

    return s->length;
}

static bool rkmem_range_valid(BDRVRkMemState *s, int64_t offset,
                              int64_t bytes)
{
    return offset >= 0 && bytes >= 0 && offset <= s->length &&
           bytes <= s->length - offset;
}

static int coroutine_fn rkmem_co_preadv(BlockDriverState *bs,
                                        int64_t offset, int64_t bytes,
                                        QEMUIOVector *qiov,
                                        BdrvRequestFlags flags)
{
    BDRVRkMemState *s = bs->opaque;

    if (!rkmem_range_valid(s, offset, bytes)) {
        return -EIO;
    }
    if (qemu_iovec_from_buf(qiov, 0, s->data + offset, bytes) != bytes) {
        return -EIO;
    }
    return 0;
}

static int coroutine_fn rkmem_co_pwritev(BlockDriverState *bs,
                                         int64_t offset, int64_t bytes,
                                         QEMUIOVector *qiov,
                                         BdrvRequestFlags flags)
{
    BDRVRkMemState *s = bs->opaque;

    if (!rkmem_range_valid(s, offset, bytes)) {
        return -ENOSPC;
    }
    if (qemu_iovec_to_buf(qiov, 0, s->data + offset, bytes) != bytes) {
        return -EIO;
    }
    return 0;
}

static int coroutine_fn rkmem_co_pwrite_zeroes(BlockDriverState *bs,
                                                int64_t offset,
                                                int64_t bytes,
                                                BdrvRequestFlags flags)
{
    BDRVRkMemState *s = bs->opaque;

    if (!rkmem_range_valid(s, offset, bytes)) {
        return -ENOSPC;
    }
    memset(s->data + offset, 0, bytes);
    return 0;
}

static int coroutine_fn rkmem_co_flush(BlockDriverState *bs)
{
    return 0;
}

static BlockDriver bdrv_rkmem = {
    .format_name = "rkmem",
    .protocol_name = "rkmem",
    .instance_size = sizeof(BDRVRkMemState),
    .bdrv_needs_filename = true,
    .bdrv_parse_filename = rkmem_parse_filename,
    .bdrv_open = rkmem_open,
    .bdrv_co_getlength = rkmem_co_getlength,
    .bdrv_co_preadv = rkmem_co_preadv,
    .bdrv_co_pwritev = rkmem_co_pwritev,
    .bdrv_co_pwrite_zeroes = rkmem_co_pwrite_zeroes,
    .bdrv_co_flush_to_disk = rkmem_co_flush,
};

static void bdrv_rkmem_init(void)
{
    bdrv_register(&bdrv_rkmem);
}

block_init(bdrv_rkmem_init);
