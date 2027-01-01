/* SPDX-License-Identifier: MIT
 *
 * NVK's Windows kernel bridge (nvkmd/windows/kmt_native.h) without a kernel.
 *
 * GPU memory is ordinary memory, GPU addresses are looked up in a table and
 * each context is a queue of waits, signals and submissions which are worked
 * off in order, as the KMD does.  A submission is captured when it is made.
 * It is done at once, or takes the GPU as long as the test says.
 * Whatever the real kernel would answer with an error, or could only make
 * sense of by accident, counts as a failure of the driver.
 */
#include "kmt_model.h"
#include "stream_shim.h"

#include <windows.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvkmd/windows/kmt_native.h"
#include "nvkmd/windows/native_payload.h"
#include "vulkan/util/vk_wsi_win32_runtime.h"

#define EXPORT __declspec(dllexport)
#define MAX_PRIMARIES 16u /* D3DDDI_MAX_WRITTEN_PRIMARIES */
#define MAX_SYNCS 64u
#define LIMBO_MS 20000    /* a wait which takes longer never ends */
#define CACHE_LINE 64u

#define NOT_SUPPORTED ((LONG)0xc00000bb)
#define INVALID_HANDLE ((LONG)0xc0000008)

enum { TAG_DEVICE = 1, TAG_ALLOCATION, TAG_CONTEXT, TAG_FENCE };

struct allocation {
   uint32_t device;
   uint8_t *cpu; /* what the GPU sees */
   uint64_t size;
   uint32_t locks;
   bool cpu_visible;
   uint8_t *cache; /* what the CPU sees, if it is something else */
   bool *dirty;    /* for each of its lines */
   uint32_t invalidations;
};

struct mapping {
   uint64_t va, end;
   uint8_t *cpu;
   uint32_t allocation;
};

struct range {
   uint64_t base, end;
};

struct fence {
   uint64_t value;
   uint32_t device; /* 0: the runtime's */
   uint32_t handle;
   uint32_t references;
   uint32_t queued; /* waits and signals outlive the public handle */
};

enum op_kind { OP_WAIT, OP_SIGNAL, OP_SUBMIT };

struct op {
   struct op *next;
   enum op_kind kind;
   uint32_t count; /* fences or bytes of commands */
   struct fence *fences[MAX_SYNCS];
   uint64_t values[MAX_SYNCS];
   uint64_t address;
   struct tg_gpu_submit_indirect indirect;
   LONGLONG queued, duration;
   LONGLONG due; /* when it is done, 0 if the GPU has not started with it */
   uint32_t words[];
};

struct context {
   uint32_t device; /* 0: the runtime's */
   uint32_t handle;
   struct op *first, **last;
   uint32_t pending;
   bool running;
   bool blocked;     /* by a wait */
   LONGLONG resumed; /* when the last one of these was over */
};

struct table {
   void **items;
   uint32_t count, capacity, live;
};

static struct {
   INIT_ONCE once;
   CRITICAL_SECTION lock;
   CONDITION_VARIABLE changed;

   struct table allocations, contexts, fences;
   struct mapping *maps;
   uint32_t map_count, map_capacity;
   struct range *ranges;
   uint32_t range_count, range_capacity;
   uint32_t devices;
   uint64_t charged;

   /* A GPU which takes its time.  The thread notices when it is done, whether
    * somebody waits or not. */
   LONGLONG duration, gpu_free;
   HANDLE gpu;
   DWORD gpu_thread;
   CONDITION_VARIABLE work;
   bool removed;

   uint32_t backlog;
   enum nvk_kmt_cache cache;
   struct nvk_kmt_counts counts;
   struct {
      bool armed, hit;
      uint32_t after;
      LONG status;
   } faults[NVK_KMT_CALLS];

   nvk_stream_exec_fn exec;
   void *data;
   uint32_t failures;

   struct wsi_win32_runtime runtime;
   DWORD runtime_thread;
   bool quiesced;
} model = {.once = INIT_ONCE_STATIC_INIT};

static BOOL CALLBACK
initialize(INIT_ONCE *once, void *parameter, void **context)
{
   (void)once, (void)parameter, (void)context;
   InitializeCriticalSection(&model.lock);
   InitializeConditionVariable(&model.changed);
   InitializeConditionVariable(&model.work);
   return TRUE;
}

static void
enter(void)
{
   InitOnceExecuteOnce(&model.once, initialize, NULL, NULL);
   EnterCriticalSection(&model.lock);
}

static void
leave(void)
{
   LeaveCriticalSection(&model.lock);
}

static void __attribute__((format(printf, 1, 2)))
failure(const char *format, ...)
{
   if (model.failures++ < 10) {
      va_list args;
      va_start(args, format);
      fputs("kernel model: ", stderr);
      vfprintf(stderr, format, args);
      fputc('\n', stderr);
      va_end(args);
   }
}

static void *
checked(void *memory)
{
   if (!memory) {
      fputs("kernel model: out of memory\n", stderr);
      abort();
   }
   return memory;
}

/* Handles: the kind in the upper bits, then the index. They are not reused,
 * so that one which is used too late is noticed. */
static uint32_t
table_add(struct table *t, uint32_t tag, void *item)
{
   if (t->count == t->capacity) {
      t->capacity = t->capacity ? t->capacity * 2 : 256;
      t->items = checked(realloc(t->items, t->capacity * sizeof(*t->items)));
   }
   t->items[t->count++] = item;
   t->live++;
   return tag << 24 | t->count;
}

static void *
table_get(const struct table *t, uint32_t tag, uint32_t handle)
{
   const uint32_t index = (handle & 0xffffff) - 1;
   return handle >> 24 == tag && index < t->count ? t->items[index] : NULL;
}

static void
table_remove(struct table *t, uint32_t handle)
{
   t->items[(handle & 0xffffff) - 1] = NULL;
   t->live--;
}

static struct allocation *
get_allocation(uint32_t handle)
{
   return table_get(&model.allocations, TAG_ALLOCATION, handle);
}

static struct context *
get_context(uint32_t handle)
{
   return table_get(&model.contexts, TAG_CONTEXT, handle);
}

static struct fence *
get_fence(uint32_t handle)
{
   return table_get(&model.fences, TAG_FENCE, handle);
}

static bool
injected(enum nvk_kmt_call call, LONG *status)
{
   if (!model.faults[call].armed || model.faults[call].after--)
      return false;
   model.faults[call].armed = false;
   model.faults[call].hit = true;
   *status = model.faults[call].status;
   return true;
}

/* GPU addresses */

static uint32_t
first_map(uint64_t va)
{
   uint32_t lo = 0, hi = model.map_count;
   while (lo < hi) {
      const uint32_t mid = (lo + hi) / 2;
      if (model.maps[mid].end <= va)
         lo = mid + 1;
      else
         hi = mid;
   }
   return lo;
}

