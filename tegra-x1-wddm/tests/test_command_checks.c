/* SPDX-License-Identifier: MIT */
/* core/command_stream.c decides about the usual packets first and asks all of
 * its checks only about the others. This compares it with the same file built
 * without these decisions: on every method, on random streams of what NVK
 * records, and on such streams after some damage. Both have to come to the
 * same verdict, report the same about a stream, make the same submission and
 * program state out of it, and look up the same pages.
 *
 * test-command-checks [rounds [first]]: one round takes about two seconds
 */
#include "../core/command_stream.h"
#include "../core/nvk_mme_programs.h"
#include "../core/present_halfturn.h"
#include "../core/submission.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TG_GPU_COMPLETE_CHECKS
#define tg_gpu_command_range_allowed           complete_command_range_allowed
#define tg_gpu_inspect_command_stream          complete_inspect_command_stream
#define tg_gpu_inspect_indirect_command_stream complete_inspect_indirect_command_stream
#define tg_gpu_prepare_command_stream          complete_prepare_command_stream
#define tg_gpu_prepare_indirect_command_stream complete_prepare_indirect_command_stream
#define tg_gpu_check_stream_mappings           complete_check_stream_mappings
#define tg_gpu_check_command_mappings          complete_check_command_mappings
#include "../core/command_stream.c"
#undef tg_gpu_command_range_allowed
#undef tg_gpu_inspect_command_stream
#undef tg_gpu_inspect_indirect_command_stream
#undef tg_gpu_prepare_command_stream
#undef tg_gpu_prepare_indirect_command_stream
#undef tg_gpu_check_stream_mappings
#undef tg_gpu_check_command_mappings

#define INCR(subchannel, method, count) \
    (0x20000000u | (uint32_t)(count) << 16 | (uint32_t)(subchannel) << 13 | (uint32_t)(method) >> 2)
#define NONINCR(subchannel, method, count) (INCR(subchannel, method, count) ^ 0x40000000u)
#define IMMD(subchannel, method, data)     (INCR(subchannel, method, data) ^ 0xa0000000u)
#define ONEINCR(subchannel, method, count) (INCR(subchannel, method, count) ^ 0x80000000u)
#define MACRO(slot, count)                 ONEINCR(0, NVB197_CALL_MME_MACRO(NVK_MME_##slot), count)

/* Give the generator and both preparation copies the same headroom. */
enum { STREAM_CAPACITY = TG_GPU_COMMAND_CAPTURE_BYTES / 4 + 0x4000 };

static uint64_t seed;
static unsigned round_number;
static struct { unsigned long packets, streams, prepared, mapped, damaged, complete, quick; } done;

static uint32_t any(void)
{
    uint64_t x = seed += UINT64_C(0x9e3779b97f4a7c15);
    x = (x ^ x >> 30) * UINT64_C(0xbf58476d1ce4e5b9);
    x = (x ^ x >> 27) * UINT64_C(0x94d049bb133111eb);
    return (uint32_t)(x >> 32);
}

static uint32_t below(uint32_t n) { return any() % n; }
static bool one_in(uint32_t n) { return !below(n); }
/* What makes the greatest difference within a kind of packet: every_kind() goes through all of it. */
static uint32_t turn;
static uint32_t choice(uint32_t n) { return turn ? (turn - 1) % n : below(n); }

/* The pages which a check has asked for, each once with the kind of access */
struct lookups {
    unsigned calls, pages, run;
    uint32_t page[1 << 12];
    struct { unsigned run; uint32_t page; } known[1 << 13];
};
static struct lookups asked_complete, asked_quick;
static uint32_t page_table; /* Which of the page tables is in force. In the first one everything is mapped. */

static bool look_up(struct lookups *asked, uint32_t page, bool add)
{
    uint32_t i = page * 0x9e3779b1u >> 19;
    while (asked->known[i].run == asked->run) {
        if (asked->known[i].page == page)
            return true;
        i = (i + 1) % (1 << 13);
    }
    if (add) {
        asked->known[i].run = asked->run;
        asked->known[i].page = page;
        asked->page[asked->pages++] = page;
    }
    return false;
}

/* Programs and tables are read-only, the rest is writable, with some pages which are not what they should be. */
#define READ_ONLY_BASE UINT64_C(0x100000000)
static bool page_allows(uint64_t page, enum tg_gpu_pitch_access access)
{
    if (!page_table)
        return true;
    const uint32_t odd = ((uint32_t)page ^ page_table) * 0x9e3779b1u >> 25;
    const bool read_only = (page >= READ_ONLY_BASE >> TG_GPU_PAGE_SHIFT) != (odd == 1);
    return odd && (access == TG_GPU_PITCH_READ || read_only == (access == TG_GPU_PITCH_READ_ONLY));
}

static bool mapped(void *data, uint64_t base, uint64_t end, enum tg_gpu_pitch_access access)
{
    struct lookups *asked = data;
    bool allowed = base < end && end <= TG_GPU_VA_LIMIT;
    asked->calls++;
    for (uint64_t page = base >> TG_GPU_PAGE_SHIFT; allowed && page <= (end - 1) >> TG_GPU_PAGE_SHIFT; page++) {
        if (asked->pages < 1 << 12)
            look_up(asked, (uint32_t)(page << 2 | access), true);
        allowed = page_allows(page, access);
    }
    return allowed;
}

