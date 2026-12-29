/* SPDX-License-Identifier: MIT */
/* How the CPU takes a decoded picture out of the decoder's memory: the bytes
 * against an independent formula for every address, and the loads against what
 * memory costs which no cache holds. Needs neither firmware nor a stream, and
 * says nothing about a decoder's output. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

/* What the production code loads from the surface. The CPU has one line at a
 * time: another one takes its place, and to come back means to fetch again. */
static const uint8_t *surface, *held;
static size_t surface_size, loads, fetches;
static uint32_t *fetched;
static void note(const void *src, size_t bytes)
{
    /* Stores copy from a local atom, unrelated to the surface array. */
    const uintptr_t at = (uintptr_t)src, base = (uintptr_t)surface;
    if (!surface || at < base || at - base >= surface_size) return;
    const size_t offset = (size_t)(at - base);
    CHECK(bytes <= surface_size - offset);
    /* An access of a device's memory must not straddle its own size. */
    CHECK(bytes == 16u && !(offset & 15u));
    ++loads;
    const size_t line = offset / 64u;
    if (held == surface + line * 64u) return;
    held = surface + line * 64u;
    ++fetches; ++fetched[line];
}
static void *noted_copy(void *dst, const void *src, size_t bytes)
{
    note(src, bytes);
    return memcpy(dst, src, bytes);
}
#define __builtin_memcpy(dst, src, bytes) noted_copy(dst, src, bytes)
#include "../../src/nouveau/nvdec/nvdec_h264.c"
#undef __builtin_memcpy

/* Independent byte-coordinate reference for Tegra's 16Bx2 sectors, two GOBs
 * high, as in test_nvdec_h264.c. */
static size_t tbl_address(uint32_t pitch, uint32_t x, uint32_t y)
{
    return (size_t)(y / 16u) * pitch * 16u + (size_t)(x / 64u) * 1024u +
           ((y & 8u) << 6) + ((x & 32u) << 3) + ((y & 6u) << 5) +
           ((x & 16u) << 1) + ((y & 1u) << 4) + (x & 15u);
}

static uint32_t random_state = 1;
static uint8_t random_byte(void)
{
    random_state = random_state * 1664525u + 1013904223u;
    return (uint8_t)(random_state >> 24);
}

