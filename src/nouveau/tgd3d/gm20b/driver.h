/* SPDX-License-Identifier: MIT */
#pragma once
#include "../tgd3d.h"
#include "cache.h"
#if defined(_WIN32) && !defined(TGD3D_GENERIC_VULKAN)
#include "client.h"
#endif

namespace tgd3d {

#if defined(TGD3D_GM20B_TEST_BACKEND) || (defined(_WIN32) && !defined(TGD3D_GENERIC_VULKAN))
class GmLock {
   SRWLOCK &lock;
public:
   explicit GmLock(SRWLOCK &l) : lock(l) { AcquireSRWLockExclusive(&lock); }
   ~GmLock() { ReleaseSRWLockExclusive(&lock); }
   GmLock(const GmLock &) = delete;
};

struct GmCompiler {
   SRWLOCK lock = SRWLOCK_INIT;
   GmCache cache;
#ifndef TGD3D_GM20B_TEST_BACKEND
   tg_worker worker = {};
   bool unavailable = false;
   ~GmCompiler() { tg_close(&worker, false); }
#endif

   GmResult run(const uint32_t *words, uint32_t count, bool vertex, tgd3d_gm20b_program *out)
   {
#ifdef TGD3D_GM20B_TEST_BACKEND
      return tgd3d_gm20b_compile_dxbc(words, count, vertex, out)
         ? GmResult::Compiled : GmResult::Unsupported;
#else
      (void)vertex;
      if (unavailable)
         return GmResult::Failed;
      uint64_t ticks;
      tg_answer answer = worker.process ? TG_ANSWER_PROGRAM : tg_open(&worker);
      if (answer == TG_ANSWER_PROGRAM)
         answer = tg_request(&worker, words, count, out, &ticks);
      switch (answer) {
      case TG_ANSWER_PROGRAM: return GmResult::Compiled;
      case TG_ANSWER_UNSUPPORTED: return GmResult::Unsupported;
      case TG_ANSWER_LATE: return GmResult::Failed;
      case TG_ANSWER_LOST: break;
      }
      /* Process creation denied, helper missing, gone or of another version.
       * Do not retry on every shader. No wait during device teardown. */
      unavailable = true;
      tg_close(&worker, false);
      return GmResult::Failed;
#endif
   }
};

/* One helper for overlapping device lifetimes within this UMD instance.
 * Never carry an NVK object across devices. Do not start a process or wait
 * for the helper with the global lock held. */
static std::shared_ptr<GmCompiler> gm_compiler(Device *dev)
{
   static SRWLOCK mutex = SRWLOCK_INIT;
   static std::weak_ptr<GmCompiler> pool;
   GmLock guard(mutex);
   if (!dev->gmCompiler) {
      auto instance = pool.lock();
      if (!instance) {
         instance = std::make_shared<GmCompiler>();
         pool = instance;
      }
      dev->gmCompiler = instance;
   }
   return dev->gmCompiler;
}
#endif

inline GmResult gm_get_program(Device *dev, const uint32_t *tokens, size_t count, bool vertex,
                        tgd3d_gm20b_program &out)
{
#if defined(TGD3D_GM20B_TEST_BACKEND) || (defined(_WIN32) && !defined(TGD3D_GENERIC_VULKAN))
   try {
      auto compiler = gm_compiler(dev);
      GmLock guard(compiler->lock);
      return compiler->cache.get(tokens, count, vertex, out,
         [&](const uint32_t *words, uint32_t n, bool vs, tgd3d_gm20b_program *p) {
            return compiler->run(words, n, vs, p);
         });
   } catch (const std::bad_alloc &) {
      return GmResult::Failed;
   }
#else
   (void)dev; (void)tokens; (void)count; (void)vertex; (void)out;
   return GmResult::Unsupported;
#endif
}

} // namespace tgd3d