static bool same_lookups(void)
{
    if (asked_quick.calls > asked_complete.calls || asked_quick.pages != asked_complete.pages)
        return false;
    for (unsigned i = 0; i < asked_quick.pages; i++) {
        if (!look_up(&asked_complete, asked_quick.page[i], false))
            return false;
    }
    return true;
}

static bool same_info(const struct tg_gpu_command_info *a, const struct tg_gpu_command_info *b)
{
#define SAME(field) !memcmp(&a->field, &b->field, sizeof(a->field))
    return SAME(va_end) && SAME(reserved_base) && SAME(programs) && SAME(texture_pool) &&
           SAME(requires_texture_pool) && SAME(compute_slm) && SAME(required_compute_slm_per_tpc) &&
           SAME(requires_program) && SAME(uploads_mme) && SAME(requires_mme) && SAME(requires_cb0) &&
           SAME(may_use_cb0) && SAME(may_use_texture_pool) && SAME(has_qmd) && SAME(cb0_end);
#undef SAME
}

static void failed(const char *what, const uint32_t *words, size_t count)
{
    printf("round %u: %s after %lu packets and %lu streams\n", round_number, what, done.packets, done.streams);
    for (size_t i = 0; i < count && i < 400; i++)
        printf("%08x%c", words[i], i % 8 == 7 ? '\n' : ' ');
    puts("");
    exit(1);
}

/* The second check on its own, with whatever it is given */
static bool compare_mappings(const uint32_t *words, size_t count, const struct tg_gpu_submit_indirect *indirect,
                             const struct tg_gpu_program_state *before)
{
    struct tg_gpu_program_state complete = *before, quick = *before;
    asked_complete.run++, asked_complete.calls = asked_complete.pages = 0;
    asked_quick.run++, asked_quick.calls = asked_quick.pages = 0;
    const bool a = complete_check_stream_mappings(words, count * 4, indirect, &complete, mapped, &asked_complete);
    const bool b = tg_gpu_check_stream_mappings(words, count * 4, indirect, &quick, mapped, &asked_quick);
    if (a != b)
        failed(a ? "mappings refused" : "mappings accepted", words, count);
    if (memcmp(&complete, &quick, sizeof(quick)) || (!a && memcmp(before, &quick, sizeof(quick))))
        failed("other program state", words, count);
    if (!same_lookups())
        failed("other lookups", words, count);
    done.complete += asked_complete.calls;
    done.quick += asked_quick.calls;
    return a;
}

/* Both checks as they are made for a submission */
static bool compare(const uint32_t *words, size_t count, const struct tg_gpu_submit_indirect *indirect,
                    const struct tg_gpu_command_va *va, const struct tg_gpu_program_state *before)
{
    static uint32_t complete_words[STREAM_CAPACITY], quick_words[STREAM_CAPACITY];
    if (count > STREAM_CAPACITY)
        failed("too many words to compare", words, count);
    struct tg_gpu_command_info complete, quick, untouched;
    memset(&untouched, 0x5a, sizeof(untouched));
    memcpy(&complete, &untouched, sizeof(complete));
    memcpy(&quick, &untouched, sizeof(quick));
    const size_t bytes = count * 4;
    bool a = indirect ? complete_inspect_indirect_command_stream(words, bytes, indirect, va, &complete)
                      : complete_inspect_command_stream(words, bytes, va, &complete);
    bool b = indirect ? tg_gpu_inspect_indirect_command_stream(words, bytes, indirect, va, &quick)
                      : tg_gpu_inspect_command_stream(words, bytes, va, &quick);
    if (a != b)
        failed(a ? "refused" : "accepted", words, count);
    if (a ? !same_info(&complete, &quick) : memcmp(&quick, &untouched, sizeof(quick)) != 0)
        failed("other information", words, count);

    memcpy(complete_words, words, bytes);
    memcpy(quick_words, words, bytes);
    a = indirect ? complete_prepare_indirect_command_stream(complete_words, bytes, indirect, va, &complete)
                 : complete_prepare_command_stream(complete_words, bytes, va, &complete);
    b = indirect ? tg_gpu_prepare_indirect_command_stream(quick_words, bytes, indirect, va, &quick)
                 : tg_gpu_prepare_command_stream(quick_words, bytes, va, &quick);
    if (a != b)
        failed(a ? "refused when prepared" : "accepted when prepared", words, count);
    if (memcmp(complete_words, quick_words, bytes))
        failed("another submission", words, count);
    if (a && !same_info(&complete, &quick))
        failed("other information when prepared", words, count);
    done.prepared += a;
    const bool c = compare_mappings(quick_words, count, indirect, before);
    done.mapped += a && c;
    return a && c;
}

/* Every method */

static uint32_t odd(uint32_t value)
{
    switch (below(6)) {
    case 0: return value ^ 1u << below(32);
    case 1: return value + 1;
    case 2: return value - 1;
    case 3: return 0;
    case 4: return 1u << below(32);
    default: return any();
    }
}