static void
insert_map(struct mapping map)
{
   if (model.map_count == model.map_capacity) {
      model.map_capacity = model.map_capacity ? model.map_capacity * 2 : 256;
      model.maps = checked(realloc(model.maps, model.map_capacity * sizeof(*model.maps)));
   }
   const uint32_t at = first_map(map.va);
   memmove(&model.maps[at + 1], &model.maps[at], (model.map_count - at) * sizeof(*model.maps));
   model.maps[at] = map;
   model.map_count++;
}

static void
remove_maps(uint64_t va, uint64_t end)
{
   for (uint32_t i = first_map(va); i < model.map_count && model.maps[i].va < end; i = first_map(va)) {
      const struct mapping old = model.maps[i];
      memmove(&model.maps[i], &model.maps[i + 1], (model.map_count - i - 1) * sizeof(*model.maps));
      model.map_count--;
      if (old.va < va)
         insert_map((struct mapping) {old.va, va, old.cpu, old.allocation});
      if (old.end > end)
         insert_map((struct mapping) {end, old.end, old.cpu + (end - old.va), old.allocation});
      if (old.end > end)
         break;
   }
}

static void *
map_locked(uint64_t va, uint64_t bytes)
{
   const uint32_t i = first_map(va);
   if (i == model.map_count || model.maps[i].va > va || bytes > model.maps[i].end - va)
      return NULL;
   return model.maps[i].cpu + (va - model.maps[i].va);
}

static bool
mapped_locked(uint64_t va, uint64_t end)
{
   if (va >= end)
      return false;
   for (uint32_t i = first_map(va); va < end; i++) {
      if (i == model.map_count || model.maps[i].va > va)
         return false;
      va = model.maps[i].end;
   }
   return true;
}

/* Contexts */

/* A queued operation owns a reference for each fence in its list.
 * Closing a handle prevents new lookups, but cannot satisfy a wait.
 */
static void
release_op(struct op *op)
{
   if (op->kind != OP_SUBMIT) {
      for (uint32_t i = 0; i < op->count; i++) {
         struct fence *fence = op->fences[i];
         if (--fence->queued == 0 && !fence->handle)
            free(fence);
      }
   }
   free(op);
}

static bool
reached(const struct op *op)
{
   for (uint32_t i = 0; i < op->count; i++) {
      if (op->fences[i]->value < op->values[i])
         return false;
   }
   return true;
}

static void
execute(const struct context *context, const struct op *op)
{
   if (op->kind == OP_SIGNAL) {
      for (uint32_t i = 0; i < op->count; i++) {
         InterlockedExchange64((volatile LONG64 *)&op->fences[i]->value, op->values[i]);
      }
      return;
   }
   if (op->kind != OP_SUBMIT || !model.exec)
      return;

   struct nvk_stream_push pushes[3];
   uint32_t count = 0;
   const uint32_t suffix = op->indirect.suffix_offset;
   pushes[count++] = (struct nvk_stream_push) {
      .va = op->address, .bytes = suffix ? suffix : op->count, .words = op->words,
   };
   if (op->indirect.bytes) {
      pushes[count++] = (struct nvk_stream_push) {
         .va = op->indirect.address, .bytes = op->indirect.bytes, .no_prefetch = true,
         .words = map_locked(op->indirect.address, op->indirect.bytes),
      };
      if (!pushes[1].words)
         failure("indirect arguments at %llx are not mapped", (unsigned long long)op->indirect.address);
   }
   if (suffix) {
      pushes[count++] = (struct nvk_stream_push) {
         .va = op->address + suffix, .bytes = op->count - suffix, .words = op->words + suffix / 4,
      };
   }
   model.exec(model.data, context->handle, pushes, count);
}

static LONGLONG
ticks(void)
{
   LARGE_INTEGER now;
   QueryPerformanceCounter(&now);
   return now.QuadPart;
}

static DWORD WINAPI gpu_main(void *unused);
static LONGLONG next_due(void);

/* Whether the GPU is done with a submission which is the next one of its
 * context.  It runs one after another, and it does not matter to it when
 * somebody looks. */
static bool
finished(const struct context *context, struct op *op)
{
   if (!op->duration)
      return true;
   if (!op->due) {
      LONGLONG start = op->queued;
      if (start < context->resumed)
         start = context->resumed;
      if (start < model.gpu_free)
         start = model.gpu_free;
      op->due = model.gpu_free = start + op->duration;

      /* A CPU wait, a drain or a change of backlog can start work too.
       * Wake the worker at the point the deadline becomes known.
       */
      if (!model.gpu)
         model.gpu = checked(CreateThread(NULL, 0, gpu_main, NULL, 0, &model.gpu_thread));
      else
         WakeConditionVariable(&model.work);
   }

   /* A late wake can cover several contexts. Retire the oldest first. */
   return ticks() >= op->due && op->due == next_due();
}

/* Work off what can be, but for the newest operations of each context. */
static void
run(uint32_t keep)
{
   bool progress, any = false;
   do {
      progress = false;
      for (uint32_t i = 0; i < model.contexts.count; i++) {
         struct context *context = model.contexts.items[i];
         if (!context || context->running)
            continue;
         context->running = true;
         /* Backlog holds off new work, never completion of a running job. */
         while (context->pending > keep || (context->first && context->first->due)) {
            struct op *op = context->first;
            if (op->kind == OP_WAIT && !reached(op)) {
               context->blocked = true;
               break;
            }
            if (op->kind == OP_SUBMIT && !finished(context, op))
               break;
            if (context->blocked) {
               context->blocked = false;
               context->resumed = ticks();
            }
            context->first = op->next;
            if (!context->first)
               context->last = &context->first;
            context->pending--;
            execute(context, op);
            release_op(op);
            any = progress = true;
         }
         context->running = false;
      }
   } while (progress);
   if (any)
      WakeAllConditionVariable(&model.changed);
}

/* When the GPU is done with what it works on, 0 if it does nothing */
static LONGLONG
next_due(void)
{
   LONGLONG next = 0;
   for (uint32_t i = 0; i < model.contexts.count; i++) {
      const struct context *context = model.contexts.items[i];
      const LONGLONG due = context && context->first ? context->first->due : 0;
      if (due && (!next || due < next))
         next = due;
   }
   return next;
}

static DWORD WINAPI
gpu_main(void *unused)
{
   LARGE_INTEGER frequency;
   (void)unused;
   QueryPerformanceFrequency(&frequency);
   enter();
   while (model.gpu_thread == GetCurrentThreadId()) {
      run(model.backlog);
      const LONGLONG due = next_due(), left = due - ticks();
      DWORD timeout = INFINITE;
      if (due)
         timeout = left > 0 ? (left * 1000 + frequency.QuadPart - 1) / frequency.QuadPart : 0;
      SleepConditionVariableCS(&model.work, &model.lock, timeout);
   }
   leave();
   return 0;
}

