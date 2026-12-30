/* SPDX-License-Identifier: MIT
 * Standalone GM20B smoke test. No D3D, NVN or Vulkan loader. Code comes
 * from the test build and the only output target is an owned allocation.
 */
#include "context.h"
#include "gr_clear.h"
#include "gr_draw.h"
#include "gm20b_fixture.h"
#include <stdio.h>
#include <string.h>

/* The KMD checks the entire Maxwell 32-bit program offset window against
 * its private VA range in command_stream.c. Reserve this much VA so VidMm
 * places it outside that range. Map and back only the two shader pages. */
#define PROGRAM_VA_BYTES (UINT64_C(1) << 32)

struct buffer {
   struct tg_kmt_allocation allocation;
   struct tg_kmt_va va;
   void *ptr;
};

/* A monitored fence is read-only in the CPU mapping. Avoid interlocked
 * operations that may write it. Only 0 and 1 are valid for this test. */
static uint64_t
read_fence(const volatile uint64_t *value)
{
#if defined(__i386__)
   typedef uint32_t word_alias __attribute__((__may_alias__));
   const volatile word_alias *words = (const volatile word_alias *)value;
   const uint32_t high = words[1];
   const uint32_t low = words[0];
   return high != words[1] ? UINT64_MAX : ((uint64_t)high << 32) | low;
#else
   return *value;
#endif
}

static LONG
prepare(struct tg_kmt_device *dev, struct buffer *b, uint64_t bytes,
        uint64_t reservation, bool read_only)
{
   LONG s = tg_kmt_allocate(dev, bytes, true, &b->allocation);
   if (s) return s;
   s = tg_kmt_reserve(dev, reservation, TG_KMT_PAGE_SIZE, 0, &b->va);
   if (s) return s;
   s = tg_kmt_map(dev, &b->va, 0, &b->allocation, 0, bytes, 0, read_only);
   if (s) return s;
   s = tg_kmt_lock(dev, &b->allocation, &b->ptr);
   if (s) return s;
   return b->ptr ? 0 : TG_KMT_NO_MEMORY;
}

static int
release(struct tg_kmt_device *dev, struct buffer *b)
{
   int err = 0;
   if (b->ptr && tg_kmt_unlock(dev, &b->allocation)) err = 1;
   if (b->va.size && tg_kmt_free_va(dev, &b->va)) err = 1;
   if (b->allocation.handle && tg_kmt_free(dev, &b->allocation)) err = 1;
   return err;
}

static bool
initialize_code(void *ptr)
{
   _Static_assert(sizeof(gm20b_vs) + 48 + 2048 <= 4096, "vertex prefetch guard");
   _Static_assert(sizeof(gm20b_ps) + 48 + 2048 <= 4096, "pixel prefetch guard");
   _Static_assert(TG_GPU_DRAW_VS_GPRS >= GM20B_VS_REGISTERS, "vertex register count");
   _Static_assert(TG_GPU_DRAW_FS_GPRS >= GM20B_PS_REGISTERS, "pixel register count");
   _Static_assert(TG_GPU_DRAW_BYTES >= 8192, "two shader pages");
   if (!ptr || ((uintptr_t)ptr & 3))
      return false;
   memset(ptr, 0, TG_GPU_DRAW_BYTES);
   unsigned char *base = ptr;
   memcpy(base + 48, gm20b_vs, sizeof(gm20b_vs));
   memcpy(base + 4096 + 48, gm20b_ps, sizeof(gm20b_ps));
   MemoryBarrier();
   return !memcmp(base + 48, gm20b_vs, sizeof(gm20b_vs)) &&
          !memcmp(base + 4096 + 48, gm20b_ps, sizeof(gm20b_ps));
}