/* What a draw needs, if it does not come from a preceding submission, and a wait for the GPU */
static const uint32_t settings[] = {
    INCR(0, TG_GPU_NVK_MME_ZERO_ADDR_HI, 2), 0, 0x4000,
    INCR(0, NVB197_SET_PROGRAM_REGION_A, 2), 1, 0,
    INCR(0, NVB197_SET_TEX_HEADER_POOL_A, 3), 1, 0x8000, 0,
    INCR(0, NVB197_SET_TEX_SAMPLER_POOL_A, 3), 1, 0x9000, 0,
    IMMD(0, NVB06F_WFI, NVB06F_WFI_SCOPE_ALL),
};
/* An indirect draw is only accepted if the GPU has nothing to do any more. */
static const uint32_t indirect_draw[] = {MACRO(DRAW_INDIRECT, 6), 1, 0};
static const struct tg_gpu_submit_indirect arguments = {0x70000, 16, 0};
/* The driver's own memory is behind everything else. */
static const struct tg_gpu_command_va usual_va = {TG_GPU_VA_LIMIT, TG_GPU_VA_LIMIT - (1u << 20), TG_GPU_VA_LIMIT};

static void one_packet(uint32_t header, uint32_t count, bool settled)
{
    static uint32_t words[64 + 0x2000];
    const struct tg_gpu_program_state programs = {
        .end = {READ_ONLY_BASE * 2, READ_ONLY_BASE * 2}, .graphics_enabled = below(64),
        .graphics_offset = {0x30, 0x1030, 0x1fb0, 0x30, 0x40b0, 0x1030},
    };
    size_t at = settled ? sizeof(settings) / 4 : 0;
    memcpy(words, settings, at * 4);
    words[at++] = header;
    const size_t payload = header >> 29 == NVB06F_DMA_IMMD_OPCODE_VALUE ? 0 : count;
    const uint32_t kind = below(4);
    for (size_t i = 0; i < payload; i++)
        words[at + i] = kind == 0 ? 0 : kind == 1 ? below(8) : kind == 2 ? 0x100u << below(12) : any();
    at += payload;
    if (settled) {
        memcpy(words + at, indirect_draw, sizeof(indirect_draw));
        at += sizeof(indirect_draw) / 4;
    } else if (one_in(16)) {
        at -= payload != 0; /* Cut off */
    }
    struct tg_gpu_command_info complete = {0}, quick = {0};
    const struct tg_gpu_submit_indirect *const indirect = settled ? &arguments : NULL;
    const bool a = indirect ? complete_inspect_indirect_command_stream(words, at * 4, indirect, &usual_va, &complete)
                            : complete_inspect_command_stream(words, at * 4, &usual_va, &complete);
    const bool b = indirect ? tg_gpu_inspect_indirect_command_stream(words, at * 4, indirect, &usual_va, &quick)
                            : tg_gpu_inspect_command_stream(words, at * 4, &usual_va, &quick);
    if (a != b)
        failed(a ? "packet refused" : "packet accepted", words, at);
    if (!same_info(&complete, &quick))
        failed("other information about a packet", words, at);
    compare_mappings(words, at, indirect, &programs);
    done.packets++;
}

static void every_method(void)
{
    page_table = 0;
    for (uint32_t method = 0; method < 0x4000; method += 4) {
        static const uint32_t ops[] = {NVB06F_DMA_INCR_OPCODE_VALUE, NVB06F_DMA_NONINCR_OPCODE_VALUE,
                                       NVB06F_DMA_IMMD_OPCODE_VALUE, NVB06F_DMA_ONEINCR_OPCODE_VALUE};
        for (unsigned op = 0; op < 4; op++) {
            const uint32_t header = ops[op] << 29 | method >> 2;
            for (uint32_t count = 0; count <= 34; count++) {
                one_packet(header | count << 16, count, false);
                one_packet(header | count << 16, count, true);
            }
            one_packet(header | 0x1fffu << 16, 0x1fff, false);
        }
        /* The other engines, reserved bits and operations */
        for (unsigned i = 0; i < 24; i++) {
            const uint32_t count = below(8);
            one_packet((any() & 0xe000f000u) | count << 16 | method >> 2, count, i % 2);
        }
    }
}

/* Streams of what NVK records */

static uint32_t stream[STREAM_CAPACITY];
static size_t stream_words;
static uint32_t spoil; /* One in so many words is not what it should be. */

static void require_space(size_t count)
{
    if (count > STREAM_CAPACITY - stream_words)
        failed("generated stream too large", stream, stream_words);
}

static void put(uint32_t word)
{
    require_space(1);
    stream[stream_words++] = spoil && one_in(spoil) ? odd(word) : word;
}

static void put_all(const uint32_t *words, size_t count)
{
    require_space(count);
    memcpy(stream + stream_words, words, count * 4);
    stream_words += count;
}

static void put_address(uint64_t address)
{
    put((uint32_t)(address >> 32));
    put((uint32_t)address);
}

/* A few pages again and again, many of them with the same place in a small table, and sometimes others */
static uint64_t in_pages(uint64_t base, uint32_t alignment)
{
    const uint32_t page = one_in(4) ? below(0x1000) : below(4) * 64 + below(5);
    return base + ((((uint64_t)page << TG_GPU_PAGE_SHIFT) + below(1u << TG_GPU_PAGE_SHIFT)) & ~(uint64_t)(alignment - 1));
}