static bool
used_by_gpu(uint32_t fence)
{
   for (uint32_t i = 0; i < model.contexts.count; i++) {
      const struct context *context = model.contexts.items[i];
      for (const struct op *op = context ? context->first : NULL; op; op = op->next) {
         for (uint32_t j = 0; op->kind != OP_SUBMIT && j < op->count; j++) {
            if (op->fences[j]->handle == fence)
               return true;
         }
      }
   }
   return false;
}

/* The kernel keeps what the GPU uses until it is done with it: with a fence,
 * or with everything.  Here, whoever gives it up waits for that. */
static void
finish(uint32_t fence)
{
   run(0);
   while (next_due() && (!fence || used_by_gpu(fence))) {
      SleepConditionVariableCS(&model.changed, &model.lock, INFINITE);
      run(0);
   }
}

static void
enqueue(struct context *context, struct op *op)
{
   *context->last = op;
   context->last = &op->next;
   context->pending++;
   if (op->kind == OP_SUBMIT && model.duration) {
      op->duration = model.duration;
      op->queued = ticks();
   }
   run(model.backlog);
}

static LONG
sync_gpu(struct context *context, enum op_kind kind, uint32_t count, const uint32_t *handles,
         const uint64_t *values)
{
   LONG status;
   if (kind == OP_WAIT)
      model.counts.gpu_waits++;
   else
      model.counts.gpu_signals++;
   if (injected(kind == OP_WAIT ? NVK_KMT_GPU_WAIT : NVK_KMT_GPU_SIGNAL, &status))
      return status;
   if (model.removed)
      return TG_KMT_DEVICE_REMOVED;
   if (!context || !count || count > MAX_SYNCS) {
      failure("%s of %u fences", kind == OP_WAIT ? "wait" : "signal", count);
      return TG_KMT_INVALID_PARAMETER;
   }
   struct op *op = checked(calloc(1, sizeof(*op)));
   op->kind = kind;
   op->count = count;
   for (uint32_t i = 0; i < count; i++) {
      op->fences[i] = get_fence(handles[i]);
      if (!op->fences[i]) {
         failure("%s of an unknown fence %x", kind == OP_WAIT ? "wait" : "signal", handles[i]);
         free(op);
         return INVALID_HANDLE;
      }
      op->values[i] = values[i];
   }
   /* Validate the whole list before acquiring any references. enqueue()
    * may run the new operation and retire it before returning.
    */
   for (uint32_t i = 0; i < count; i++)
      op->fences[i]->queued++;
   enqueue(context, op);
   return 0;
}

static bool
within(const void *cpu, const uint8_t *memory, uint64_t size)
{
   return memory && (uintptr_t)cpu >= (uintptr_t)memory &&
          (uintptr_t)cpu - (uintptr_t)memory < size;
}

static bool
is_gpu_memory(const void *cpu)
{
   for (uint32_t i = 0; i < model.allocations.count; i++) {
      const struct allocation *a = model.allocations.items[i];
      if (a && (within(cpu, a->cpu, a->size) || within(cpu, a->cache, a->size)))
         return true;
   }
   return false;
}

static LONG
submit(struct context *context, uint64_t address, const void *payload, uint32_t payload_bytes, uint32_t count,
       const uint32_t *allocations)
{
   LONG status;
   model.counts.submissions++;
   if (injected(NVK_KMT_SUBMIT, &status))
      return status;
   if (model.removed)
      return TG_KMT_DEVICE_REMOVED;
   const uint32_t bytes = tg_native_payload_command_bytes(context ? context->handle : 0, address, payload,
                                                          payload_bytes, count, allocations, MAX_PRIMARIES);
   if (!bytes) {
      failure("invalid submission of %u bytes at %llx", payload_bytes, (unsigned long long)address);
      return TG_KMT_INVALID_PARAMETER;
   }
   /* The kernel is told where the commands come from. It must be memory of
    * the process, whether the GPU reads them there or not. */
   if (!mapped_locked(address, address + bytes)) {
      failure("%u bytes of commands at %llx, which is not mapped", bytes, (unsigned long long)address);
      return TG_KMT_INVALID_PARAMETER;
   }
   for (uint32_t i = 0; i < count; i++) {
      if (!get_allocation(allocations[i]))
         failure("unknown written allocation %x", allocations[i]);
   }
   struct op *op = checked(calloc(1, sizeof(*op) + bytes));
   op->kind = OP_SUBMIT;
   op->count = bytes;
   op->address = address;
   struct tg_gpu_submit_request request;
   memcpy(&request, payload, sizeof(request));
   if (request.version == TG_GPU_SUBMIT_ABI_INDIRECT) {
      memcpy(&op->indirect, (const uint8_t *)payload + sizeof(request), sizeof(op->indirect));
      model.counts.indirect++;
   }
   memcpy(op->words, (const uint8_t *)payload + payload_bytes - bytes, bytes);
   model.counts.command_bytes += bytes;
   if (is_gpu_memory(payload))
      model.counts.mapped_bytes += bytes;
   enqueue(context, op);
   return 0;
}

/* Like kmt_native.c: a payload of its own around the caller's words. */
static LONG
submit_words(struct context *context, uint64_t address, const void *words, uint32_t bytes,
             const struct tg_gpu_submit_indirect *indirect, uint32_t count, const uint32_t *allocations)
{
   if (!words || !tg_native_submit_valid(context ? context->handle : 0, address, bytes, indirect, count,
                                         allocations, MAX_PRIMARIES)) {
      failure("invalid submission of %u bytes at %llx", bytes, (unsigned long long)address);
      return TG_KMT_INVALID_PARAMETER;
   }
   if (is_gpu_memory(words))
      model.counts.mapped_bytes += bytes;
   const uint32_t header = sizeof(struct tg_gpu_submit_request) + (indirect ? sizeof(*indirect) : 0);
   uint8_t *payload = checked(malloc(header + bytes));
   const uint32_t size = tg_native_payload_write_header(payload, bytes, indirect);
   memcpy(payload + header, words, bytes);
   const LONG status = submit(context, address, payload, size, count, allocations);
   free(payload);
   return status;
}

static LONG
wait_cpu(uint32_t count, const uint32_t *handles, const uint64_t *values, bool any, DWORD timeout)
{
   const ULONGLONG start = GetTickCount64();
   model.counts.cpu_waits++;
   LONG status;
   if (injected(NVK_KMT_CPU_WAIT, &status))
      return status;
   for (;;) {
      run(0);
      uint32_t done = 0;
      for (uint32_t i = 0; i < count; i++) {
         const struct fence *fence = get_fence(handles[i]);
         if (!fence) {
            failure("CPU wait for an unknown fence %x", handles[i]);
            return INVALID_HANDLE;
         }
         done += fence->value >= values[i];
      }
      if (done == count || (any && done))
         return 0;
      const ULONGLONG passed = GetTickCount64() - start;
      const DWORD limit = timeout == INFINITE ? LIMBO_MS : timeout;
      if (passed >= limit) {
         if (timeout != INFINITE)
            return TG_KMT_TIMEOUT;
         failure("CPU wait for a value which nothing signals");
         return TG_KMT_DEVICE_REMOVED;
      }
      SleepConditionVariableCS(&model.changed, &model.lock, limit - passed);
   }
}

