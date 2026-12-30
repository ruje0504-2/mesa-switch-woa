/* SPDX-License-Identifier: MIT
 *
 * Runs the cases of a Direct3D benchmark and prints one line for each.
 *
 * Every line reports user-mode instructions, cycles and nanoseconds per
 * operation, recording and submission included. Instruction counts are stable
 * on a busy machine and are the first number to compare, but they hide what a
 * single instruction can do, like clearing an array. The cycles show that; they
 * are the best pass and vary by some percent. The time is only indicative.
 * Unavailable hardware counters are reported as n/a.
 * --calls lists the Vulkan calls per operation instead, how many
 * bytes went into mapped GPU memory and how many were read back from it: that
 * memory is write-combined on Windows, where reading it is very slow, but
 * ordinary cached memory here. No GPU runs anything, so none of this says
 * anything about frame rates.
 */
#ifndef TGD3D_HOST_BENCH_H
#define TGD3D_HOST_BENCH_H

#include "host_support.h"

#include <algorithm>
#include <charconv>
#include <climits>
#include <cstdio>
#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

namespace host {

class Counter {
public:
   explicit Counter(uint64_t event)
   {
      perf_event_attr attr = {};
      attr.type = PERF_TYPE_HARDWARE;
      attr.size = sizeof(attr);
      attr.config = event;
      attr.exclude_kernel = attr.exclude_hv = 1;
      fd = syscall(SYS_perf_event_open, &attr, 0, -1, -1, 0);
   }
   ~Counter() { if (fd >= 0) close(fd); }
   uint64_t value() const
   {
      uint64_t value;
      return fd >= 0 && read(fd, &value, sizeof(value)) == sizeof(value) ? value : UINT64_MAX;
   }
   static uint64_t nanoseconds()
   {
      timespec t;
      clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
      return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
   }

private:
   int fd = -1;
};

struct BenchOptions {
   const char *filter = nullptr;
   VulkanConfig config;
   unsigned passes = 9;

   BenchOptions(int argc, char **argv)
   {
      config.latency = 2;
      config.dry = true;
      for (int i = 1; i < argc; i++) {
         if (!strcmp(argv[i], "--calls")) config.count = true;
         else if (!config.library) config.library = argv[i];
         else filter = argv[i];
      }
      if (!config.library) {
         fprintf(stderr, "usage: %s <driver> [case] [--calls]\n", argv[0]);
         exit(2);
      }
      if (const char *repeat = getenv("TGD3D_BENCH_PASSES")) {
         const char *end = repeat + strlen(repeat);
         const auto parsed = std::from_chars(repeat, end, passes);
         if (parsed.ec != std::errc{} || parsed.ptr != end || !passes || passes > UINT_MAX - 3) {
            fprintf(stderr, "TGD3D_BENCH_PASSES must be an integer from 1 to %u\n", UINT_MAX - 3);
            exit(2);
         }
      }
      setenv("MESA_SHADER_CACHE_DISABLE", "true", 0);
      vulkan_configure(config);
   }
};

/* One operation is what a line describes plus one draw. */
template<typename Scene> struct BenchCase {
   const char *name;
   void (*op)(Scene &, unsigned);
   unsigned ops;
   const char *what;
};

/* The scene has begin(), which sets the state every pass starts from, end(),
 * which submits, and prepare(), which gets the name of the next case. */
template<typename Scene, size_t count>
void bench_run(Scene &scene, const BenchCase<Scene> (&cases)[count], const BenchOptions &options)
{
   const Counter instructions(PERF_COUNT_HW_INSTRUCTIONS), cycles(PERF_COUNT_HW_CPU_CYCLES);
   bool exact = false;
   for (const auto &c : cases) exact |= options.filter && !strcmp(c.name, options.filter);
   for (const auto &c : cases) {
      if (options.filter && (exact ? strcmp(c.name, options.filter) != 0 : !strstr(c.name, options.filter))) continue;
      scene.prepare(c.name);
      uint64_t best_ns = UINT64_MAX, best_cycles = UINT64_MAX, best = UINT64_MAX;
      for (unsigned pass = 0; pass < options.passes + 3; pass++) {
         scene.begin();
         for (unsigned i = 0; i < 64; i++) c.op(scene, i);
         if (pass == 2) {
            reset_call_counts();
            memory_counters = {};
         }
         const uint64_t t0 = Counter::nanoseconds(), c0 = cycles.value(), i0 = instructions.value();
         for (unsigned i = 0; i < c.ops; i++) c.op(scene, i);
         scene.end();
         const uint64_t i1 = instructions.value(), c1 = cycles.value(), t1 = Counter::nanoseconds();
         if (pass == 2 && options.config.count) break;
         if (pass < 3) continue; /* the first passes fill caches and pools */
         best_ns = std::min(best_ns, t1 - t0);
         if (c1 != UINT64_MAX && c1 > c0) best_cycles = std::min(best_cycles, c1 - c0);
         if (i1 != UINT64_MAX && i1 > i0) best = std::min(best, i1 - i0);
      }
      if (options.config.count) {
         printf("%-16s", c.name);
         if (memory_counters.enabled())
            printf(" written %.0f read %.0f", double(memory_counters.written) / c.ops, double(memory_counters.read) / c.ops);
         unsigned entries;
         const CallCount *calls = call_counts(&entries);
         for (unsigned n = 0; n < entries; n++)
            if (calls[n].calls * 20 >= c.ops) printf(" %s %.2f", calls[n].name, double(calls[n].calls) / c.ops);
         printf("\n");
      } else {
         char inst[32] = "n/a", cyc[32] = "n/a";
         if (best != UINT64_MAX) snprintf(inst, sizeof(inst), "%.1f", double(best) / c.ops);
         if (best_cycles != UINT64_MAX) snprintf(cyc, sizeof(cyc), "%.1f", double(best_cycles) / c.ops);
         printf("%-17s instructions/op %9s   cycles/op %9s   ns/op %8.1f   %s\n", c.name, inst, cyc,
                double(best_ns) / c.ops, c.what);
      }
      fflush(stdout);
   }
}

}

#endif