static uint64_t data(uint32_t alignment) { return in_pages(0x10000000, alignment); }
static uint64_t fixed(uint32_t alignment) { return in_pages(READ_ONLY_BASE * 2, alignment); }

static void draw(void)
{
    const uint32_t words = below(2) ? 5 : 6;
    put(words == 5 ? MACRO(DRAW, 5) : MACRO(DRAW_INDEXED, 6));
    for (uint32_t i = 0; i < words; i++)
        put(any());
}

/* Without a macro: draws of one word each, or the start and the count of a large one */
static void raw_draw(void)
{
    static const uint16_t packed[] = {
        NVB197_DRAW_VERTEX_ARRAY_BEGIN_END_INSTANCE_FIRST, NVB197_DRAW_INDEX_BUFFER16_BEGIN_END_INSTANCE_FIRST,
        NVB197_DRAW_INDEX_BUFFER32_BEGIN_END_INSTANCE_FIRST, NVB197_DRAW_VERTEX_ARRAY_BEGIN_END_INSTANCE_SUBSEQUENT,
        NVB197_DRAW_INDEX_BUFFER16_BEGIN_END_INSTANCE_SUBSEQUENT, NVB197_DRAW_INDEX_BUFFER32_BEGIN_END_INSTANCE_SUBSEQUENT,
    };
    const uint32_t kind = choice(8);
    if (kind < 6) {
        const uint32_t count = 1 + below(one_in(8) ? 1024 : 8);
        put(NONINCR(0, packed[kind], count));
        for (uint32_t i = 0; i < count; i++)
            put(any());
        return;
    }
    const uint32_t start = kind == 6 ? NVB197_SET_VERTEX_ARRAY_START : NVB197_SET_INDEX_BUFFER_F;
    if (one_in(4)) { /* no draw, and one from there */
        put(INCR(0, start, 1));
        put(any());
        return;
    }
    const uint32_t values = one_in(16) ? 3 : 2; /* The third is something else behind the draw. */
    put(IMMD(0, NVB197_BEGIN, below(16)));
    put(INCR(0, start, values));
    for (uint32_t i = 0; i < values; i++)
        put(any());
    put(IMMD(0, NVB197_END, 0));
}

static void constant_buffer(void)
{
    const uint32_t group = NVB197_BIND_GROUP_CONSTANT_BUFFER(choice(5));
    const uint32_t value = (1 + below(15)) << 4 | 1;
    put(INCR(0, NVB197_SET_CONSTANT_BUFFER_SELECTOR_A, 3));
    put(one_in(8) ? 0x100u << below(9) : 0x100 * (1 + below(16)));
    put_address(data(256));
    if (one_in(6)) {
        put(INCR(0, group, 1));
        put(value);
    } else {
        put(IMMD(0, group, value));
    }
    put(MACRO(SELECT_CB0, 1));
    put(0);
}

static void root_constants(void)
{
    const uint32_t offset = below(TG_GPU_NVK_DRAW_CB0_BYTES / 4);
    const uint32_t most = TG_GPU_NVK_DRAW_CB0_BYTES / 4 - offset;
    const uint32_t words = 1 + below(one_in(8) ? most : most < 8 ? most : 8);
    put(ONEINCR(0, NVB197_LOAD_CONSTANT_BUFFER_OFFSET, 1 + words));
    put(offset * 4);
    for (uint32_t i = 0; i < words; i++)
        put(any());
}

/* Program and switch of a stage are set together or on their own, in any order. */
static void program(void)
{
    const uint32_t stage = turn || one_in(3) ? choice(TG_GPU_GRAPHICS_PROGRAMS) : one_in(2) ? 1 : 5;
    const uint32_t offset = 0x30 + 0x80 * below(one_in(2) ? 63 : 0x4000), parts = 1 + below(4);
    if (parts != 1) {
        if (offset < 0x2000 && below(2)) {
            put(IMMD(0, NVB197_SET_PIPELINE_PROGRAM(stage), offset));
        } else {
            put(INCR(0, NVB197_SET_PIPELINE_PROGRAM(stage), 1));
            put(offset);
        }
    }
    if (parts <= 2)
        put(IMMD(0, NVB197_SET_PIPELINE_SHADER(stage), stage << 4 | below(2)));
    if (one_in(12)) {
        put(INCR(0, NVB197_SET_PIPELINE_SHADER(stage), 2));
        put(stage << 4 | below(2));
        put(offset);
    }
}

static void macro(void)
{
    const uint32_t range = one_in(6) ? 0 : 4 + below(0x4000);
    switch (choice(13)) {
    case 0: case 1: case 2:
        put(MACRO(BIND_VB, 4)), put(below(32)), put_address(one_in(16) ? 0 : data(4)), put(range);
        break;
    case 3:
        put(MACRO(BIND_IB, 4)), put_address(one_in(16) ? 0 : data(2)), put(range), put(below(3));
        break;
    case 4: put(MACRO(CLEAR, 2)), put(below(2048) << 10 | 0x3c), put(1 + below(2)); break;
    case 5: put(MACRO(UPDATE_WINDOW_CLIP, 1)), put(any()); break;
    case 6: put(MACRO(SET_VB_ENABLES, 1)), put(any()); break;
    case 7: put(MACRO(SET_VB_STRIDE, 1)), put(any()); break;
    case 8: put(MACRO(SET_ANTI_ALIAS, 1)), put(any()); break;
    case 9: put(MACRO(SET_WRITE_MASK, 2)), put(below(9)), put(any()); break;
    case 10: put(MACRO(SET_VIEWPORT_MIN_MAX_Z, 3)), put(below(16)), put(any()), put(any()); break;
    case 11: put(MACRO(SET_Z_CLAMP, 1)), put(any()); break;
    default:
        put(below(2) ? MACRO(WRITE_CS_INVOCATIONS, 2) : MACRO(SET_TESS_PARAMS, 1));
        if (stream[stream_words - 1] == MACRO(WRITE_CS_INVOCATIONS, 2))
            put_address(data(8));
        else
            put(any());
        break;
    }
}