int
main(void)
{
   /* Keep the two phases in one submission. Never assume hardware state
    * persists across jobs. The draw contains no clear of the red square. */
   struct tg_kmt_scan scan = {0};
   struct tg_kmt_device dev = {0};
   struct tg_kmt_fence fence = {0};
   struct tg_gpu_clear_status pixels = {0};
   struct buffer shader = {0}, frame = {0}, reports = {0}, command = {0};
   uint32_t push[TG_GPU_CLEAR_MAX_WORDS + TG_GPU_DRAW_MAX_WORDS] = {0};
   uint32_t ctx = 0, a = 0, b = 0;
   const uint64_t done = 1;
   _Static_assert(sizeof(push) <= TG_GPU_SUBMIT_MAX_BYTES, "submission capacity");
   uint64_t first = 0, observed = 0, begin = 0;
   unsigned waits = 0;
   LONG status = tg_gpu_kmt_scan_system(&scan);
   if (status < 0) {
      fprintf(stderr, "FAIL %s scanning adapters (%08lx)\n", GM20B_FIXTURE_NAME,
              (unsigned long)status);
      return 1;
   }
   if (!scan.native_ready) {
      fprintf(stderr, "SKIP %s no native GM20B adapter (%08lx)\n",
              GM20B_FIXTURE_NAME, (unsigned long)status);
      return 77;
   }
   int result = 1;
   bool pending = false;
   const char *step = "verify";
#define RUN(op) do { step = #op; status = (op); if (status != 0) goto finish; } while (0)
   RUN(tg_kmt_open_device(&dev, &scan.first_ready));
   RUN(tg_kmt_create_native_test_context(&dev, &ctx));
   RUN(tg_kmt_create_fence(&dev, 0, &fence));
   step = "fence initialization";
   if (!fence.handle || !fence.value || read_fence(fence.value) != 0)
      goto finish;
   RUN(prepare(&dev, &shader, TG_GPU_DRAW_BYTES, PROGRAM_VA_BYTES, true));
   RUN(prepare(&dev, &frame, TG_GPU_CLEAR_BYTES, TG_GPU_CLEAR_BYTES, false));
   RUN(prepare(&dev, &reports, TG_KMT_PAGE_SIZE, TG_KMT_PAGE_SIZE, false));
   RUN(prepare(&dev, &command, TG_GPU_SUBMIT_MAX_BYTES, TG_GPU_SUBMIT_MAX_BYTES, true));
   step = "initialize";
   if (!initialize_code(shader.ptr))
      goto finish;
   for (uint32_t i = 0; i < TG_GPU_CLEAR_BYTES / 4; ++i)
      ((uint32_t *)frame.ptr)[i] = TG_GPU_CLEAR_SENTINEL;
   memset(reports.ptr, 0, TG_KMT_PAGE_SIZE);
   step = "record";
   if (!tg_gpu_build_clear_packet(push, TG_GPU_CLEAR_MAX_WORDS,
          frame.va.address, reports.va.address, 1, true, &a) ||
       !tg_gpu_build_draw_packet(push + a, TG_GPU_DRAW_MAX_WORDS,
          shader.va.address, reports.va.address + 4, 2, &b))
      goto finish;
   memcpy(command.ptr, push, (a + b) * sizeof(uint32_t));
   MemoryBarrier();
   step = "submit";
   status = tg_kmt_submit(ctx, command.va.address, push, (a + b) * sizeof(uint32_t));
   if (status < 0)
      goto finish;
   pending = true;
   RUN(tg_kmt_signal_gpu(ctx, 1, &fence.handle, &done));
   /* A wakeup is not proof of completion. Re-read the monitored value
    * after each wake without extending the total timeout. This fence
    * only ever has a single signal, with a value of exactly one. */
   begin = GetTickCount64();
   for (;;) {
      uint64_t elapsed = GetTickCount64() - begin;
      step = "monitored fence value";
      if (elapsed >= 3000 || waits >= 32) {
         status = TG_KMT_TIMEOUT;
         goto finish;
      }
      ++waits;
      status = tg_kmt_wait_fences(&dev, 1, &fence.handle, &done, false,
                                  (DWORD)(3000 - elapsed));
      MemoryBarrier();
      observed = read_fence(fence.value);
      if (waits == 1)
         first = observed;
      if (status || observed > done)
         goto finish;
      if (observed == done)
         break;
   }
   /* Order report and pixel loads after the observed fence on ARM. */
   MemoryBarrier();
   pending = false;
   step = "report";
   const volatile uint32_t *values = reports.ptr;
   const uint32_t clear = values[0], draw = values[1];
   if (clear != 1 || draw != 2) {
      fprintf(stderr, "reports=%08x,%08x\n", clear, draw);
      goto finish;
   }
   step = "pixel and guard readback";
   if (!tg_gpu_check_clear_pixels(frame.ptr, TG_GPU_CLEAR_BYTES, &pixels))
      goto finish;
   result = 0;
finish:
   if (result)
      fprintf(stderr, "FAIL %s at %s status=%08lx pixels=%u guards=%u\n",
              GM20B_FIXTURE_NAME, step, (unsigned long)status,
              pixels.errors, pixels.guard_errors);
   if (result && dev.handle && ctx) {
      struct device_status info;
      tg_kmt_test_status(&dev, &info);
      fprintf(stderr, "waits=%u first=%016llx observed=%016llx device=%08lx state=%u "
                      "page=%08lx flags=%08x code=%08x fault=%llx "
                      "shader=%llx frame=%llx reports=%llx cmd=%llx\n",
              waits, (unsigned long long)first, (unsigned long long)observed,
              (unsigned long)info.query, info.state, (unsigned long)info.page_query,
              info.page_flags, info.page_code, (unsigned long long)info.fault_address,
              (unsigned long long)shader.va.address, (unsigned long long)frame.va.address,
              (unsigned long long)reports.va.address, (unsigned long long)command.va.address);
   }
   /* If completion is unknown, keep the entire device alive through
    * process teardown. Never unlock, reuse or free memory under work. */
   if (pending)
      return 1;
   const int checked = !result;
   const uint64_t program_base = shader.va.address;
   if (ctx && tg_kmt_destroy_context(ctx)) result = 1;
   if (fence.handle && tg_kmt_destroy_fence(&fence)) result = 1;
   result |= release(&dev, &command);
   result |= release(&dev, &reports);
   result |= release(&dev, &frame);
   result |= release(&dev, &shader);
   if (dev.handle && tg_kmt_close_device(&dev)) result = 1;
   if (checked && result)
      fprintf(stderr, "FAIL %s during teardown\n", GM20B_FIXTURE_NAME);
   if (!result)
      printf("PASS %s sm=%u words=%u pixels=%u hash=%08x waits=%u first=%llu shader=%llx\n",
             GM20B_FIXTURE_NAME, scan.first_ready.sm, a + b,
             pixels.pixels, pixels.image_hash, waits, (unsigned long long)first,
             (unsigned long long)program_base);
   return result;
}