static void
signal_cpu(struct fence *fence, uint64_t value)
{
   if (model.removed)
      return;
   InterlockedExchange64((volatile LONG64 *)&fence->value, value);
   WakeAllConditionVariable(&model.changed);
   run(model.backlog);
}

static LONG
create_context(uint32_t device, struct context **out)
{
   LONG status;
   if (injected(NVK_KMT_CREATE_CONTEXT, &status))
      return status;
   struct context *context = checked(calloc(1, sizeof(*context)));
   context->device = device;
   context->last = &context->first;
   context->handle = table_add(&model.contexts, TAG_CONTEXT, context);
   *out = context;
   return 0;
}

static void
destroy_context(struct context *context)
{
   finish(0);
   if (context->pending)
      failure("a context was destroyed with %u operations which nothing completes", context->pending);
   while (context->first) {
      struct op *next = context->first->next;
      release_op(context->first);
      context->first = next;
   }
   table_remove(&model.contexts, context->handle);
   free(context);

   /* The test can unload the DLL after the last context goes away.
    * Join outside the lock. A new context can start its own worker in
    * the meantime, so the old worker checks its thread id on wake.
    */
   if (!model.contexts.live && model.gpu) {
      HANDLE gpu = model.gpu;
      model.gpu = NULL;
      model.gpu_thread = 0;
      WakeAllConditionVariable(&model.work);
      leave();
      WaitForSingleObject(gpu, INFINITE);
      CloseHandle(gpu);
      enter();
   }
}

static LONG
create_fence(uint32_t device, uint64_t initial, struct fence **out)
{
   LONG status;
   if (injected(NVK_KMT_CREATE_FENCE, &status))
      return status;
   struct fence *fence = checked(calloc(1, sizeof(*fence)));
   fence->device = device;
   fence->value = initial;
   fence->references = 1;
   fence->handle = table_add(&model.fences, TAG_FENCE, fence);
   *out = fence;
   return 0;
}

static void
destroy_fence(struct fence *fence)
{
   finish(fence->handle);
   table_remove(&model.fences, fence->handle);
   fence->handle = 0;
   if (!fence->queued)
      free(fence);
}

/* kmt_native.h */

static LONG WINAPI
model_enumerate(const struct tg_kmt_enum *e)
{
   struct tg_kmt_enum *out = (struct tg_kmt_enum *)e;
   if (e->adapters)
      e->adapters[0] = (struct tg_kmt_adapter) {.handle = 1, .luid = {.low = 0x1234}};
   out->count = 1;
   return 0;
}

static LONG WINAPI
model_query(const struct tg_kmt_query *q)
{
   const struct tg_gpu_adapter_info info = {
      .version = TG_GPU_ADAPTER_ABI, .size = sizeof(info),
      .flags = TG_GPU_ADAPTER_LUID_VALID | TG_GPU_ADAPTER_NATIVE_SUBMIT,
      .memory_budget_bytes = TG_GPU_MEMORY_BUDGET_BYTES,
      .vendor = 0x10de, .chipset = 0x12b, .sm = 53, .gr_class = 0xb197, .luid_low = 0x1234,
   };
   if (q->handle != 1 || q->type != TG_KMT_UMDRIVERPRIVATE || q->bytes < sizeof(info))
      return TG_KMT_INVALID_PARAMETER;
   memcpy(q->data, &info, sizeof(info));
   return 0;
}

static LONG WINAPI
model_close(const struct tg_kmt_close *c)
{
   return c->handle == 1 ? 0 : TG_KMT_INVALID_PARAMETER;
}

/* Linked with --wrap: there is no gdi32.dll to ask. */
LONG __wrap_tg_gpu_kmt_scan_system(struct tg_kmt_scan *out);
LONG
__wrap_tg_gpu_kmt_scan_system(struct tg_kmt_scan *out)
{
   const struct tg_kmt_api api = {model_enumerate, model_query, model_close};
   return tg_gpu_kmt_scan(&api, out);
}

LONG
tg_kmt_query_memory(const struct tg_gpu_adapter_info *adapter, struct tg_gpu_memory_info *memory)
{
   const uint64_t scanout = 32u << 20, ceiling = 1u << 30;
   (void)adapter;
   enter();
   *memory = (struct tg_gpu_memory_info) {
      .version = TG_MEMORY_QUERY_ABI, .size = sizeof(*memory),
      .limit_bytes = ceiling, .ceiling_bytes = ceiling,
      .floor_bytes = TG_GPU_MEMORY_BUDGET_BYTES - scanout,
      .charged_bytes = model.charged, .scanout_bytes = scanout,
      .table_bytes = 8u << 20, .physical_bytes = UINT64_C(4) << 30,
   };
   leave();
   return 0;
}

LONG
tg_kmt_query_video_memory(const struct tg_gpu_adapter_info *adapter,
                          struct tg_kmt_video_memory groups[TG_KMT_MEMORY_GROUPS])
{
   (void)adapter;
   memset(groups, 0, TG_KMT_MEMORY_GROUPS * sizeof(*groups));
   return NOT_SUPPORTED;
}

LONG
tg_kmt_query_segment(const struct tg_gpu_adapter_info *adapter, uint32_t segment,
                     struct tg_kmt_segment_statistics *statistics)
{
   (void)adapter, (void)segment;
   memset(statistics, 0, sizeof(*statistics));
   return NOT_SUPPORTED;
}

LONG
tg_kmt_open_device(struct tg_kmt_device *dev, const struct tg_gpu_adapter_info *adapter)
{
   static const volatile uint64_t paged = 1;
   enter();
   model.removed = false;
   *dev = (struct tg_kmt_device) {
      .adapter = 1, .handle = TAG_DEVICE << 24 | ++model.devices, .paging_queue = 1,
      .paging = {.handle = 1, .value = &paged}, .budget = adapter->memory_budget_bytes,
   };
   InitializeSRWLock(&dev->memory_lock);
   leave();
   return 0;
}

LONG
tg_kmt_close_device(struct tg_kmt_device *dev)
{
   enter();
   finish(0);
   uint32_t left[3] = {0};
   for (uint32_t i = 0; i < model.allocations.count; i++) {
      const struct allocation *a = model.allocations.items[i];
      left[0] += a && a->device == dev->handle;
   }
   for (uint32_t i = 0; i < model.contexts.count; i++) {
      const struct context *c = model.contexts.items[i];
      left[1] += c && c->device == dev->handle;
   }
   for (uint32_t i = 0; i < model.fences.count; i++) {
      const struct fence *f = model.fences.items[i];
      left[2] += f && f->device == dev->handle;
   }
   if (left[0] || left[1] || left[2])
      failure("the device was closed with %u allocations, %u contexts and %u fences", left[0], left[1], left[2]);
   if (dev->allocated)
      failure("%llu bytes are still charged to the closed device", (unsigned long long)dev->allocated);
   *dev = (struct tg_kmt_device){0};
   leave();
   return 0;
}

