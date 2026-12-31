/* SPDX-License-Identifier: MIT
 *
 * Runs the cases of a Direct3D benchmark and prints one line for each.
 *
 * Every line reports user-mode instructions, cycles and nanoseconds per
 * operation, recording and submission included. Instruction counts are stable
 * on a busy machine and are the first number to compare, but they hide what a
 * single instruction can do, like clearing an array. The cycles show that; they
 * are the best pass and vary by some percent. The time is only indicative.
 * --calls lists the Vulkan calls per operation instead, how many
 * bytes went into mapped GPU memory and how many were read back from it: that
 * memory is write-combined on Windows, where reading it is very slow, but
 * ordinary cached memory here. No GPU runs anything, so none of this says
 * anything about frame rates.
 *
 * With TGD3D_BENCH_WORK=n the application has something else to do after each
 * operation, a chain of n multiplications, and a line reports how long a pass
 * takes by the clock on the wall: the median, per operation. That is for a
 * driver which works beside the application, see TGD3D_D3D9_WORKER.
 */
#ifndef TGD3D_HOST_BENCH_H
#define TGD3D_HOST_BENCH_H

#include "host_support.h"

#include <algorithm>
#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <vector>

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
      uint64_t value = 0;
      if (fd >= 0 && read(fd, &value, sizeof(value)) != sizeof(value)) value = 0;
      return value;
   }
   static uint64_t nanoseconds(clockid_t clock = CLOCK_THREAD_CPUTIME_ID)
   {
      timespec t;
      clock_gettime(clock, &t);
      return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
   }

private:
   int fd = -1;
};

struct BenchOptions {
   const char *filter = nullptr;
   VulkanConfig config;
   unsigned passes = 9;
   unsigned work = 0;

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
      if (const char *repeat = getenv("TGD3D_BENCH_PASSES")) passes = atoi(repeat);
      setenv("MESA_SHADER_CACHE_DISABLE", "true", 0);
      vulkan_configure(config);
      if (const char *much = getenv("TGD3D_BENCH_WORK")) {
         char *end;
         const unsigned long number = strtoul(much, &end, 10);
         if (*much < '0' || *much > '9' || *end || number > 1000000) {
            fprintf(stderr, "TGD3D_BENCH_WORK must be an integer from 0 to 1000000\n");
            exit(2);
         }
         work = number;
      }
   }
};

/* One operation is what a line describes plus one draw. */
template<typename Scene> struct BenchCase {
   const char *name;
   void (*op)(Scene &, unsigned);
   unsigned ops;
   const char *what;
};

inline void bench_work(unsigned multiplications)
{
   static uint64_t value = 1;
   for (unsigned i = 0; i < multiplications; i++) {
      value = value * UINT64_C(6364136223846793005) + 1;
      __asm__ volatile("" : "+r"(value));
   }
}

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
      std::vector<uint64_t> wall;
      for (unsigned pass = 0; pass < options.passes + 3; pass++) {
         scene.begin();
         for (unsigned i = 0; i < 64; i++) c.op(scene, i);
         if (pass == 2) {
            reset_call_counts();
            memory_counters = {};
         }
         const uint64_t t0 = Counter::nanoseconds(), c0 = cycles.value(), i0 = instructions.value();
         const uint64_t w0 = Counter::nanoseconds(CLOCK_MONOTONIC);
         for (unsigned i = 0; i < c.ops; i++) {
            c.op(scene, i);
            bench_work(options.work);
         }
         scene.end();
         const uint64_t w1 = Counter::nanoseconds(CLOCK_MONOTONIC);
         const uint64_t i1 = instructions.value(), c1 = cycles.value(), t1 = Counter::nanoseconds();
         if (pass == 2 && options.config.count) break;
         if (pass < 3) continue; /* the first passes fill caches and pools */
         wall.push_back(w1 - w0);
         best_ns = std::min(best_ns, t1 - t0);
         best_cycles = std::min(best_cycles, c1 - c0);
         best = std::min(best, i1 - i0);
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
      } else if (options.work) {
         std::nth_element(wall.begin(), wall.begin() + wall.size() / 2, wall.end());
         printf("%-17s wall ns/op %8.1f with %u multiplications in between   %s\n", c.name,
                double(wall[wall.size() / 2]) / c.ops, options.work, c.what);
      } else {
         printf("%-17s instructions/op %9.1f   cycles/op %9.1f   ns/op %8.1f   %s\n", c.name, double(best) / c.ops,
                double(best_cycles) / c.ops, double(best_ns) / c.ops, c.what);
      }
      fflush(stdout);
   }
}

}

#endif