static void color_target_or_none(void)
{
    const uint32_t block_height = below(6);
    const bool disabled = one_in(4), layered = one_in(8);
    const uint32_t width = 16 * (1 + below(80)), height = 1 + below(720);
    const uint32_t layer_words = width * ((height + (8u << block_height) - 1) & ~((8u << block_height) - 1));
    put(INCR(0, NVB197_SET_COLOR_TARGET_A(below(3) ? 0 : below(8)), 9));
    put_address(disabled ? 0 : data(512u << block_height));
    put(disabled ? 64 : width);
    put(disabled ? 0 : height);
    put(disabled ? NVB197_SET_COLOR_TARGET_FORMAT_V_DISABLED : NVB197_SET_COLOR_TARGET_FORMAT_V_A8R8G8B8);
    put(disabled ? 0 : block_height << 4);
    put(layered ? 2 : 1);
    put(disabled ? 0 : (layer_words + (128u << block_height) - 1) & ~((128u << block_height) - 1));
    put(0);
}

static void single(uint32_t method, uint32_t value)
{
    if (value < 0x2000 && !one_in(4)) {
        put(IMMD(0, method, value));
    } else {
        put(INCR(0, method, 1));
        put(value);
    }
}

static void depth_target_or_none(void)
{
    if (one_in(3)) {
        single(NVB197_SET_ZT_SELECT, 0);
        return;
    }
    const uint32_t block_height = below(6);
    put(INCR(0, NVB197_SET_ZT_A, 5));
    put_address(data(512u << block_height));
    put(NVB197_SET_ZT_FORMAT_V_Z24S8);
    put(block_height << 4);
    put(0);
    single(NVB197_SET_ZT_SELECT, 1);
    put(INCR(0, NVB197_SET_ZT_SIZE_A, 3));
    put(16 * (1 + below(80)));
    put(1 + below(720));
    put(1);
    single(NVB197_SET_ZT_LAYER, 0);
}

static void report(void)
{
    const uint32_t engine = one_in(4);
    const bool release = engine || one_in(3);
    put(INCR(engine, NVB197_SET_REPORT_SEMAPHORE_A, 4));
    put_address(data(16));
    put(any());
    put(engine ? 0 : release ?
        NVDEF(NVB197, SET_REPORT_SEMAPHORE_D, OPERATION, RELEASE) |
        NVDEF(NVB197, SET_REPORT_SEMAPHORE_D, PIPELINE_LOCATION, ALL) |
        NVDEF(NVB197, SET_REPORT_SEMAPHORE_D, STRUCTURE_SIZE, ONE_WORD) :
        NVDEF(NVB197, SET_REPORT_SEMAPHORE_D, OPERATION, REPORT_ONLY) |
        NVDEF(NVB197, SET_REPORT_SEMAPHORE_D, PIPELINE_LOCATION, ALL) |
        NVDEF(NVB197, SET_REPORT_SEMAPHORE_D, REPORT, ZPASS_PIXEL_CNT64));
}

static void tables(void)
{
    const uint32_t engine = below(2);
    put(INCR(engine, below(2) ? NVB197_SET_TEX_HEADER_POOL_A : NVB197_SET_TEX_SAMPLER_POOL_A, 3));
    put_address(fixed(32));
    put(below(one_in(4) ? 0x1000 : 64));
}

/* One of them lies over the data. */
static void program_memory(void)
{
    const uint32_t engine = below(2);
    const uint64_t base = one_in(4) ? 0x1000000 : READ_ONLY_BASE;
    if (engine || below(2)) {
        put(INCR(engine, NVB197_SET_PROGRAM_REGION_A, 2));
        put_address(base);
    } else {
        put(INCR(0, NVB197_SET_PROGRAM_REGION_A, 1));
        put((uint32_t)(base >> 32));
        single(NVB197_SET_PROGRAM_REGION_B, (uint32_t)base);
    }
}

static void shader_memory(void)
{
    if (below(2)) {
        put(INCR(0, NVB197_SET_SHADER_LOCAL_MEMORY_A, 5));
        put_address(data(0x1000));
        put(0), put(0x20000 * (1 + below(4))), put(0x200 * (1 + below(2)));
        return;
    }
    const uint32_t bytes = 0x8000 * (1 + below(4));
    put(INCR(1, NVB1C0_SET_SHADER_LOCAL_MEMORY_A, 2));
    put_address(data(0x1000));
    put(INCR(1, NVB1C0_SET_SHADER_LOCAL_MEMORY_NON_THROTTLED_A, 3)), put(0), put(bytes), put(0xff);
    put(INCR(1, NVB1C0_SET_SHADER_LOCAL_MEMORY_THROTTLED_A, 3)), put(0), put(bytes), put(0xff);
}