LONG
tg_kmt_create_context(const struct tg_kmt_device *dev, uint32_t *context)
{
   struct context *c;
   enter();
   const LONG status = create_context(dev->handle, &c);
   if (status >= 0)
      *context = c->handle;
   leave();
   return status;
}

LONG
tg_kmt_destroy_context(uint32_t handle)
{
   enter();
   struct context *context = get_context(handle);
   if (context)
      destroy_context(context);
   else
      failure("an unknown context %x was destroyed", handle);
   leave();
   return context ? 0 : INVALID_HANDLE;
}

static LONG
allocate(struct tg_kmt_device *dev, uint64_t size, bool cpu_visible, bool cached, struct tg_kmt_allocation *allocation)
{
   LONG status = 0;
   *allocation = (struct tg_kmt_allocation){0};
   size = (size + TG_KMT_PAGE_SIZE - 1) & ~(TG_KMT_PAGE_SIZE - 1);
   enter();
   model.counts.allocations++;
   model.counts.cached += cached;
   if (cached && model.cache >= NVK_KMT_CACHE_ABSENT) {
      status = model.cache == NVK_KMT_CACHE_ABSENT ? NOT_SUPPORTED : TG_KMT_INVALID_PARAMETER;
      goto done;
   }
   if (injected(NVK_KMT_ALLOCATE, &status))
      goto done;
   if (!size || size > dev->budget - dev->allocated) {
      status = TG_KMT_NO_VIDEO_MEMORY;
      goto done;
   }
   struct allocation *a = checked(calloc(1, sizeof(*a)));
   *a = (struct allocation) {
      .device = dev->handle, .size = size, .cpu_visible = cpu_visible,
      .cpu = VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE),
   };
   checked(a->cpu);
   if (cached && model.cache != NVK_KMT_CACHE_COHERENT) {
      a->cache = checked(VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
      a->dirty = checked(malloc(size / CACHE_LINE * sizeof(*a->dirty)));
      memset(a->dirty, true, size / CACHE_LINE * sizeof(*a->dirty));
      memset(a->cpu, 0xcd, size);
   }
   dev->allocated += size;
   model.charged += size;
   *allocation = (struct tg_kmt_allocation) {
      .handle = table_add(&model.allocations, TAG_ALLOCATION, a), .size = size,
      .flags = cpu_visible ? 1 : 0,
   };
done:
   leave();
   return status;
}

LONG
tg_kmt_allocate(struct tg_kmt_device *dev, uint64_t size, bool cpu_visible,
                struct tg_kmt_allocation *allocation)
{
   return allocate(dev, size, cpu_visible, false, allocation);
}

LONG
tg_kmt_allocate_shared(struct tg_kmt_device *dev, uint64_t size, bool cpu_visible,
                       struct tg_kmt_allocation *allocation)
{
   return allocate(dev, size, cpu_visible, false, allocation);
}

LONG
tg_kmt_allocate_cached(struct tg_kmt_device *dev, uint64_t size, struct tg_kmt_allocation *allocation)
{
   return allocate(dev, size, true, true, allocation);
}

LONG
tg_kmt_invalidate_cache(const struct tg_kmt_device *dev, const struct tg_kmt_allocation *allocation,
                        uint64_t offset, uint64_t size)
{
   LONG status = 0;
   (void)dev;
   enter();
   struct allocation *a = get_allocation(allocation->handle);
   model.counts.invalidations++;
   if (injected(NVK_KMT_INVALIDATE, &status))
      goto done;
   if (!a || !a->locks || !size || offset > a->size || size > a->size - offset) {
      failure("invalidation of %llu bytes at %llu of allocation %x", (unsigned long long)size,
              (unsigned long long)offset, allocation->handle);
      status = TG_KMT_INVALID_PARAMETER;
      goto done;
   }
   if (!a->cache || model.cache == NVK_KMT_CACHE_STALE)
      goto done;
   if (model.cache == NVK_KMT_CACHE_ONE_PROOF && ++a->invalidations > 2)
      goto done;
   /* Whole lines, also those which are only partly inside.  What is dirty is
    * written back, whatever the GPU has written there since. */
   for (uint64_t line = offset / CACHE_LINE; line * CACHE_LINE < offset + size; line++) {
      if (model.cache == NVK_KMT_CACHE_STALE_LINE && line == a->size / CACHE_LINE / 2)
         continue;
      uint8_t *const memory = a->cpu + line * CACHE_LINE, *const cache = a->cache + line * CACHE_LINE;
      if (a->dirty[line])
         memcpy(memory, cache, CACHE_LINE);
      a->dirty[line] = false;
      memcpy(cache, memory, CACHE_LINE);
   }
   /* After the initial invalidation and one successful stale-to-fresh
    * transition, all subsequent GPU writes are visible immediately. */
   if (model.cache == NVK_KMT_CACHE_ONE_PROOF && a->invalidations == 2) {
      for (uint32_t i = 0; i < model.map_count; i++) {
         struct mapping *m = &model.maps[i];
         if (m->allocation == allocation->handle)
            m->cpu = a->cache + (m->cpu - a->cpu);
      }
   }
done:
   leave();
   return status;
}

LONG
tg_kmt_free(struct tg_kmt_device *dev, struct tg_kmt_allocation *allocation)
{
   enter();
   struct allocation *a = get_allocation(allocation->handle);
   if (!a) {
      failure("an unknown allocation %x was freed", allocation->handle);
      leave();
      return INVALID_HANDLE;
   }
   finish(0);
   for (uint32_t i = 0; i < model.map_count;) {
      if (model.maps[i].allocation == allocation->handle)
         remove_maps(model.maps[i].va, model.maps[i].end);
      else
         i++;
   }
   dev->allocated -= a->size;
   model.charged -= a->size;
   table_remove(&model.allocations, allocation->handle);
   VirtualFree(a->cpu, 0, MEM_RELEASE);
   if (a->cache)
      VirtualFree(a->cache, 0, MEM_RELEASE);
   free(a->dirty);
   free(a);
   *allocation = (struct tg_kmt_allocation){0};
   leave();
   return 0;
}

LONG
tg_kmt_lock(const struct tg_kmt_device *dev, const struct tg_kmt_allocation *allocation, void **cpu)
{
   LONG status = 0;
   (void)dev;
   enter();
   struct allocation *a = get_allocation(allocation->handle);
   model.counts.locks++;
   if (injected(NVK_KMT_LOCK, &status))
      goto done;
   if (!a || !a->cpu_visible) {
      failure("lock of allocation %x, which the CPU cannot see", allocation->handle);
      status = TG_KMT_INVALID_PARAMETER;
      goto done;
   }
   a->locks++;
   *cpu = a->cache ? a->cache : a->cpu;
done:
   leave();
   return status;
}

