/* SPDX-License-Identifier: MIT */
/* Copyright 2021 Alyssa Rosenzweig
 * Copyright The Asahi Linux Contributors
 * Derived from iomfb_v27.{c,h}, iomfb_template.{c,h}, iomfb_plane.h and
 * plane.c, using their MIT license option. See tests/V27-PROVENANCE.json. */
#include "AppleDcpIomfbV27Core.h"
#include <string.h>

static void put32(uint8_t *p, uint32_t v)
{
    for (unsigned int i = 0; i < 4; ++i)
        p[i] = (uint8_t)(v >> (8u * i));
}

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)v);
    put32(p + 4, (uint32_t)(v >> 32));
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
           (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

const char *asi_dcp_v27_method_tag(enum asi_dcp_v27_method method)
{
    static const char *const tags[] = {
        "A401", "A406", "A408", "A411", "A412", "A413", "A427",
        "A466", "A467", "A479", "A484"
    };
    if ((unsigned int)method >= ASI_DCP_V27_METHOD_COUNT)
        return NULL;
    return tags[(unsigned int)method];
}

static bool surface_valid(const struct asi_dcp_v27_surface *s)
{
    uint64_t bytes = (uint64_t)s->stride * s->height;
    /* Linux keeps scanout at 42 DMA bits, independently of the firmware
     * CPU's 41-bit untyped-buffer limit (dcp.c). This does not establish
     * that an IOVA is mapped; the owner must do so. */
    const uint64_t dma_limit = UINT64_C(1) << 42;
    return s->width != 0 && s->height != 0 &&
           (uint64_t)s->width * 4 <= s->stride &&
           bytes <= UINT32_MAX && bytes <= s->mapped_size &&
           s->iova != 0 && s->iova < dma_limit &&
           bytes <= dma_limit - s->iova;
}

static void surface_write(uint8_t *p, const struct asi_dcp_v27_surface *s)
{
    uint32_t bytes = s->stride * s->height;
    p[2] = (uint8_t)s->premultiplied;
    put32(p + 3, 1);       /* plane_cnt */
    put32(p + 7, 1);       /* plane_cnt2 */
    put32(p + 11, UINT32_C(0x42475241)); /* fourcc('A','R','G','B') */
    p[19] = 13;           /* DCP_XFER_FUNC_SDR */
    p[20] = 12;           /* DCP_COLORSPACE_NATIVE for RGB in plane.c */
    put32(p + 21, s->stride);
    p[25] = 1;            /* u16 pix_size */
    p[27] = 1;            /* pel_w */
    p[28] = 1;            /* pel_h */
    put32(p + 33, s->width);
    put32(p + 37, s->height);
    put32(p + 41, bytes);
    put64(p + 81, 1);      /* has_comp */
    put32(p + 89, s->width);
    put32(p + 93, s->height);
    put32(p + 105, s->stride);
    put32(p + 109, bytes);
    p[113] = 1;           /* u16 tile_size: one uncompressed pixel */
    p[115] = 1;
    p[116] = 1;
    put64(p + 329, 1);     /* has_planes; 3 * 80-byte plane records */
}

int asi_dcp_v27_surface_pack(void *out, size_t size,
                            const struct asi_dcp_v27_surface *surface)
{
    if (!out || !surface)
        return ASI_DCP_V27_ERR_ARGUMENT;
    if (size < ASI_DCP_V27_SURFACE_SIZE)
        return ASI_DCP_V27_ERR_SIZE;
    if (!surface_valid(surface))
        return ASI_DCP_V27_ERR_RANGE;
    memset(out, 0, ASI_DCP_V27_SURFACE_SIZE);
    surface_write(out, surface);
    return ASI_DCP_V27_OK;
}

static bool rect_valid(const struct asi_dcp_v27_rect *r)
{
    return r->width && r->height && r->x <= UINT32_MAX - r->width &&
           r->y <= UINT32_MAX - r->height;
}

static void rect_write(uint8_t *p, const struct asi_dcp_v27_rect *r)
{
    put32(p, r->x);
    put32(p + 4, r->y);
    put32(p + 8, r->width);
    put32(p + 12, r->height);
}

static uint64_t integer_nits_bits(uint32_t nits)
{
    unsigned int exponent = 0;
    uint32_t v = nits;
    if (!nits)
        return 0;
    while (v >>= 1)
        ++exponent;
    /* Exact IEEE754 double representation of any u32, without kernel FP. */
    return ((uint64_t)(exponent + 1023u) << 52) |
           ((uint64_t)(nits ^ (UINT32_C(1) << exponent)) << (52u - exponent));
}

int asi_dcp_v27_swap_pack(void *out, size_t size,
                         const struct asi_dcp_v27_swap *swap)
{
    uint8_t *p = out;
    if (!out || !swap)
        return ASI_DCP_V27_ERR_ARGUMENT;
    if (size < ASI_DCP_V27_SWAP_SIZE)
        return ASI_DCP_V27_ERR_SIZE;
    if (swap->enabled & ~(ASI_DCP_V27_BACKGROUND | UINT32_C(15)))
        return ASI_DCP_V27_ERR_RANGE;
    for (unsigned int i = 0; i < 4; ++i) {
        const struct asi_dcp_v27_plane *s = &swap->planes[i];
        if (!s->present)
            continue;
        if (!(swap->enabled & (UINT32_C(1) << i)) ||
            !surface_valid(&s->surface) || !rect_valid(&s->src) ||
            !rect_valid(&s->dst) ||
            (uint64_t)s->src.x + s->src.width > s->surface.width ||
            (uint64_t)s->src.y + s->src.height > s->surface.height)
            return ASI_DCP_V27_ERR_RANGE;
    }
    memset(p, 0, ASI_DCP_V27_SWAP_SIZE);
    put64(p, swap->timestamp);
    put64(p + 8, swap->timestamp ?
          (swap->previous_submit_timestamp ? swap->previous_submit_timestamp :
           swap->timestamp) : 0);
    put64(p + 48, swap->timestamp);
    put32(p + 0x98, swap->swap_id);
    put32(p + 0x14c, swap->enabled);
    put32(p + 0x150, swap->enabled);
    put32(p + 0x154, swap->background);
    p[0x354] = (uint8_t)swap->brightness_update;
    if (swap->brightness_update)
        put64(p + 0x35e, integer_nits_bits(swap->brightness_nits));
    for (unsigned int i = 0; i < 4; ++i) {
        const struct asi_dcp_v27_plane *s = &swap->planes[i];
        p[0xfeb + i] = (uint8_t)!s->present;
        if (!s->present)
            continue;
        rect_write(p + 0xac + 16u * i, &s->src);
        rect_write(p + 0x10c + 16u * i, &s->dst);
        surface_write(p + 0x6e0 + ASI_DCP_V27_SURFACE_SIZE * i, &s->surface);
        put64(p + 0xf90 + 8u * i, s->surface.iova);
    }
    put32(p + 0xfe2, (uint32_t)swap->clear);
    p[0xff0] = 1;         /* unkU32Ptr_null */
    p[0xff1] = 1;         /* unkU32out_null */
    return ASI_DCP_V27_OK;
}

int asi_dcp_v27_start_pack(void *out, size_t size, uint32_t swap_id,
                          uint64_t client, bool client_null)
{
    uint8_t *p = out;
    if (!out)
        return ASI_DCP_V27_ERR_ARGUMENT;
    if (size < ASI_DCP_V27_START_SIZE)
        return ASI_DCP_V27_ERR_SIZE;
    memset(p, 0, ASI_DCP_V27_START_SIZE);
    put32(p, swap_id);
    put64(p + 4, client);
    p[12] = (uint8_t)client_null;
    return ASI_DCP_V27_OK;
}

int asi_dcp_v27_start_reply(const void *data, size_t size,
                           uint32_t *swap_id, uint32_t *firmware_status)
{
    const uint8_t *p = data;
    if (!data || !swap_id || !firmware_status)
        return ASI_DCP_V27_ERR_ARGUMENT;
    if (size != 8)
        return ASI_DCP_V27_ERR_SIZE;
    *swap_id = get32(p);
    *firmware_status = get32(p + 4);
    return ASI_DCP_V27_OK;
}

int asi_dcp_v27_submit_reply_parse(const void *data, size_t size,
                                 struct asi_dcp_v27_submit_reply *reply)
{
    const uint8_t *p = data;
    if (!data || !reply)
        return ASI_DCP_V27_ERR_ARGUMENT;
    if (size != 0xc)
        return ASI_DCP_V27_ERR_SIZE;
    if (p[0] > 1)
        return ASI_DCP_V27_ERR_WIRE;
    reply->out_value = p[0] != 0;
    reply->out_u32 = get32(p + 1);
    reply->firmware_status = get32(p + 5);
    return ASI_DCP_V27_OK;
}

int asi_dcp_v27_completion_parse(unsigned int tag, const void *data, size_t size,
                               struct asi_dcp_v27_completion *completion)
{
    const uint8_t *p = data;
    if (!data || !completion)
        return ASI_DCP_V27_ERR_ARGUMENT;
    if (tag != ASI_DCP_V27_COMPLETE_TAG)
        return ASI_DCP_V27_ERR_WIRE;
    if (size != ASI_DCP_V27_COMPLETE_SIZE)
        return ASI_DCP_V27_ERR_SIZE;
    /* Eight fixed slots, but unused slots contain uninitialized firmware
     * memory. Never copy them, infer completions from them, or log them. */
    if (p[0x72c] > 1 || (!p[0x72c] && get32(p + 0x727) > 8))
        return ASI_DCP_V27_ERR_WIRE;
    completion->swap_id = get32(p);
    completion->data_present = p[0x72c] == 0;
    completion->info_count = completion->data_present ? get32(p + 0x727) : 0;
    return ASI_DCP_V27_OK;
}