static void qmd_packet(uint32_t x, uint32_t y)
{
    uint32_t qmd[TG_GPU_QMD_RECORD_WORDS] = {0};
#define SET_QMD(field, value) NVVAL_MW_SET(qmd, NVB1C0, QMDV00_06, field, value)
    SET_QMD(PROGRAM_OFFSET, 0x80 * below(one_in(2) ? 16 : 0x4000));
    SET_QMD(API_VISIBLE_CALL_LIMIT, 1);
    SET_QMD(CTA_RASTER_WIDTH, 1 + below(100));
    SET_QMD(CTA_RASTER_HEIGHT, 1 + below(100));
    SET_QMD(CTA_RASTER_DEPTH, 1);
    SET_QMD(QMD_VERSION, 6);
    SET_QMD(CTA_THREAD_DIMENSION0, x);
    SET_QMD(CTA_THREAD_DIMENSION1, y);
    SET_QMD(CTA_THREAD_DIMENSION2, 1);
    SET_QMD(L1_CONFIGURATION, 1);
    SET_QMD(REGISTER_COUNT, 24);
    SET_QMD(SASS_VERSION, 0x30);
    SET_QMD(SHADER_LOCAL_MEMORY_LOW_SIZE, one_in(4) ? 16 : 0);
    for (unsigned i = 0; i < 8; i++) {
        if (!one_in(3))
            continue;
        const uint64_t address = data(256);
        NVVAL_MW_SET(qmd, NVB1C0, QMDV00_06, CONSTANT_BUFFER_VALID, i, 1);
        NVVAL_MW_SET(qmd, NVB1C0, QMDV00_06, CONSTANT_BUFFER_ADDR_LOWER, i, (uint32_t)address);
        NVVAL_MW_SET(qmd, NVB1C0, QMDV00_06, CONSTANT_BUFFER_ADDR_UPPER, i, (uint32_t)(address >> 32));
        NVVAL_MW_SET(qmd, NVB1C0, QMDV00_06, CONSTANT_BUFFER_SIZE, i, 0x100 * (1 + below(one_in(4) ? 256 : 8)));
    }
#undef SET_QMD
    put(NONINCR(1, NVB1C0_NO_OPERATION, TG_GPU_QMD_RECORD_WORDS));
    require_space(TG_GPU_QMD_RECORD_WORDS);
    for (unsigned i = 0; i < TG_GPU_QMD_RECORD_WORDS; i++) {
        if (i < TG_GPU_QMD_WORDS)
            put(qmd[i]);
        else
            stream[stream_words++] = 0;
    }
    put(INCR(1, NVB1C0_SEND_PCAS_A, 1));
    put(0);
    put(IMMD(1, NVB1C0_SEND_SIGNALING_PCAS_B, 3));
}

static void copy_engine(void)
{
    const uint32_t launch = NVDEF(NVB0B5, LAUNCH_DMA, DATA_TRANSFER_TYPE, NON_PIPELINED) |
                            NVDEF(NVB0B5, LAUNCH_DMA, FLUSH_ENABLE, TRUE) |
                            NVDEF(NVB0B5, LAUNCH_DMA, MULTI_LINE_ENABLE, TRUE) |
                            NVDEF(NVB0B5, LAUNCH_DMA, SRC_MEMORY_LAYOUT, PITCH) |
                            NVDEF(NVB0B5, LAUNCH_DMA, DST_MEMORY_LAYOUT, PITCH);
    put(INCR(4, NVB0B5_OFFSET_IN_UPPER, 8));
    put_address(data(4)), put_address(data(4));
    put(256), put(256), put(1 + below(256)), put(1 + below(64));
    put(IMMD(4, NVB0B5_LAUNCH_DMA, launch));
}

static void inline_data(void)
{
    const uint32_t engine = below(2), words = 1 + below(40);
    put(INCR(engine, NVB197_LINE_LENGTH_IN, 4));
    put(words * 4), put(1);
    put_address(data(4));
    put(ONEINCR(engine, NVB197_LAUNCH_DMA, words + 1));
    put(NVDEF(NVB197, LAUNCH_DMA, DST_MEMORY_LAYOUT, PITCH) | NVDEF(NVB197, LAUNCH_DMA, COMPLETION_TYPE, FLUSH_ONLY));
    for (uint32_t i = 0; i < words; i++)
        put(any());
}

static void stream_out(void)
{
    const bool enabled = below(2);
    put(INCR(0, NVB197_SET_STREAM_OUT_BUFFER_ENABLE(below(4)), 4));
    put(enabled);
    put_address(enabled ? data(4) : 0);
    put(enabled ? 4 + 4 * below(0x800) : 0);
}

static void render_enable(void)
{
    const bool conditional = one_in(3);
    put(INCR(below(2), NVB197_SET_GLOBAL_RENDER_ENABLE_A, 3));
    put_address(conditional ? fixed(16) : 0);
    put(conditional ? NVB197_SET_GLOBAL_RENDER_ENABLE_C_MODE_CONDITIONAL : NVB197_SET_GLOBAL_RENDER_ENABLE_C_MODE_TRUE);
}