LONG
tg_kmt_unlock(const struct tg_kmt_device *dev, const struct tg_kmt_allocation *allocation)
{
   (void)dev;
   enter();
   struct allocation *a = get_allocation(allocation->handle);
   model.counts.locks++;
   const bool ok = a && a->locks;
   if (ok)
      a->locks--;
   else
      failure("unlock of allocation %x, which is not locked", allocation->handle);
   leave();
   return ok ? 0 : TG_KMT_INVALID_PARAMETER;
}

LONG
tg_kmt_reserve(const struct tg_kmt_device *dev, uint64_t size, uint64_t alignment, uint64_t fixed,
               struct tg_kmt_va *va)
{
   LONG status = 0;
   (void)dev;
   if (!size || (size & (TG_KMT_PAGE_SIZE - 1)) || alignment < TG_KMT_PAGE_SIZE || (alignment & (alignment - 1)) ||
       (fixed && ((fixed & (alignment - 1)) || fixed < TG_KMT_VA_START || fixed > TG_KMT_VA_END - size)))
      return TG_KMT_INVALID_PARAMETER;
   const uint64_t bytes = size + (fixed ? 0 : alignment - TG_KMT_PAGE_SIZE);
   enter();
   if (injected(NVK_KMT_RESERVE, &status))
      goto done;
   uint64_t base = fixed ? fixed : TG_KMT_VA_START;
   uint32_t at = 0;
   for (; at < model.range_count && model.ranges[at].base < base + bytes; at++) {
      if (model.ranges[at].end <= base)
         continue;
      if (fixed) {
         status = TG_KMT_NO_VIDEO_MEMORY;
         goto done;
      }
      base = model.ranges[at].end;
   }
   if (base > TG_KMT_VA_END - bytes) {
      status = TG_KMT_NO_VIDEO_MEMORY;
      goto done;
   }
   if (model.range_count == model.range_capacity) {
      model.range_capacity = model.range_capacity ? model.range_capacity * 2 : 256;
      model.ranges = checked(realloc(model.ranges, model.range_capacity * sizeof(*model.ranges)));
   }
   memmove(&model.ranges[at + 1], &model.ranges[at], (model.range_count - at) * sizeof(*model.ranges));
   model.ranges[at] = (struct range) {base, base + bytes};
   model.range_count++;
   *va = (struct tg_kmt_va) {
      .address = (base + alignment - 1) & ~(alignment - 1), .size = size, .reserved_base = base, .reserved_size = bytes,
   };
done:
   leave();
   return status;
}

LONG
tg_kmt_free_va(const struct tg_kmt_device *dev, struct tg_kmt_va *va)
{
   LONG status = TG_KMT_INVALID_PARAMETER;
   (void)dev;
   enter();
   finish(0);
   for (uint32_t i = 0; i < model.range_count; i++) {
      if (model.ranges[i].base != va->reserved_base)
         continue;
      if (model.ranges[i].end - model.ranges[i].base != va->reserved_size)
         break;
      memmove(&model.ranges[i], &model.ranges[i + 1], (model.range_count - i - 1) * sizeof(*model.ranges));
      model.range_count--;
      remove_maps(va->reserved_base, va->reserved_base + va->reserved_size);
      *va = (struct tg_kmt_va){0};
      status = 0;
      break;
   }
   if (status < 0)
      failure("the addresses from %llx on were freed, but not reserved", (unsigned long long)va->reserved_base);
   leave();
   return status;
}

LONG
tg_kmt_map(const struct tg_kmt_device *dev, const struct tg_kmt_va *va, uint64_t va_offset,
           const struct tg_kmt_allocation *allocation, uint64_t offset, uint64_t size, uint8_t kind, bool read_only)
{
   LONG status = 0;
   (void)dev, (void)kind, (void)read_only;
   enter();
   const struct allocation *a = get_allocation(allocation->handle);
   if (injected(NVK_KMT_MAP, &status))
      goto done;
   if (!a || !size || ((va_offset | offset | size) & (TG_KMT_PAGE_SIZE - 1)) || va_offset > va->size ||
       size > va->size - va_offset || offset > a->size || size > a->size - offset) {
      failure("invalid mapping of %llu bytes", (unsigned long long)size);
      status = TG_KMT_INVALID_PARAMETER;
      goto done;
   }
   finish(0);
   const uint64_t base = va->address + va_offset;
   remove_maps(base, base + size);
   insert_map((struct mapping) {base, base + size, a->cpu + offset, allocation->handle});
done:
   leave();
   return status;
}

LONG
tg_kmt_create_fence(const struct tg_kmt_device *dev, uint64_t initial, struct tg_kmt_fence *fence)
{
   struct fence *f;
   *fence = (struct tg_kmt_fence){0};
   enter();
   const LONG status = create_fence(dev->handle, initial, &f);
   if (status >= 0)
      *fence = (struct tg_kmt_fence) {.handle = f->handle, .value = &f->value};
   leave();
   return status;
}

LONG
tg_kmt_create_shared_fence(const struct tg_kmt_device *dev, uint64_t initial, struct tg_kmt_fence *fence)
{
   return tg_kmt_create_fence(dev, initial, fence);
}

LONG
tg_kmt_destroy_fence(struct tg_kmt_fence *fence)
{
   enter();
   struct fence *f = get_fence(fence->handle);
   if (f)
      destroy_fence(f);
   else
      failure("an unknown fence %x was destroyed", fence->handle);
   *fence = (struct tg_kmt_fence){0};
   leave();
   return f ? 0 : INVALID_HANDLE;
}

LONG
tg_kmt_wait_fences(const struct tg_kmt_device *dev, uint32_t count, const uint32_t *handles, const uint64_t *values,
                   bool any, DWORD timeout_ms)
{
   (void)dev;
   enter();
   const LONG status = wait_cpu(count, handles, values, any, timeout_ms);
   leave();
   return status;
}

LONG
tg_kmt_signal_cpu(const struct tg_kmt_device *dev, uint32_t handle, uint64_t value)
{
   (void)dev;
   enter();
   struct fence *fence = get_fence(handle);
   model.counts.cpu_signals++;
   if (fence) {
      signal_cpu(fence, value);
   } else {
      failure("CPU signal of an unknown fence %x", handle);
   }
   leave();
   return fence ? 0 : INVALID_HANDLE;
}

LONG
tg_kmt_wait_gpu(uint32_t context, uint32_t count, const uint32_t *handles, const uint64_t *values)
{
   enter();
   const LONG status = sync_gpu(get_context(context), OP_WAIT, count, handles, values);
   leave();
   return status;
}

LONG
tg_kmt_signal_gpu(uint32_t context, uint32_t count, const uint32_t *handles, const uint64_t *values)
{
   enter();
   const LONG status = sync_gpu(get_context(context), OP_SIGNAL, count, handles, values);
   leave();
   return status;
}

LONG
tg_kmt_submit_payload(uint32_t context, uint64_t address, const void *payload, uint32_t payload_bytes,
                      uint32_t count, const uint32_t *allocations)
{
   enter();
   const LONG status = submit(get_context(context), address, payload, payload_bytes, count, allocations);
   leave();
   return status;
}