static void picture(uint32_t pitch, uint32_t height, size_t source_offset, size_t target_offset)
{
    struct tg_nvdec_nv12_storage l;
    CHECK(tg_nvdec_nv12_storage_layout(pitch, height, &l));
    CHECK(l.chroma_offset == (size_t)pitch * height && l.linear_bytes == l.chroma_offset * 3 / 2);
    CHECK(l.tiled_bytes >= l.linear_bytes && !(l.tiled_bytes & 63u));
    uint8_t *source = malloc(l.tiled_bytes + 128), *copy = malloc(l.tiled_bytes + 128);
    /* Leave no trailing padding in one pass, even for the final UV tile. */
    const size_t target_size = l.linear_bytes + (target_offset ? 128u : 0u);
    uint8_t *target = malloc(target_size);
    CHECK(source && copy && target);
    for (size_t i = 0; i < l.tiled_bytes + 128; ++i) source[i] = random_byte();
    memcpy(copy, source, l.tiled_bytes + 128);
    memset(target, 0xa5, target_size);
    const uint8_t *from = source + source_offset;
    uint8_t *to = target + target_offset;

    CHECK(!tg_nvdec_nv12_readback(to, l.linear_bytes - 1, from, l.tiled_bytes, pitch, height));
    CHECK(!tg_nvdec_nv12_readback(to, l.linear_bytes, from, l.tiled_bytes - 1, pitch, height));
    CHECK(!tg_nvdec_nv12_readback(NULL, l.linear_bytes, from, l.tiled_bytes, pitch, height));
    CHECK(!tg_nvdec_nv12_readback(to, l.linear_bytes, NULL, l.tiled_bytes, pitch, height));
    CHECK(!tg_nvdec_nv12_readback(to, l.linear_bytes, from, l.tiled_bytes, pitch + 16, height));
    CHECK(!tg_nvdec_nv12_readback(to, l.linear_bytes, from, l.tiled_bytes, pitch, height + 8));
    CHECK(!tg_nvdec_nv12_readback(source, l.linear_bytes, from, l.tiled_bytes, pitch, height));
    CHECK(!tg_nvdec_nv12_readback(source + source_offset + l.tiled_bytes - 1, l.linear_bytes,
                                  from, l.tiled_bytes, pitch, height));
    for (size_t i = 0; i < target_size; ++i) CHECK(target[i] == 0xa5);

    surface = from; surface_size = l.tiled_bytes; held = NULL; loads = fetches = 0;
    fetched = calloc(l.tiled_bytes / 64u, sizeof(*fetched));
    CHECK(fetched);
    CHECK(tg_nvdec_nv12_readback(to, l.linear_bytes, from, l.tiled_bytes, pitch, height));
    surface = NULL;
    for (uint32_t plane = 0; plane < 2; ++plane) {
        const size_t offset = plane ? l.chroma_offset : 0;
        for (uint32_t y = 0; y < (plane ? height / 2u : height); ++y)
            for (uint32_t x = 0; x < pitch; ++x)
                CHECK(to[offset + (size_t)y * pitch + x] == from[offset + tbl_address(pitch, x, y)]);
    }
    for (size_t i = 0; i < target_offset; ++i) CHECK(target[i] == 0xa5);
    for (size_t i = target_offset + l.linear_bytes; i < target_size; ++i) CHECK(target[i] == 0xa5);
    CHECK(!memcmp(source, copy, l.tiled_bytes + 128));
    /* Everything of the picture once, in whole lines, and none of the rows
     * below it: 16 lines for a tile, or 8 for the half of one. */
    CHECK(loads == l.linear_bytes / 16u && fetches == l.linear_bytes / 64u);
    for (size_t i = 0; i < l.tiled_bytes / 64u; ++i) {
        const bool below = i * 64u >= l.chroma_offset && (height & 31u) &&
            (i * 64u - l.chroma_offset) / (16u * (size_t)pitch) == height / 32u && (i & 8u);
        CHECK(fetched[i] == (below ? 0u : 1u));
    }
    free(fetched); free(source); free(copy); free(target);
}

int main(void)
{
    static const uint32_t pitches[] = {64, 128, 192, 256, 320, 1280, 1920, 2048, 4096};
    static const uint32_t heights[] = {16, 32, 48, 64, 80, 368, 720, 1088};
    unsigned pictures = 0;
    struct tg_nvdec_nv12_storage l;
    CHECK(tbl_address(1280,16,0) == 32 && tbl_address(1280,32,0) == 256 && tbl_address(1280,0,1) == 16);
    CHECK(tbl_address(1280,0,8) == 512 && tbl_address(1280,64,0) == 1024 && tbl_address(1280,0,16) == 20480);
    CHECK(!tg_nvdec_nv12_storage_layout(0, 720, &l) && !tg_nvdec_nv12_storage_layout(1280, 0, &l));
    CHECK(!tg_nvdec_nv12_storage_layout(1279, 720, &l) && !tg_nvdec_nv12_storage_layout(1280, 719, &l));
    CHECK(!tg_nvdec_nv12_storage_layout(1280, 720, NULL));
    for (size_t p = 0; p < sizeof(pitches) / sizeof(pitches[0]); ++p)
        for (size_t h = 0; h < sizeof(heights) / sizeof(heights[0]); ++h) {
            if ((size_t)pitches[p] * heights[h] > 2048u * 1088u) continue;
            /* The escape packet leaves the picture four bytes off a line. */
            picture(pitches[p], heights[h], 0, 0);
            picture(pitches[p], heights[h], 0, 4);
            picture(pitches[p], heights[h], 1 + (p * 7 + h) % 63, 1 + (p + h * 5) % 63);
            pictures += 3;
        }
    printf("PASS: %u pictures of the decoder's memory read as an independent formula says, "
           "each line of 64 bytes loaded once and whole\n", pictures);
    return 0;
}