/* Viewports, attributes, blending and the like, which concern no check */
static void state(void)
{
    static const uint16_t methods[] = {0x0a00, 0x0c00, 0x0e00, 0x1160, 0x0da4, 0x1288, 0x1590, 0x13b0, 0x1384, 0x1e00,
                                       0x19e0, 0x1970, 0x021c, 0x0f04, 0x2044, 0x3680};
    const uint32_t method = one_in(100) ? below(0x1000) * 4 : methods[below(sizeof(methods) / sizeof(*methods))];
    const uint32_t count = 1 + below(one_in(6) ? 40 : 8), engine = one_in(6);
    switch (below(4)) {
    case 0: put(IMMD(engine, method, below(0x2000))); return;
    case 1: put(ONEINCR(engine, method, count)); break;
    case 2: put(NONINCR(engine, method, count)); break;
    default: put(INCR(engine, method, count)); break;
    }
    for (uint32_t i = 0; i < count; i++)
        put(any());
}

static void rare(void)
{
    static const struct tg_gpu_present_halfturn turned = {{3, 2, 32}, {3, 2, 32}, 2, 1, 0, 0, 3, 2};
    switch (choice(9)) {
    case 0: put(0); break;
    case 1: put(INCR(0, NVB06F_SET_OBJECT, 1)), put(MAXWELL_B); break;
    case 2: put(INCR(4, NVB06F_SET_OBJECT, 1)), put(MAXWELL_DMA_COPY_A); break;
    case 3:
        put(INCR(0, NVB06F_SEMAPHOREA, 4)), put_address(data(4)), put(1);
        put(NVDEF(NVB06F, SEMAPHORED, ACQUIRE_SWITCH, ENABLED) | NVDEF(NVB06F, SEMAPHORED, RELEASE_SIZE, 4BYTE) |
            NVDEF(NVB06F, SEMAPHORED, OPERATION, ACQ_GEQ));
        break;
    case 4:
        put(IMMD(0, NVB197_SET_MME_SHADOW_RAM_CONTROL, below(4)));
        if (one_in(8))
            program();
        put(INCR(0, NVB197_SET_MME_SHADOW_RAM_CONTROL, 1)), put(below(2));
        break;
    case 5: put(INCR(0, TG_GPU_NVK_MME_ZERO_ADDR_HI, 2)), put_address(data(0x1000)); break;
    case 6: put(INCR(0, NVB197_SET_VERTEX_STREAM_SUBSTITUTE_A, 2)), put_address(data(0x1000)); break;
    case 7:
        require_space(TG_GPU_PRESENT_HALFTURN_WORDS);
        stream_words += tg_gpu_encode_present_halfturn(stream + stream_words, TG_GPU_PRESENT_HALFTURN_WORDS,
                                                       data(256), data(256), &turned, below(2));
        break;
    default: put(IMMD(0, NVB197_DRAW_VERTEX_ARRAY, 3)); break;
    }
}

static void unbind(void) { put(IMMD(0, NVB197_BIND_GROUP_CONSTANT_BUFFER(below(5)), below(16) << 4)); }
static void wait_for_idle(void) { put(IMMD(0, NVB06F_WFI, below(2))); }
static void dispatch(void) { qmd_packet(1 + below(32), 1 + below(32)); }

static void invalidate(void)
{
    static const uint16_t methods[] = {0x1944, 0x0298, 0x021c, 0x1288, 0x1698}; /* Of the compute engine */
    put(IMMD(1, methods[below(sizeof(methods) / sizeof(*methods))], below(2)));
}

/* The first ones are more frequent. */
static void (*const kinds[])(void) = {
    draw, raw_draw, constant_buffer, program, macro, state, unbind, root_constants, color_target_or_none,
    depth_target_or_none, wait_for_idle, report, dispatch, invalidate, tables, program_memory, shader_memory, copy_engine,
    inline_data, stream_out, render_enable, rare,
};
enum { KINDS = sizeof(kinds) / sizeof(*kinds) };

/* An indirect call at the end, with its arguments in a segment of their own */
static bool indirect_call(struct tg_gpu_submit_indirect *indirect)
{
    indirect->address = data(4);
    indirect->suffix_offset = 0;
    if (!one_in(8))
        put(IMMD(0, NVB06F_WFI, NVB06F_WFI_SCOPE_ALL));
    switch (below(5)) {
    case 0: put(MACRO(DRAW_INDIRECT, 12)), put(2), put(1), indirect->bytes = 40; break;
    case 1: put(MACRO(DRAW_INDEXED_INDIRECT, 7)), put(1), put(0), indirect->bytes = 20; break;
    case 2: put(MACRO(XFB_DRAW_INDIRECT, 3)), put(4), put(16), indirect->bytes = 4; break;
    case 3: put(MACRO(XFB_COUNTER_LOAD, 2)), put(below(4)), indirect->bytes = 4; break;
    default:
        put(MACRO(DISPATCH_INDIRECT, 8));
        indirect->bytes = 12;
        indirect->suffix_offset = (uint32_t)stream_words * 4;
        put_address(data(256));
        put(0), put(0), put(64);
        put(IMMD(0, NVB06F_WFI, NVB06F_WFI_SCOPE_ALL));
        qmd_packet(8, 8);
        break;
    }
    return true;
}