LONG
tg_kmt_submit_indirect(uint32_t context, uint64_t address, const void *words, uint32_t bytes,
                       const struct tg_gpu_submit_indirect *indirect, uint32_t count, const uint32_t *allocations)
{
   enter();
   const LONG status = submit_words(get_context(context), address, words, bytes, indirect, count, allocations);
   leave();
   return status;
}

LONG
tg_kmt_submit_primaries(uint32_t context, uint64_t address, const void *words, uint32_t bytes, uint32_t count,
                        const uint32_t *allocations)
{
   return tg_kmt_submit_indirect(context, address, words, bytes, NULL, count, allocations);
}

LONG
tg_kmt_submit(uint32_t context, uint64_t address, const void *words, uint32_t bytes)
{
   return tg_kmt_submit_primaries(context, address, words, bytes, 0, NULL);
}

/* Sharing with other processes and the runtime's allocations: not modelled. */

LONG
tg_kmt_open_runtime_alias(struct tg_kmt_device *dev, uint32_t resource, uint64_t expected_bytes,
                          struct tg_kmt_runtime_alias *alias)
{
   (void)dev, (void)resource, (void)expected_bytes, (void)alias;
   return NOT_SUPPORTED;
}

LONG
tg_kmt_close_runtime_alias(const struct tg_kmt_device *dev, struct tg_kmt_runtime_alias *alias)
{
   (void)dev;
   *alias = (struct tg_kmt_runtime_alias){0};
   return 0;
}

LONG
tg_kmt_export_memory(const struct tg_kmt_allocation *allocation, HANDLE *handle)
{
   (void)allocation, (void)handle;
   return NOT_SUPPORTED;
}

LONG
tg_kmt_export_memory_win32(const struct tg_kmt_allocation *allocation, const SECURITY_ATTRIBUTES *security,
                           DWORD access, LPCWSTR name, HANDLE *handle)
{
   (void)allocation, (void)security, (void)access, (void)name, (void)handle;
   return NOT_SUPPORTED;
}

LONG
tg_kmt_open_memory_name(LPCWSTR name, HANDLE *handle)
{
   (void)name, (void)handle;
   return NOT_SUPPORTED;
}

LONG
tg_kmt_open_texture(struct tg_kmt_device *dev, uint32_t share, uint32_t format,
                    uint32_t width, uint32_t height, uint32_t pitch,
                    uint64_t bytes, struct tg_kmt_runtime_alias *alias)
{
   (void)dev, (void)share, (void)format, (void)width, (void)height;
   (void)pitch, (void)bytes, (void)alias;
   return NOT_SUPPORTED;
}

LONG
tg_kmt_import_memory(struct tg_kmt_device *dev, HANDLE handle, struct tg_kmt_allocation *allocation)
{
   (void)dev, (void)handle, (void)allocation;
   return NOT_SUPPORTED;
}

LONG
tg_kmt_import_fence(const struct tg_kmt_device *dev, HANDLE handle, LPCWSTR name, struct tg_kmt_fence *fence)
{
   (void)dev, (void)handle, (void)name, (void)fence;
   return NOT_SUPPORTED;
}

LONG
tg_kmt_export_fence_win32(const struct tg_kmt_fence *fence, const SECURITY_ATTRIBUTES *security, DWORD access,
                          LPCWSTR name, HANDLE *handle)
{
   (void)fence, (void)security, (void)access, (void)name, (void)handle;
   return NOT_SUPPORTED;
}

/* vk_wsi_win32_runtime.h: the same queues, but with the runtime's callbacks,
 * which are only allowed on the thread of the DDI call. */

static void
enter_runtime(const void *context)
{
   enter();
   if (context != &model)
      failure("runtime callback with a wrong context");
   if (GetCurrentThreadId() != model.runtime_thread)
      failure("runtime callback on another thread");
}

static VkResult
runtime_result(LONG status)
{
   return status == TG_KMT_TIMEOUT ? VK_TIMEOUT : status < 0 ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
}

static VkResult
runtime_create_context(void *data, uint32_t types, void **token)
{
   struct context *context = NULL;
   enter_runtime(data);
   if (!types)
      failure("a runtime context without engines");
   const LONG status = create_context(0, &context);
   *token = context;
   leave();
   return status < 0 ? VK_ERROR_INITIALIZATION_FAILED : VK_SUCCESS;
}

static VkResult
runtime_destroy_context(void *data, void *token)
{
   enter_runtime(data);
   destroy_context(token);
   leave();
   return VK_SUCCESS;
}

static VkResult
runtime_submit(void *data, void *token, uint64_t address, const void *words, uint32_t bytes, uint32_t count,
               const uint32_t *written)
{
   enter_runtime(data);
   const LONG status = model.quiesced ? TG_KMT_DEVICE_REMOVED :
                       submit_words(token, address, words, bytes, NULL, count, written);
   leave();
   return runtime_result(status);
}

static VkResult
runtime_submit_payload(void *data, void *token, uint64_t address, const void *payload, uint32_t payload_bytes,
                       uint32_t count, const uint32_t *written)
{
   enter_runtime(data);
   const LONG status = model.quiesced ? TG_KMT_DEVICE_REMOVED :
                       submit(token, address, payload, payload_bytes, count, written);
   leave();
   return runtime_result(status);
}

static VkResult
runtime_gpu_sync(void *data, void *token, bool signal, uint32_t count, const uint32_t *handles,
                 const uint64_t *values)
{
   enter_runtime(data);
   if (count > WSI_WIN32_RUNTIME_MAX_SYNCS)
      failure("%u fences in one call", count);
   const LONG status = model.quiesced ? TG_KMT_DEVICE_REMOVED :
                       sync_gpu(token, signal ? OP_SIGNAL : OP_WAIT, count, handles, values);
   leave();
   return runtime_result(status);
}

static struct wsi_win32_runtime_fence
runtime_fence(struct fence *fence)
{
   return (struct wsi_win32_runtime_fence) {.token = fence, .handle = fence->handle, .value = &fence->value};
}

static VkResult
runtime_create_fence(void *data, uint64_t initial, struct wsi_win32_runtime_fence *out)
{
   struct fence *fence;
   enter_runtime(data);
   const LONG status = create_fence(0, initial, &fence);
   if (status >= 0)
      *out = runtime_fence(fence);
   leave();
   return status < 0 ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_SUCCESS;
}

static VkResult
runtime_retain_fence(void *data, void *token, struct wsi_win32_runtime_fence *out)
{
   struct fence *fence = token;
   enter_runtime(data);
   fence->references++;
   *out = runtime_fence(fence);
   leave();
   return VK_SUCCESS;
}

static void
runtime_release_fence(void *data, void *token)
{
   struct fence *fence = token;
   enter_runtime(data);
   if (--fence->references == 0)
      destroy_fence(fence);
   leave();
}

static VkResult
runtime_wait_cpu(void *data, void *token, uint64_t value, uint32_t timeout_ms)
{
   const struct fence *fence = token;
   enter_runtime(data);
   const LONG status = wait_cpu(1, &fence->handle, &value, false, timeout_ms);
   leave();
   return runtime_result(status);
}

static VkResult
runtime_signal_cpu(void *data, void *token, uint64_t value)
{
   struct fence *fence = token;
   enter_runtime(data);
   model.counts.cpu_signals++;
   signal_cpu(fence, value);
   leave();
   return VK_SUCCESS;
}

/* From here on the runtime refuses whatever still comes for its contexts. */
static VkResult
runtime_quiesce(void *data)
{
   enter_runtime(data);
   finish(0);
   model.quiesced = true;
   leave();
   return VK_SUCCESS;
}

EXPORT const struct wsi_win32_runtime *
nvk_kmt_runtime(void)
{
   enter();
   model.runtime = (struct wsi_win32_runtime) {
      .version = WSI_WIN32_RUNTIME_VERSION,
      .context = &model,
      .device_cookie = &model.runtime,
      .create_context = runtime_create_context,
      .destroy_context = runtime_destroy_context,
      .submit = runtime_submit,
      .gpu_sync = runtime_gpu_sync,
      .create_fence = runtime_create_fence,
      .retain_fence = runtime_retain_fence,
      .release_fence = runtime_release_fence,
      .wait_cpu = runtime_wait_cpu,
      .signal_cpu = runtime_signal_cpu,
      .quiesce = runtime_quiesce,
      .submit_payload = runtime_submit_payload,
   };
   model.runtime_thread = GetCurrentThreadId();
   model.quiesced = false;
   leave();
   return &model.runtime;
}

/* For the test */

EXPORT void
nvk_stream_set_exec(nvk_stream_exec_fn exec, void *data)
{
   enter();
   model.exec = exec;
   model.data = data;
   leave();
}

EXPORT void *
nvk_stream_map(uint64_t va, uint64_t bytes)
{
   enter();
   void *cpu = map_locked(va, bytes);
   leave();
   return cpu;
}

EXPORT bool
nvk_stream_mapped(uint64_t va, uint64_t end)
{
   enter();
   const bool mapped = mapped_locked(va, end);
   leave();
   return mapped;
}

EXPORT uint32_t
nvk_stream_failures(void)
{
   enter();
   const uint32_t failures = model.failures;
   leave();
   return failures;
}

EXPORT struct nvk_kmt_counts
nvk_kmt_get_counts(void)
{
   enter();
   const struct nvk_kmt_counts counts = model.counts;
   leave();
   return counts;
}

EXPORT void
nvk_kmt_fail(enum nvk_kmt_call call, uint32_t after, int32_t status)
{
   enter();
   model.faults[call].armed = true;
   model.faults[call].hit = false;
   model.faults[call].after = after;
   model.faults[call].status = status;
   leave();
}

EXPORT bool
nvk_kmt_failed(enum nvk_kmt_call call)
{
   enter();
   const bool hit = model.faults[call].hit;
   model.faults[call].armed = false;
   leave();
   return hit;
}

EXPORT void
nvk_kmt_set_backlog(uint32_t operations)
{
   enter();
   model.backlog = operations;
   run(operations);
   leave();
}

EXPORT void
nvk_kmt_set_duration(uint32_t microseconds)
{
   LARGE_INTEGER frequency;
   QueryPerformanceFrequency(&frequency);
   enter();
   model.duration = frequency.QuadPart * microseconds / 1000000;
   leave();
}

EXPORT void
nvk_kmt_remove_device(void)
{
   enter();
   model.removed = true;
   for (uint32_t i = 0; i < model.contexts.count; i++) {
      struct context *context = model.contexts.items[i];
      if (!context)
         continue;
      while (context->first) {
         struct op *next = context->first->next;
         release_op(context->first);
         context->first = next;
      }
      context->last = &context->first;
      context->pending = 0;
      context->blocked = false;
   }
   for (uint32_t i = 0; i < model.fences.count; i++) {
      struct fence *fence = model.fences.items[i];
      if (fence)
         InterlockedExchange64((volatile LONG64 *)&fence->value, UINT64_MAX);
   }
   model.gpu_free = 0;
   WakeConditionVariable(&model.work);
   WakeAllConditionVariable(&model.changed);
   leave();
}

EXPORT bool
nvk_kmt_is_gpu_memory(const void *cpu)
{
   enter();
   const bool result = is_gpu_memory(cpu);
   leave();
   return result;
}

EXPORT void
nvk_kmt_set_cache(enum nvk_kmt_cache cache)
{
   enter();
   model.cache = cache;
   leave();
}

EXPORT void *
nvk_kmt_gpu_view(void *cpu)
{
   enter();
   for (uint32_t i = 0; i < model.allocations.count; i++) {
      const struct allocation *a = model.allocations.items[i];
      if (a && within(cpu, a->cache, a->size)) {
         if (model.cache != NVK_KMT_CACHE_ONE_PROOF || a->invalidations < 2)
            cpu = a->cpu + ((uint8_t *)cpu - a->cache);
         break;
      }
   }
   leave();
   return cpu;
}

EXPORT bool
nvk_kmt_create_foreign(uint64_t size, struct nvk_kmt_foreign *memory)
{
   struct tg_kmt_device device = {.budget = size};
   struct tg_kmt_allocation allocation;
   struct tg_kmt_va va;
   *memory = (struct nvk_kmt_foreign) {0};
   if (tg_kmt_allocate(&device, size, true, &allocation) < 0)
      return false;
   if (tg_kmt_reserve(&device, allocation.size, TG_KMT_PAGE_SIZE, 0, &va) < 0) {
      tg_kmt_free(&device, &allocation);
      return false;
   }
   if (tg_kmt_map(&device, &va, 0, &allocation, 0, allocation.size, 0, false) < 0 ||
       tg_kmt_lock(&device, &allocation, &memory->cpu) < 0) {
      tg_kmt_free_va(&device, &va);
      tg_kmt_free(&device, &allocation);
      return false;
   }
   memory->address = va.address;
   memory->size = allocation.size;
   memory->allocation = allocation.handle;
   return true;
}

EXPORT void
nvk_kmt_destroy_foreign(struct nvk_kmt_foreign *memory)
{
   struct tg_kmt_device device = {.allocated = memory->size};
   struct tg_kmt_allocation allocation = {.handle = memory->allocation, .size = memory->size};
   struct tg_kmt_va va = {
      .address = memory->address, .size = memory->size, .reserved_base = memory->address, .reserved_size = memory->size,
   };
   tg_kmt_unlock(&device, &allocation);
   tg_kmt_free_va(&device, &va);
   tg_kmt_free(&device, &allocation);
   *memory = (struct nvk_kmt_foreign) {0};
}

EXPORT uint32_t
nvk_kmt_live_objects(void)
{
   enter();
   const uint32_t live = model.allocations.live + model.contexts.live + model.fences.live + model.range_count;
   leave();
   return live;
}