static void damage(void)
{
    for (uint32_t i = 1 + below(3); i && stream_words > 2; i--) {
        const size_t at = below((uint32_t)stream_words);
        switch (below(6)) {
        case 0: case 1: stream[at] = odd(stream[at]); break;
        case 2: stream[at] = stream[below((uint32_t)stream_words)]; break;
        case 3: stream_words = at + 1; break;
        case 4: memmove(stream + at, stream + at + 1, (--stream_words - at) * 4); break;
        default:
            require_space(1);
            memmove(stream + at + 1, stream + at, (stream_words - at) * 4);
            stream_words++;
            break;
        }
    }
}

/* One packet or a few of every kind, as they should be, with other headers, and with one other word */
static void every_kind(void)
{
    const struct tg_gpu_program_state programs = {
        .end = {READ_ONLY_BASE * 2, READ_ONLY_BASE * 2}, .graphics_enabled = 0x22, .graphics_offset = {[1] = 0x30, [5] = 0x1030},
    };
    spoil = page_table = 0;
    for (unsigned i = 0; i < KINDS * 14; i++) {
        turn = 1 + i / KINDS;
        stream_words = 0;
        put_all(settings, sizeof(settings) / 4);
        const size_t at = stream_words;
        kinds[i % KINDS]();
        const size_t end = stream_words;
        put_all(indirect_draw, sizeof(indirect_draw) / 4);
        compare(stream, stream_words, &arguments, &usual_va, &programs);
        const uint32_t header = stream[at];
        for (uint32_t other = 0; other < 8 * 35; other++) {
            stream[at] = (header & 0xffff) | (other % 35) << 16 | (other / 35) << 29;
            compare(stream, end, NULL, &usual_va, &programs);
        }
        stream[at] = header;
        for (size_t j = at; j < end && j < at + 80; j++) {
            const uint32_t word = stream[j];
            /* Each bit where the headers of a binding are */
            for (unsigned k = j < at + 8 ? 0 : 32; k < 32 + 6; k++) {
                stream[j] = k < 32 ? word ^ 1u << k : odd(word);
                compare(stream, end, NULL, &usual_va, &programs);
            }
            stream[j] = word;
        }
        done.streams++;
    }
    turn = 0;
}

static void random_stream(void)
{
    struct tg_gpu_submit_indirect indirect;
    struct tg_gpu_program_state programs = {
        .end = {one_in(16) ? 0 : READ_ONLY_BASE * 2, READ_ONLY_BASE * 2}, .graphics_enabled = one_in(4) ? below(64) : 0,
    };
    for (unsigned i = 0; i < TG_GPU_GRAPHICS_PROGRAMS; i++)
        programs.graphics_offset[i] = 0x30 + 0x80 * below(64);
    const struct tg_gpu_command_va among = {READ_ONLY_BASE * 4, 0x10200000, 0x10300000};
    const struct tg_gpu_command_va *const va = one_in(16) ? NULL : one_in(8) ? &among : &usual_va;

    spoil = one_in(3) ? 20u << below(6) : 0;
    page_table = one_in(3) ? any() | 1 : 0;
    stream_words = 0;
    if (one_in(6)) {
        put_all(tg_gpu_nvk_mme_init, sizeof(tg_gpu_nvk_mme_init) / 4);
        if (one_in(2)) {
            put(INCR(0, TG_GPU_NVK_MME_CB0_ADDR_HI, 2)), put_address(data(256));
            if (!one_in(4))
                put(MACRO(SELECT_CB0, 1)), put(0);
        }
    }
    if (!one_in(4))
        put(INCR(0, TG_GPU_NVK_MME_ZERO_ADDR_HI, 2)), put_address(data(0x1000));
    /* Few kinds in one stream, so that what they do to each other occurs as well */
    uint32_t some[6];
    for (unsigned i = 0; i < 6; i++)
        some[i] = below(1 + below(KINDS));
    for (uint32_t i = 1 + below(one_in(4) ? 100 : 12); i; i--)
        kinds[one_in(8) ? below(KINDS) : some[below(6)]]();
    const bool calls = one_in(8) && indirect_call(&indirect);
    if (!spoil && one_in(3)) {
        damage();
        done.damaged++;
    }
    compare(stream, stream_words, calls ? &indirect : NULL, va, &programs);
    /* The second one alone does not depend on what the first one refuses. */
    compare_mappings(stream, stream_words, calls ? &indirect : NULL, &programs);
    done.streams++;
}

int main(int argc, char **argv)
{
    const unsigned rounds = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 0) : 1;
    const unsigned first = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 0) : 1;
    for (round_number = first; round_number - first < rounds; round_number++) {
        seed = (uint64_t)round_number << 32;
        every_method();
        every_kind();
        for (unsigned i = 0; i < 40000; i++)
            random_stream();
    }
    if (!rounds || !done.mapped || done.quick >= done.complete) {
        puts("nothing was compared");
        return 1;
    }
    printf("%lu packets and %lu streams decided alike (%lu damaged, %lu prepared, %lu mapped), %lu lookups for %lu\n",
           done.packets, done.streams, done.damaged, done.prepared, done.mapped, done.quick, done.complete);
    return 0;
}
