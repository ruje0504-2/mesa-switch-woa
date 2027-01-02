/* SPDX-License-Identifier: MIT */
#pragma once
#include "tgd3d_call_queue.h"
#include "tgd3d_legacy9.h"

namespace tgd3d::legacy9 {

// What Blt and ColorFill refuse, as long as the device is not lost.
HRESULT check_blt(const Surface *dst, const Surface *src, const D3DDDIARG_BLT *args);
HRESULT check_fill(const Surface *res, const D3DDDIARG_COLORFILL *args);

/* What the runtime gets as its Direct3D 9 device if another thread may make
 * the calls into the driver, see CallQueue.
 *
 * Calls which only set something, draw, clear, or copy between surfaces of the
 * GPU go into the queue with a copy of all that they refer to. Everything else
 * returns something or uses memory which the application may change as soon as
 * the call returns: the queue is emptied first, and the call is made here.
 * For the driver that is the same order as without a queue.
 *
 * Buffers are the exception, since games lock them all the time. A buffer made
 * with the Dynamic flag may be locked while calls which read it wait:
 *
 *  - with NOOVERWRITE the application promises not to touch what they read.
 *    It gets the memory at once. The driver keeps to its part and reads nothing
 *    of such a buffer but what a draw needs (Surface::concurrent).
 *  - with DISCARD it wants none of the contents. It gets other memory, which
 *    becomes that of the buffer when the queue comes to this lock. The former
 *    one is used again after that.
 *
 * No draw waits in the queue which reads a buffer that is locked at that time.
 *
 * A render or depth target bind reports its own result synchronously.
 * The next draw, clear or copy reports the first queued failure. All
 * others there succeed as far as it hears: a value which the driver refuses
 * changes nothing, as without a queue, and is only in the driver's trace.
 *
 * It may call the driver before a function of its own has returned, as
 * pfnPresentCb and pfnSetAsyncCallbacksCb do. Such a call goes to the driver at
 * once, whoever has called that function: the worker, or the application's
 * thread, after finish() (see CallQueue) or on the way through it. Therefore
 * nothing is taken for granted here which was found out before record() or
 * finish() and may be different after a call from there. A surface may even be
 * gone: it is looked up again. And what is bound is taken from the driver after
 * a call which did not wait.
 *
 * All that the call on whose way this happens knows of an object is its handle,
 * and so do those which wait: that is an address. What goes from the inside of
 * another call keeps its memory until nothing is on its way any more, so no
 * other object gets that address (KeptAddresses). The driver finds nothing
 * there and refuses the call.
 *
 * If something goes or gets bound from the inside of a call that has waited,
 * that comes between calls which are written down already. No call waits after
 * that. Of those which still do, one which was to bind what is gone binds
 * nothing, and a draw which would now read memory of the application beside what
 * it took along is not made. The runtime hears of that as of any other late
 * failure. A draw from there does not read such memory either: the application
 * may have bound something else by now, which waits, and released that.
 *
 * What creates, destroys or locks something should only come that way on the
 * application's thread. As long as the worker makes calls the runtime merely
 * takes note of a lost device, and reacts as soon as pfnSetAsyncCallbacksCb
 * tells it that this is over; so says Microsoft's documentation of that
 * function. But nothing here depends on it: if the worker comes with such a
 * call, it waits until it is alone with what the application's thread looks at
 * without having the turn, see Caller::alone(). */
struct QueuedDevice {
   using Functions = D3DDDI_DEVICEFUNCS;

   CallQueue calls;
   DeviceDdiMutex mutex; // Of the application's threads. The driver's own is for the one which has the turn.
   LegacyDevice *const device;
   Functions direct{}; // The driver itself.
   const HANDLE runtime;
   const PFND3DDDI_SETASYNCCALLBACKSCB setAsyncCallbacks;

   QueuedDevice(LegacyDevice *driver, HANDLE runtimeDevice, PFND3DDDI_SETASYNCCALLBACKSCB announce)
      : calls(this, {announced, enter_driver, last_user}), device(driver), runtime(runtimeDevice), setAsyncCallbacks(announce) {}

   /* Takes the place of the driver in this table. False if that has functions
    * which are not known here. */
   bool install(Functions *table);

   /* calls.finish(), and what TGD3D_TIMING_LEGACY9_QUEUE tells about it. */
   struct Emptied { uint64_t qpc[4], value[6]; };
   Emptied timed_finish();

private:
   // Why a draw may read something other than the queue holds for it.
   enum : uint32_t {
      OUTSIDE_INDICES = 1u << max_vertex_streams, // One bit less for each stream: memory of the application.
      OUTSIDE_STREAMS = OUTSIDE_INDICES - 1,
      LOCKED_BUFFERS = OUTSIDE_INDICES << 1,
      LOCKED_SURFACES = LOCKED_BUFFERS << 1,
   };
   static constexpr uint32_t most_memory = 64 * 1024; // Vertices of a draw. More of them are better read where they are.
   static constexpr uint32_t most_stores = 32u << 20; // Bytes in addition to one store for each buffer.

   /* Buffers and declarations which came up lately, with what the driver looks
    * at when it is to bind them. Each is at the place which follows from its
    * handle. Buffers in memory of the application are not among them. */
   struct KnownBuffer { Surface *buffer = nullptr; UINT width = 0, indexSize = 0; };
   struct KnownDeclaration { HANDLE handle = nullptr; DeclaredStreams streams; };
   static constexpr unsigned bufferBits = 9, declarationBits = 6;
   std::array<KnownBuffer, 1u << bufferBits> buffers;
   std::array<KnownDeclaration, 1u << declarationBits> declarations;
   KnownBuffer &known_buffer(HANDLE handle) { return buffers[spread_handle(handle) >> (32 - bufferBits)]; }
   KnownDeclaration &known_declaration(HANDLE handle) { return declarations[spread_handle(handle) >> (32 - declarationBits)]; }

   // What is bound once the queue is empty.
   std::array<Surface *, max_vertex_streams> streams{};
   Surface *indices = nullptr;
   DeclaredStreams declared;
   // Memory of the application, of which the driver only hears if a draw from
   // it cannot wait.
   const void *vertices = nullptr, *userIndices = nullptr;
   UINT stride = 0, userIndexSize = 0;
   bool told = true;
   std::atomic<bool> kept{false}; // There are addresses which no other object gets, see Caller::goes().
   uint32_t special = 0;
   UINT lockedBuffers = 0, lockedSurfaces = 0;
   size_t storeBytes = 0;
   UINT frames = 0;
   uint64_t *emptying = nullptr; // The qpc of a timed_finish().
   CallQueue::Counters told_before; // By the last one.
   std::atomic<HRESULT> failure{S_OK};

   static HRESULT announced(void *context, bool worker)
   {
      auto *q = static_cast<QueuedDevice *>(context);
      uint64_t *const qpc = q->emptying;
      if (qpc) qpc[1] = qpc_now();
      const HRESULT hr = q->setAsyncCallbacks(q->runtime, worker);
      if (qpc) qpc[2] = qpc_now();
      return hr;
   }
   /* Whoever has the turn takes the short way through the driver's own lock.
    * Nobody else can be there or on the way: the runtime has only got what
    * install() puts into its table, where `mutex` comes first, and for Direct3D
    * 9 there are neither pfnTrimResidencySet nor amortized processing. Threads
    * which compile shaders do not enter that lock. */
   static void enter_driver(void *context) { static_cast<QueuedDevice *>(context)->device->slot.state->ddiMutex.grant_to_this_thread(); }
   static void last_user(void *context) { delete static_cast<QueuedDevice *>(context); }

   /* A call of the runtime. From the inside of another one, out of a function
    * of the runtime which the driver has called, it goes to the driver at once:
    * its thread has the turn. */
   class Caller {
   public:
      explicit Caller(QueuedDevice *device) : q(*device)
      {
         if (q.calls.on_worker()) return;
         m_by = q.mutex.enter();
         m_first = q.mutex.outermost(m_by);
      }
      ~Caller()
      {
         if (m_first && __builtin_expect(q.kept.load(std::memory_order_relaxed), false)) q.release_addresses();
         if (m_by) q.mutex.leave(m_by);
         if (m_section) LeaveCriticalSection(&q.mutex.section);
      }
      Caller(const Caller &) = delete;
      Caller &operator=(const Caller &) = delete;

      /* May it wait in the queue? */
      bool first() const { return m_first; }
      /* Before the call goes to the driver. */
      void finish()
      {
         if (!m_by) return;
         q.calls.finish();
         if (m_by == &q.mutex.bySection) enter_driver(&q);
      }
      /* After that: is it the application's thread, and does nothing wait? What
       * is known here of the application's calls is not for anybody else, and
       * only then the driver has come as far. */
      bool settled() const { return m_by && q.calls.idle(); }
      /* The same for calls which change what is kept track of here. One from the
       * inside of a call that has waited comes too late for what has been
       * written down since. The runtime has no reason for such a thing. */
      bool keep_track()
      {
         const bool result = settled();
         if (!result) q.calls.give_up();
         return result;
      }
      /* Before something goes. Those which wait may name it, and so may the
       * call from whose inside this one comes. */
      void goes()
      {
         const bool named = !keep_track() || !m_first;
         q.device->addresses.keep = named;
         if (named) q.kept.store(true, std::memory_order_relaxed);
      }
      /* Instead of finish(), before the driver binds something. True: what it
       * has afterwards, whoever may come in between, is what is bound. */
      bool settle()
      {
         finish();
         if (!keep_track()) return false;
         q.tell_bindings();
         return true;
      }
      /* After finish(), for calls which change what there is and what of it is
       * locked. The application's thread looks at that without the turn. */
      void alone()
      {
         if (!m_by) m_section = q.stop_application();
      }

   private:
      QueuedDevice &q;
      DeviceDdiMutex::Grant *m_by = nullptr;
      bool m_first = false, m_section = false;
   };

   /* At the end of a call which did not come from the inside of another one:
    * if nothing waits nobody is left who could name what has gone. */
   __attribute__((noinline)) void release_addresses()
   {
      if (!calls.idle()) return;
      kept.store(false, std::memory_order_relaxed);
      device->addresses.release();
   }

   /* For the worker. When this returns the application's threads are outside
    * of all functions here, or the one inside waits for the turn and looks at
    * nothing until it has it, which is after the worker's call. To enter
    * `mutex` is not enough: that always waits for the one inside, and that one
    * may be waiting for the worker. True: there is a section to leave. */
   bool stop_application()
   {
      for (unsigned polls = 0; !TryEnterCriticalSection(&mutex.section); ++polls) {
         if (calls.wanted()) return false;
         ddi_lock_poll(polls);
      }
      // As in DeviceDdiMutex::enter_section(), which its next entry completes.
      auto *const other = mutex.current.load(std::memory_order_relaxed);
      if (other != &mutex.nobody) {
         other->valid.store(false, std::memory_order_relaxed);
         FlushProcessWriteBuffers();
         for (unsigned polls = 0; other->inside.load(std::memory_order_relaxed) != DeviceDdiMutex::OUTSIDE; ++polls) {
            if (calls.wanted()) break;
            ddi_lock_poll(polls);
         }
         FlushProcessWriteBuffers();
      }
      return true;
   }

   /* The same for the usual case, in as few instructions as possible: the
    * thread has the grant of the lock and is not inside of another call. If
    * the call cannot be written down just so, all begins again with Caller. */
   class Usual {
   public:
      explicit Usual(QueuedDevice *q) : m_by(q->mutex.enter_by_grant()) {}
      ~Usual() { if (__builtin_expect(m_by != nullptr, true)) DeviceDdiMutex::lower_flag(m_by); }
      Usual(const Usual &) = delete;
      Usual &operator=(const Usual &) = delete;
      explicit operator bool() const { return __builtin_expect(m_by != nullptr, true); }

   private:
      DeviceDdiMutex::Grant *const m_by;
   };

   void note(HRESULT hr)
   {
      HRESULT none = S_OK;
      if (__builtin_expect(FAILED(hr), false)) failure.compare_exchange_strong(none, hr);
   }
   HRESULT result(HRESULT own = S_OK)
   {
      return __builtin_expect(failure.load(std::memory_order_relaxed) == S_OK, true) ? own : failure.exchange(S_OK);
   }

   /* Whether what a call was to bind, which has waited and was refused, is gone.
    * For the runtime it was bound when it went, so now nothing is: what was there
    * before must not come back for the draws behind, which may have been written
    * down without it. If it was refused for any other reason that stays, as it
    * does without a queue. */
   bool gone(HRESULT hr, HANDLE object) const { return __builtin_expect(FAILED(hr), false) && device->addresses.has(object); }
   template<typename Args> void bind_nothing(HRESULT, const Args &) {}
   void bind_nothing(HRESULT hr, const D3DDDIARG_SETSTREAMSOURCE &args)
   {
      const D3DDDIARG_SETSTREAMSOURCE nothing{args.Stream, nullptr, 0, 0};
      if (gone(hr, args.hVertexBuffer)) direct.pfnSetStreamSource(device, &nothing);
   }
   void bind_nothing(HRESULT hr, const D3DDDIARG_SETINDICES &args)
   {
      const D3DDDIARG_SETINDICES nothing{nullptr, 0};
      if (gone(hr, args.hIndexBuffer)) direct.pfnSetIndices(device, &nothing);
   }

   /* Calls which do not wait. */
   template<auto member> struct Now;
   template<typename Result, typename... Args, Result (APIENTRY *Functions::*member)(HANDLE, Args...)>
   struct Now<member> {
      static Result APIENTRY call(HANDLE h, Args... args)
      {
         auto *q = static_cast<QueuedDevice *>(h);
         Caller caller(q);
         caller.finish();
         return (q->direct.*member)(q->device, args...);
      }
   };

   /* The same for those which create something that is looked up here. */
   template<auto member> struct Creation;
   template<typename Args, HRESULT (APIENTRY *Functions::*member)(HANDLE, Args *)> struct Creation<member> {
      static HRESULT APIENTRY call(HANDLE h, Args *args)
      {
         auto *q = static_cast<QueuedDevice *>(h);
         Caller caller(q);
         caller.finish();
         caller.alone();
         return (q->direct.*member)(q->device, args);
      }
   };

   /* And for those which destroy something that is only looked up there. */
   template<auto member> struct Deletion {
      static HRESULT APIENTRY call(HANDLE h, HANDLE object)
      {
         auto *q = static_cast<QueuedDevice *>(h);
         Caller caller(q);
         caller.finish();
         caller.alone();
         caller.goes();
         return (q->direct.*member)(q->device, object);
      }
   };

   /* Calls with one structure. */
   template<auto member> struct State;
   template<typename Args, HRESULT (APIENTRY *Functions::*member)(HANDLE, const Args *)> struct State<member> {
      static void make(void *context, void *args)
      {
         auto *q = static_cast<QueuedDevice *>(context);
         const auto &call = *static_cast<const Args *>(args);
         q->bind_nothing((q->direct.*member)(q->device, &call), call);
      }
      static bool record(QueuedDevice *q, const Args *args)
      {
         void *const copy = args ? q->calls.record(make, sizeof(Args)) : nullptr;
         if (copy) std::memcpy(copy, args, sizeof(Args));
         return copy;
      }
      static bool record_quickly(QueuedDevice *q, const Args *args)
      {
         void *const copy = args ? q->calls.record_quickly(make, sizeof(Args)) : nullptr;
         if (!copy) return false;
         std::memcpy(copy, args, sizeof(Args));
         return true;
      }
      static HRESULT APIENTRY call(HANDLE h, const Args *args)
      {
         auto *q = static_cast<QueuedDevice *>(h);
         if (const Usual thread(q); thread && record_quickly(q, args)) return S_OK;
         return other(q, args);
      }
      __attribute__((noinline)) static HRESULT other(QueuedDevice *q, const Args *args)
      {
         Caller caller(q);
         if (caller.first() && record(q, args)) return S_OK;
         caller.finish();
         return (q->direct.*member)(q->device, args);
      }
   };
   /* Which bind one object. */
   template<auto member> struct Object {
      static void make(void *context, void *args)
      {
         auto *q = static_cast<QueuedDevice *>(context);
         const HANDLE object = *static_cast<const HANDLE *>(args);
         const HRESULT hr = (q->direct.*member)(q->device, object);
         if (q->gone(hr, object)) (q->direct.*member)(q->device, nullptr);
      }
      static bool record(QueuedDevice *q, HANDLE object)
      {
         void *const copy = q->calls.record(make, sizeof(object));
         if (copy) std::memcpy(copy, &object, sizeof(object));
         return copy;
      }
      static bool record_quickly(QueuedDevice *q, HANDLE object)
      {
         void *const copy = q->calls.record_quickly(make, sizeof(object));
         if (!copy) return false;
         std::memcpy(copy, &object, sizeof(object));
         return true;
      }
      static HRESULT APIENTRY call(HANDLE h, HANDLE object)
      {
         auto *q = static_cast<QueuedDevice *>(h);
         if (const Usual thread(q); thread && record_quickly(q, object)) return S_OK;
         return other(q, object);
      }
      __attribute__((noinline)) static HRESULT other(QueuedDevice *q, HANDLE object)
      {
         Caller caller(q);
         if (caller.first() && record(q, object)) return S_OK;
         caller.finish();
         return (q->direct.*member)(q->device, object);
      }
   };
   /* With values of shader registers, each of that size. */
   template<auto member, uint32_t size> struct Registers;
   template<typename Args, typename Value, HRESULT (APIENTRY *Functions::*member)(HANDLE, const Args *, const Value *), uint32_t size>
   struct Registers<member, size> {
      static constexpr uint32_t first = (sizeof(Args) + 15) & ~15u;
      static void make(void *context, void *args)
      {
         auto *q = static_cast<QueuedDevice *>(context);
         (q->direct.*member)(q->device, static_cast<const Args *>(args),
                             reinterpret_cast<const Value *>(static_cast<const BYTE *>(args) + first));
      }
      static bool allowed(const Args *args, const Value *values) { return args && values && args->Count <= 256; }
      static void write(void *copy, const Args *args, const Value *values)
      {
         std::memcpy(copy, args, sizeof(Args));
         copy_vertices(static_cast<BYTE *>(copy) + first, reinterpret_cast<const BYTE *>(values), args->Count * size);
      }
      static HRESULT APIENTRY call(HANDLE h, const Args *args, const Value *values)
      {
         auto *q = static_cast<QueuedDevice *>(h);
         // Few registers of 16 bytes, which need no call of memcpy(). To unroll
         // the loops takes more than it saves.
         if (const Usual thread(q); size == 16 && thread && args && values && args->Count - 1 < 64) {
            UINT count = args->Count;
            if (BYTE *out = static_cast<BYTE *>(q->calls.record_quickly(make, first + count * size))) {
               std::memcpy(out, args, sizeof(Args));
               const BYTE *in = reinterpret_cast<const BYTE *>(values);
               out += first;
#pragma GCC unroll 1
               for (; count >= 4; count -= 4, in += 64, out += 64) std::memcpy(out, in, 64);
#pragma GCC unroll 1
               for (; count; --count, in += 16, out += 16) std::memcpy(out, in, 16);
               return S_OK;
            }
         }
         return other(q, args, values);
      }
      __attribute__((noinline)) static HRESULT other(QueuedDevice *q, const Args *args, const Value *values)
      {
         Caller caller(q);
         if (caller.first() && allowed(args, values)) {
            if (void *const copy = q->calls.record(make, first + args->Count * size)) {
               write(copy, args, values);
               return S_OK;
            }
         }
         caller.finish();
         return (q->direct.*member)(q->device, args, values);
      }
   };

   struct Texture { UINT stage; HANDLE handle; };
   static void make_texture(void *context, void *args)
   {
      auto *q = static_cast<QueuedDevice *>(context);
      const auto &call = *static_cast<const Texture *>(args);
      const HRESULT hr = q->direct.pfnSetTexture(q->device, call.stage, call.handle);
      if (q->gone(hr, call.handle)) q->direct.pfnSetTexture(q->device, call.stage, nullptr);
   }
   static HRESULT APIENTRY set_texture(HANDLE h, UINT stage, HANDLE handle)
   {
      auto *q = static_cast<QueuedDevice *>(h);
      if (const Usual thread(q); thread) {
         if (void *const at = q->calls.record_quickly(make_texture, sizeof(Texture))) {
            *static_cast<Texture *>(at) = {stage, handle};
            return S_OK;
         }
      }
      return set_other_texture(q, stage, handle);
   }
   __attribute__((noinline)) static HRESULT set_other_texture(QueuedDevice *q, UINT stage, HANDLE handle)
   {
      Caller caller(q);
      if (caller.first()) {
         if (void *const at = q->calls.record(make_texture, sizeof(Texture))) {
            *static_cast<Texture *>(at) = {stage, handle};
            return S_OK;
         }
      }
      caller.finish();
      return q->direct.pfnSetTexture(q->device, stage, handle);
   }

   /* The surface with that handle. They are only created and destroyed while
    * no call waits, and what is read of them here never changes. */
   Surface *find(HANDLE handle)
   {
      KnownBuffer &known = known_buffer(handle);
      if (known.buffer == handle) return known.buffer;
      Surface *const surface = find_surface(device, handle);
      if (surface && surface->isBuffer() && !surface->external) known = {surface, surface->width, surface->indexSize};
      return surface;
   }

   void mark(uint32_t bits, bool set) { special = set ? special | bits : special & ~bits; }

   /* Bindings. What the driver refuses leaves the former one: it goes there at
    * once, as does the reason to the runtime. One which waits is kept track of
    * when no other call can come before it any more. */
   bool accepts(const D3DDDIARG_SETSTREAMSOURCE *args)
   {
      if (!args || args->Stream >= max_vertex_streams || args->Stride > max_stream_stride) return false;
      const Surface *const buffer = find(args->hVertexBuffer);
      return buffer ? buffer->isBuffer() && !buffer->indexSize && args->Offset <= buffer->width : !args->hVertexBuffer;
   }
   void bind(const D3DDDIARG_SETSTREAMSOURCE &args)
   {
      Surface *const buffer = find(args.hVertexBuffer);
      streams[args.Stream] = buffer;
      mark(1u << args.Stream, buffer && buffer->external);
      if (!args.Stream) vertices = nullptr;
   }
   /* After one which did not wait: whatever the driver has, see settle(). */
   void take_stream(UINT stream)
   {
      Surface *const buffer = device->vertexStreams[stream];
      const BoundMemory memory = bound_vertices(device, stream);
      streams[stream] = buffer;
      mark(1u << stream, memory.data || (buffer && buffer->external));
      if (stream) return;
      vertices = memory.data;
      stride = memory.size;
   }
   void take_indices()
   {
      const BoundMemory memory = bound_indices(device);
      indices = device->indexStream;
      mark(OUTSIDE_INDICES, memory.data || (indices && indices->external));
      userIndices = memory.data;
      userIndexSize = memory.size;
   }
   using StreamSource = State<&Functions::pfnSetStreamSource>;
   static HRESULT APIENTRY set_stream_source(HANDLE h, const D3DDDIARG_SETSTREAMSOURCE *args)
   {
      auto *q = static_cast<QueuedDevice *>(h);
      if (const Usual thread(q); thread && args && args->Stream < max_vertex_streams && args->Stride <= max_stream_stride) {
         const KnownBuffer &known = q->known_buffer(args->hVertexBuffer);
         if (known.buffer == args->hVertexBuffer && !known.indexSize && args->Offset <= known.width &&
             !(q->special >> args->Stream & 1) && StreamSource::record_quickly(q, args)) {
            q->streams[args->Stream] = known.buffer;
            return S_OK;
         }
      }
      return set_other_stream_source(q, args);
   }
   __attribute__((noinline)) static HRESULT set_other_stream_source(QueuedDevice *q, const D3DDDIARG_SETSTREAMSOURCE *args)
   {
      Caller caller(q);
      if (caller.first() && q->accepts(args) && StreamSource::record(q, args)) {
         q->bind(*args);
         return S_OK;
      }
      const bool settled = caller.settle();
      const HRESULT hr = q->direct.pfnSetStreamSource(q->device, args);
      if (settled && args && args->Stream < max_vertex_streams) q->take_stream(args->Stream);
      return hr;
   }

   bool accepts(const D3DDDIARG_SETINDICES *args)
   {
      const Surface *const buffer = args ? find(args->hIndexBuffer) : nullptr;
      return buffer ? buffer->isBuffer() && buffer->indexSize && buffer->indexSize == args->Stride : args && !args->hIndexBuffer;
   }
   void bind(const D3DDDIARG_SETINDICES &args)
   {
      indices = find(args.hIndexBuffer);
      mark(OUTSIDE_INDICES, indices && indices->external);
      userIndices = nullptr;
   }
   using IndexSource = State<&Functions::pfnSetIndices>;
   static HRESULT APIENTRY set_indices(HANDLE h, const D3DDDIARG_SETINDICES *args)
   {
      auto *q = static_cast<QueuedDevice *>(h);
      if (const Usual thread(q); thread && args && args->hIndexBuffer) {
         const KnownBuffer &known = q->known_buffer(args->hIndexBuffer);
         if (known.buffer == args->hIndexBuffer && known.indexSize == args->Stride && args->Stride &&
             !(q->special & OUTSIDE_INDICES) && IndexSource::record_quickly(q, args)) {
            q->indices = known.buffer;
            return S_OK;
         }
      }
      return set_other_indices(q, args);
   }
   __attribute__((noinline)) static HRESULT set_other_indices(QueuedDevice *q, const D3DDDIARG_SETINDICES *args)
   {
      Caller caller(q);
      if (caller.first() && q->accepts(args) && IndexSource::record(q, args)) {
         q->bind(*args);
         return S_OK;
      }
      const bool settled = caller.settle();
      const HRESULT hr = q->direct.pfnSetIndices(q->device, args);
      if (settled) q->take_indices();
      return hr;
   }

   using VertexDeclaration = Object<&Functions::pfnSetVertexShaderDecl>;
   static HRESULT APIENTRY set_declaration(HANDLE h, HANDLE declaration)
   {
      auto *q = static_cast<QueuedDevice *>(h);
      if (const Usual thread(q); thread) {
         const KnownDeclaration &known = q->known_declaration(declaration);
         if (known.handle == declaration && VertexDeclaration::record_quickly(q, declaration)) {
            q->declared = known.streams;
            return S_OK;
         }
      }
      return set_other_declaration(q, declaration);
   }
   __attribute__((noinline)) static HRESULT set_other_declaration(QueuedDevice *q, HANDLE declaration)
   {
      Caller caller(q);
      DeclaredStreams found;
      if (caller.first() && declared_streams(q->device, declaration, &found) &&
          VertexDeclaration::record(q, declaration)) {
         q->known_declaration(declaration) = {declaration, found};
         q->declared = found;
         return S_OK;
      }
      const bool settled = caller.settle();
      const HRESULT hr = q->direct.pfnSetVertexShaderDecl(q->device, declaration);
      if (settled) q->declared = bound_declaration(q->device);
      return hr;
   }
   static HRESULT APIENTRY create_declaration(HANDLE h, D3DDDIARG_CREATEVERTEXSHADERDECL *args, const D3DDDIVERTEXELEMENT *elements)
   {
      auto *q = static_cast<QueuedDevice *>(h);
      Caller caller(q);
      caller.finish();
      caller.alone();
      return q->direct.pfnCreateVertexShaderDecl(q->device, args, elements);
   }
   static HRESULT APIENTRY delete_declaration(HANDLE h, HANDLE declaration)
   {
      auto *q = static_cast<QueuedDevice *>(h);
      Caller caller(q);
      caller.finish();
      caller.alone();
      caller.goes();
      // If it is bound the streams which draws are taken to read stay the same,
      // although there will be no such draw.
      q->known_declaration(declaration) = {};
      return q->direct.pfnDeleteVertexShaderDecl(q->device, declaration);
   }

   struct Memory { D3DDDIARG_SETSTREAMSOURCEUM args; const void *data; };
   static void make_stream_memory(void *context, void *args)
   {
      auto *q = static_cast<QueuedDevice *>(context);
      const auto &call = *static_cast<const Memory *>(args);
      q->direct.pfnSetStreamSourceUm(q->device, &call.args, call.data);
   }
   void bind(const D3DDDIARG_SETSTREAMSOURCEUM &args, const void *data)
   {
      streams[args.Stream] = nullptr;
      mark(1u << args.Stream, data);
      if (args.Stream) return;
      vertices = data;
      stride = args.Stride;
   }
   static HRESULT APIENTRY set_stream_memory(HANDLE h, const D3DDDIARG_SETSTREAMSOURCEUM *args, const void *data)
   {
      auto *q = static_cast<QueuedDevice *>(h);
      Caller caller(q);
      const bool valid = args && args->Stream < max_vertex_streams && args->Stride <= max_stream_stride;
      if (caller.first() && valid) {
         if (!args->Stream && data && q->calls.open()) {
            q->bind(*args, data);
            q->told = false;
            return S_OK;
         }
         if (void *const at = q->calls.record(make_stream_memory, sizeof(Memory))) {
            *static_cast<Memory *>(at) = {*args, data};
            q->bind(*args, data);
            return S_OK;
         }
      }
      const bool settled = caller.settle();
      const HRESULT hr = q->direct.pfnSetStreamSourceUm(q->device, args, data);
      if (settled && valid) q->take_stream(args->Stream);
      return hr;
   }

   struct IndexMemory { UINT size; const void *data; };
   static void make_index_memory(void *context, void *args)
   {
      auto *q = static_cast<QueuedDevice *>(context);
      const auto &call = *static_cast<const IndexMemory *>(args);
      q->direct.pfnSetIndicesUm(q->device, call.size, call.data);
   }
   void bind(UINT size, const void *data)
   {
      indices = nullptr;
      mark(OUTSIDE_INDICES, data);
      userIndices = data;
      userIndexSize = size;
   }
   static HRESULT APIENTRY set_index_memory(HANDLE h, UINT size, const void *data)
   {
      auto *q = static_cast<QueuedDevice *>(h);
      Caller caller(q);
      const bool valid = !data || size == 2 || size == 4;
      if (caller.first() && valid) {
         if (data && q->calls.open()) {
            q->bind(size, data);
            q->told = false;
            return S_OK;
         }
         if (void *const at = q->calls.record(make_index_memory, sizeof(IndexMemory))) {
            *static_cast<IndexMemory *>(at) = {size, data};
            q->bind(size, data);
            return S_OK;
         }
      }
      const bool settled = caller.settle();
      const HRESULT hr = q->direct.pfnSetIndicesUm(q->device, size, data);
      if (settled) q->take_indices();
      return hr;
   }
   /* Before the driver draws or binds something at once. */
   void tell_bindings()
   {
      if (__builtin_expect(told, true)) return;
      told = true;
      if (vertices) {
         const D3DDDIARG_SETSTREAMSOURCEUM stream{0, stride};
         direct.pfnSetStreamSourceUm(device, &stream, vertices);
      }
      if (userIndices) direct.pfnSetIndicesUm(device, userIndexSize, userIndices);
   }

   /* Whether a draw reads nothing that the application may change afterwards,
    * and there is no failure to report. */
   bool can_wait_surely(bool indexed) const
   {
      return !(indexed ? special : special & ~OUTSIDE_INDICES) && failure.load(std::memory_order_relaxed) == S_OK;
   }
   /* The first half of that. */
   bool can_wait(bool indexed) const
   {
      const uint32_t why = indexed ? special : special & ~OUTSIDE_INDICES;
      return !why || can_still_wait(why, indexed);
   }
   __attribute__((noinline)) bool can_still_wait(uint32_t why, bool indexed) const
   {
      // What is bound may be gone after give_up(), see keep_track().
      if (!calls.open() || why & (LOCKED_SURFACES | OUTSIDE_INDICES | (OUTSIDE_STREAMS & declared.mask))) return false;
      if (!(why & LOCKED_BUFFERS)) return true;
      for (uint32_t mask = declared.mask; mask; mask &= mask - 1) {
         const Surface *buffer = streams[__builtin_ctz(mask)];
         if (buffer && buffer->queued.locks) return false;
      }
      return !indexed || !indices || !indices->queued.locks;
   }

   /* Whether a draw would read memory of the application as the driver has it
    * now, except for the vertices of the streams in `own`. It did not when it was
    * written down, but something may have been bound since from the inside of a
    * call before it. Nobody knows whether that memory is still there. That of a
    * buffer is, but what it holds may have changed after the draw was written
    * down: `buffers` is for that. */
   __attribute__((noinline)) bool reads_outside(bool indexed, uint32_t own = 0, bool buffers = true) const
   {
      const auto outside = [buffers](const Surface *buffer, const BoundMemory &memory) {
         return memory.data || (buffers && buffer && buffer->external);
      };
      if (indexed && outside(device->indexStream, bound_indices(device))) return true;
      for (uint32_t mask = bound_declaration(device).mask & ~own; mask; mask &= mask - 1) {
         const UINT stream = __builtin_ctz(mask);
         if (outside(device->vertexStreams[stream], bound_vertices(device, stream))) return true;
      }
      return false;
   }

   template<auto member> struct Draw;
   template<typename Args, typename... Rest, HRESULT (APIENTRY *Functions::*member)(HANDLE, const Args *, Rest...)>
   struct Draw<member> {
      static constexpr bool indexed = std::is_same_v<Args, D3DDDIARG_DRAWINDEXEDPRIMITIVE>;
      // The indices of this one are always in memory of the application.
      static constexpr bool fromMemory = std::is_same_v<Args, D3DDDIARG_DRAWINDEXEDPRIMITIVE2>;
      static void make(void *context, void *args)
      {
         auto *q = static_cast<QueuedDevice *>(context);
         if (__builtin_expect(q->calls.given_up(), false) && q->reads_outside(indexed)) return q->note(D3DERR_INVALIDCALL);
         q->note((q->direct.*member)(q->device, static_cast<const Args *>(args), Rest{}...));
      }
      static HRESULT APIENTRY call(HANDLE h, const Args *args, Rest... rest)
      {
         auto *q = static_cast<QueuedDevice *>(h);
         if (const Usual thread(q); thread && args && !fromMemory && q->can_wait_surely(indexed)) {
            if (void *const copy = q->calls.record_quickly(make, sizeof(Args))) {
               std::memcpy(copy, args, sizeof(Args));
               return S_OK;
            }
         }
         return other(q, args, rest...);
      }
      __attribute__((noinline)) static HRESULT other(QueuedDevice *q, const Args *args, Rest... rest)
      {
         Caller caller(q);
         if (caller.first() && args && q->calls.open()) {
            if (fromMemory || !q->can_wait(indexed)) {
               if (q->record_memory_draw(*args, rest...)) return q->result();
            } else if (void *const copy = q->calls.record(make, sizeof(Args))) {
               std::memcpy(copy, args, sizeof(Args));
               return q->result();
            }
         }
         caller.finish();
         if (caller.settled()) q->tell_bindings();
         else if (q->reads_outside(indexed, 0, false)) return q->result(D3DERR_INVALIDCALL);
         return q->result((q->direct.*member)(q->device, args, rest...));
      }
   };

   /* A draw with what it reads from the application's memory: first the
    * vertices from the first one in use on, then all indices. */
   struct MemoryDraw {
      D3DDDIARG_SETSTREAMSOURCEUM stream;
      UINT before; // Bytes to that first vertex.
      UINT bytes;  // Of the vertices.
      UINT indexSize; // If there are any.
      D3DPRIMITIVETYPE primitive;
      UINT minimum, range, primitives;
      UINT indices() const { return (bytes + 3) & ~3u; } // Where they are.
   };
   /* As reads_outside(): whether the declaration wants more of each vertex. */
   __attribute__((noinline)) bool reads_beyond(const MemoryDraw &call) const
   {
      const DeclaredStreams now = bound_declaration(device);
      const UINT count = call.indexSize ? call.range : draw_vertices(call.primitive, call.primitives);
      return ((now.mask & 1) && vertex_bytes(count, call.stream.Stride, now) > call.bytes) || reads_outside(false, 1);
   }
   static void make_memory_draw(void *context, void *args)
   {
      auto *q = static_cast<QueuedDevice *>(context);
      const auto &call = *static_cast<const MemoryDraw *>(args);
      const BYTE *const data = reinterpret_cast<const BYTE *>(&call + 1);
      if (__builtin_expect(q->calls.given_up(), false) && q->reads_beyond(call)) return q->note(D3DERR_INVALIDCALL);
      // Nothing reads what lies between this address and the copy.
      q->direct.pfnSetStreamSourceUm(q->device, &call.stream, reinterpret_cast<const void *>(uintptr_t(data) - call.before));
      if (call.indexSize) {
         const D3DDDIARG_DRAWINDEXEDPRIMITIVE2 draw{call.primitive, 0, call.minimum, call.range, 0, call.primitives};
         q->note(q->direct.pfnDrawIndexedPrimitive2(q->device, &draw, call.indexSize, data + call.indices(), nullptr));
      } else {
         const D3DDDIARG_DRAWPRIMITIVE draw{call.primitive, 0, call.primitives};
         q->note(q->direct.pfnDrawPrimitive(q->device, &draw, nullptr));
      }
      forget_vertices(q->device, 0); // The copy is for this draw alone.
   }
   /* Zero for draws which the driver refuses or which draw nothing. */
   static UINT draw_vertices(D3DPRIMITIVETYPE primitive, UINT primitives)
   {
      const bool valid = UINT(primitive) - D3DPT_POINTLIST <= UINT(D3DPT_TRIANGLEFAN) - D3DPT_POINTLIST && primitives - 1 < max_primitives;
      return valid ? vertex_count(primitive, primitives) : 0;
   }
   /* Bytes of so many vertices of stream zero. The last one ends with its last
    * element. */
   static uint64_t vertex_bytes(uint64_t count, UINT stride, const DeclaredStreams &declared)
   {
      return (count - 1) * stride + std::min(declared.firstBytes, stride);
   }
   /* The same, or zero if they had better be read where they are. */
   UINT memory_bytes(uint64_t count) const
   {
      if (declared.mask != 1 || (special & ~OUTSIDE_INDICES & (LOCKED_BUFFERS | LOCKED_SURFACES | 1)) != 1 || !stride || !count) return 0;
      const uint64_t bytes = vertex_bytes(count, stride, declared);
      return bytes <= most_memory ? UINT(bytes) : 0;
   }
   MemoryDraw *record_memory(UINT before, UINT vertexBytes, UINT indexBytes, UINT indexSize)
   {
      if (before > uintptr_t(calls.memory())) return nullptr;
      auto *draw = static_cast<MemoryDraw *>(calls.record(make_memory_draw, sizeof(MemoryDraw) + ((vertexBytes + 3) & ~3u) + indexBytes));
      if (!draw) return nullptr;
      told = false;
      draw->stream = {0, stride};
      draw->before = before;
      draw->bytes = vertexBytes;
      draw->indexSize = indexSize;
      return draw;
   }
   /* Null if that would go on beyond the last address. */
   static const BYTE *memory_at(const void *data, uint64_t offset, UINT bytes)
   {
      const uintptr_t room = UINTPTR_MAX - reinterpret_cast<uintptr_t>(data);
      return offset <= room && bytes - 1 <= room - uintptr_t(offset) ? static_cast<const BYTE *>(data) + size_t(offset) : nullptr;
   }
   bool record_vertices(D3DPRIMITIVETYPE primitive, UINT primitives, uint64_t first)
   {
      const UINT bytes = memory_bytes(draw_vertices(primitive, primitives));
      if (!bytes) return false;
      const BYTE *const from = memory_at(vertices, first, bytes);
      MemoryDraw *const draw = from ? record_memory(0, bytes, 0, 0) : nullptr;
      if (!draw) return false;
      draw->primitive = primitive;
      draw->primitives = primitives;
      copy_vertices(reinterpret_cast<BYTE *>(draw + 1), from, bytes);
      return true;
   }
   bool record_indexed(D3DPRIMITIVETYPE primitive, UINT primitives, int64_t base, const void *data, uint64_t start, UINT size, UINT minimum, UINT range)
   {
      const UINT count = draw_vertices(primitive, primitives);
      if ((size != 2 && size != 4) || !count || count > most_memory / size) return false;
      const BYTE *const from = memory_at(data, start, count * size);
      if (!from) return false;
      // The declared range may be larger than what is there.
      const IndexBounds bounds = index_bounds(from, count, size);
      if (!index_in_range(bounds.low, minimum, range) || !index_in_range(bounds.high, minimum, range)) return false;
      const UINT bytes = memory_bytes(uint64_t(bounds.high - bounds.low) + 1);
      const uint64_t before = uint64_t(bounds.low) * stride;
      const int64_t first = base + int64_t(before);
      if (!bytes || first < 0 || before > UINT_MAX) return false;
      const BYTE *const read = memory_at(vertices, uint64_t(first), bytes);
      MemoryDraw *const draw = read ? record_memory(UINT(before), bytes, count * size, size) : nullptr;
      if (!draw) return false;
      draw->primitive = primitive;
      draw->minimum = bounds.low;
      draw->range = bounds.high - bounds.low + 1;
      draw->primitives = primitives;
      BYTE *const copy = reinterpret_cast<BYTE *>(draw + 1);
      copy_vertices(copy, read, bytes);
      copy_vertices(copy + draw->indices(), from, count * size);
      return true;
   }
   bool record_memory_draw(const D3DDDIARG_DRAWPRIMITIVE &args, const UINT *)
   {
      return vertices && record_vertices(args.PrimitiveType, args.PrimitiveCount, uint64_t(args.VStart) * stride);
   }
   bool record_memory_draw(const D3DDDIARG_DRAWPRIMITIVE2 &args)
   {
      return vertices && record_vertices(args.PrimitiveType, args.PrimitiveCount, args.FirstVertexOffset);
   }
   bool record_memory_draw(const D3DDDIARG_DRAWINDEXEDPRIMITIVE &args)
   {
      return vertices && userIndices &&
         record_indexed(args.PrimitiveType, args.PrimitiveCount, int64_t(args.BaseVertexIndex) * stride, userIndices,
                        uint64_t(args.StartIndex) * userIndexSize, userIndexSize, args.MinIndex, args.NumVertices);
   }
   bool record_memory_draw(const D3DDDIARG_DRAWINDEXEDPRIMITIVE2 &args, UINT size, const void *data, const UINT *)
   {
      return vertices && data &&
         record_indexed(args.PrimitiveType, args.PrimitiveCount, args.BaseVertexOffset, data, args.StartIndexOffset, size,
                        args.MinIndex, args.NumVertices);
   }

   /* Clears, fills and copies of surfaces. A locked one may be any of them. */
   struct Clear { D3DDDIARG_CLEAR args; UINT rects; };
   static void make_clear(void *context, void *args)
   {
      auto *q = static_cast<QueuedDevice *>(context);
      const auto &call = *static_cast<const Clear *>(args);
      q->note(q->direct.pfnClear(q->device, &call.args, call.rects, reinterpret_cast<const RECT *>(&call + 1)));
   }
   static HRESULT APIENTRY clear(HANDLE h, const D3DDDIARG_CLEAR *args, UINT count, const RECT *rects)
   {
      auto *q = static_cast<QueuedDevice *>(h);
      Caller caller(q);
      if (caller.first() && args && !q->lockedSurfaces && (!count || (rects && count <= 256))) {
         if (auto *const copy = static_cast<Clear *>(q->calls.record(make_clear, sizeof(Clear) + count * sizeof(RECT)))) {
            *copy = {*args, count};
            if (count) std::memcpy(static_cast<void *>(copy + 1), rects, count * sizeof(RECT));
            return q->result();
         }
      }
      caller.finish();
      return q->result(q->direct.pfnClear(q->device, args, count, rects));
   }
   /* The runtime hears at once of those which the driver refuses. */
   bool can_wait(const D3DDDIARG_COLORFILL &args)
   {
      return SUCCEEDED(check_fill(find(args.hResource), &args)); // Which is never in memory of the application.
   }
   bool can_wait(const D3DDDIARG_BLT &args)
   {
      const Surface *src = find(args.hSrcResource), *dst = find(args.hDstResource);
      // A buffer cannot be copied by Blt. Its pending lock belongs to
      // the worker until finish(), so do not run check_copy on it here.
      if (!src || !dst || src->isBuffer() || dst->isBuffer()) return false;
      return SUCCEEDED(check_blt(dst, src, &args)) && !src->system && !src->external && !dst->system && !dst->external;
   }
   template<auto member> struct Copy;
   template<typename Args, HRESULT (APIENTRY *Functions::*member)(HANDLE, const Args *)> struct Copy<member> {
      static void make(void *context, void *args)
      {
         auto *q = static_cast<QueuedDevice *>(context);
         q->note((q->direct.*member)(q->device, static_cast<const Args *>(args)));
      }
      static HRESULT APIENTRY call(HANDLE h, const Args *args)
      {
         auto *q = static_cast<QueuedDevice *>(h);
         Caller caller(q);
         if (caller.first() && args && !q->lockedSurfaces && q->can_wait(*args)) {
            if (void *const copy = q->calls.record(make, sizeof(Args))) {
               std::memcpy(copy, args, sizeof(Args));
               return q->result();
            }
         }
         caller.finish();
         return q->result((q->direct.*member)(q->device, args));
      }
   };
   /* The application knows of so many locks now. */
   void count_locks(Surface *res, UINT locks, bool waiting)
   {
      UINT &all = res->isBuffer() ? lockedBuffers : lockedSurfaces;
      all += locks - res->queued.locks;
      res->queued.locks = locks;
      res->queued.waiting = waiting;
      mark(LOCKED_BUFFERS, lockedBuffers);
      mark(LOCKED_SURFACES, lockedSurfaces);
   }
   /* Those which the driver knows of, while nothing waits. */
   void count_locks(Surface *res)
   {
      if (res) count_locks(res, res->texture ? res->lockedLevels : res->locked ? 1 + res->furtherLocks : 0, false);
   }

   template<typename Set> static UINT lock_flags(Set &&set)
   {
      D3DDDI_LOCKFLAGS flags{};
      set(flags);
      return flags.Value;
   }
   struct Lock { D3DDDIARG_LOCK args; BYTE *store; };
   static void make_lock(void *context, void *args)
   {
      auto *q = static_cast<QueuedDevice *>(context);
      auto &call = *static_cast<Lock *>(args);
      if (call.store) {
         Surface *const buffer = find_surface(q->device, call.args.hResource);
         if (!buffer) { // Destroyed from the inside of a call before this one,
            delete[] call.store; // see drop_stores().
            return;
         }
         BYTE *const former = buffer->ownedBytes.release();
         buffer->ownedBytes.reset(call.store);
         buffer->queued.give_back(former);
      }
      q->direct.pfnLock(q->device, &call.args);
   }
   /* What a lock which went into the queue gets, and that there is one. */
   void lock_newest(QueuedSurface &buffer, D3DDDIARG_LOCK *args, UINT start)
   {
      args->pSurfData = buffer.newest + start;
      args->Pitch = args->SlicePitch = buffer.width;
      buffer.locks = 1;
      buffer.waiting = true;
      ++lockedBuffers;
      special |= LOCKED_BUFFERS;
   }
   bool record_lock(Surface *res, D3DDDIARG_LOCK *args)
   {
      const D3DDDI_LOCKFLAGS flags = args->Flags;
      D3DDDI_LOCKFLAGS allowed{};
      allowed.RangeValid = allowed.WriteOnly = allowed.NoOverwrite = allowed.Discard = allowed.DoNotWait = 1;
      allowed.MightDrawFromLocked = res->mightDrawLocked;
      const UINT width = res->queued.width;
      if (!width || res->queued.locks || args->SubResourceIndex ||
          (flags.Value & ~allowed.Value) || flags.NoOverwrite == flags.Discard) return false;
      const UINT start = flags.RangeValid ? args->Range.Offset : 0, bytes = flags.RangeValid ? args->Range.Size : 0;
      if (start >= width || bytes > width - start) return false;
      BYTE *store = nullptr;
      if (flags.Discard && !calls.idle() && !(store = take_store(res))) return false;
      auto *const lock = static_cast<Lock *>(calls.record(make_lock, sizeof(Lock)));
      if (!lock) {
         // The runtime may have destroyed it on the way through that.
         if (!store) return false;
         if (find(args->hResource)) res->queued.keep(store);
         else delete[] store;
         return false;
      }
      *lock = {*args, store};
      if (store) res->queued.newest = store;
      lock_newest(res->queued, args, start);
      return true;
   }
   /* Null if there is no memory for it, or too much in use. */
   BYTE *take_store(Surface *res)
   {
      if (BYTE *const store = res->queued.take()) return store;
      if (storeBytes + res->width > most_stores) return nullptr;
      BYTE *const store = new (std::nothrow) BYTE[QueuedSurface::bytes(res->width)]();
      if (store) {
         storeBytes += res->width;
         ++res->queued.stores;
      }
      return store;
   }
   /* Those which have yet to come to the driver with a lock do not count any
    * more either, but that has to free them. */
   void drop_stores(Surface *res)
   {
      storeBytes -= size_t(res->queued.stores) * res->width;
      res->queued.drop();
   }
   /* The lock and unlock of an append, which there are more of than of all
    * others. */
   static HRESULT APIENTRY lock(HANDLE h, D3DDDIARG_LOCK *args)
   {
      auto *q = static_cast<QueuedDevice *>(h);
      if (const Usual thread(q); thread && args) {
         const UINT form = lock_flags([](D3DDDI_LOCKFLAGS &flags) { flags.NoOverwrite = flags.RangeValid = 1; });
         const UINT open = lock_flags([](D3DDDI_LOCKFLAGS &flags) { flags.WriteOnly = flags.DoNotWait = 1; });
         const KnownBuffer &known = q->known_buffer(args->hResource);
         if (known.buffer == args->hResource && known.buffer && (args->Flags.Value & ~open) == form && !args->SubResourceIndex) {
            QueuedSurface &buffer = known.buffer->queued;
            if (!buffer.locks && args->Range.Offset < buffer.width && args->Range.Size <= buffer.width - args->Range.Offset) {
               if (auto *const lock = static_cast<Lock *>(q->calls.record_quickly(make_lock, sizeof(Lock)))) {
                  *lock = {*args, nullptr};
                  q->lock_newest(buffer, args, args->Range.Offset);
                  return S_OK;
               }
            }
         }
      }
      return other_lock(q, args);
   }
   __attribute__((noinline)) static HRESULT other_lock(QueuedDevice *q, D3DDDIARG_LOCK *args)
   {
      Caller caller(q);
      const HANDLE resource = args ? args->hResource : nullptr;
      if (caller.first())
         if (Surface *const res = q->find(resource); res && q->record_lock(res, args)) return S_OK;
      caller.finish();
      caller.alone();
      caller.keep_track();
      const HRESULT hr = q->direct.pfnLock(q->device, args);
      // All of them, if the runtime has come with some in between, and none of
      // a surface which it has destroyed.
      q->count_locks(q->find(resource));
      return hr;
   }
   static HRESULT APIENTRY unlock(HANDLE h, const D3DDDIARG_UNLOCK *args)
   {
      auto *q = static_cast<QueuedDevice *>(h);
      if (const Usual thread(q); thread && args) {
         const KnownBuffer &known = q->known_buffer(args->hResource);
         if (known.buffer == args->hResource && known.buffer && known.buffer->queued.waiting &&
             !(args->Flags.Value | args->SubResourceIndex) && Unlock::record_quickly(q, args)) {
            q->unlocked(known.buffer->queued);
            return S_OK;
         }
      }
      return other_unlock(q, args);
   }
   using Unlock = State<&Functions::pfnUnlock>;
   void unlocked(QueuedSurface &buffer)
   {
      buffer.locks = 0;
      buffer.waiting = false;
      if (!--lockedBuffers) special &= ~LOCKED_BUFFERS;
   }
   __attribute__((noinline)) static HRESULT other_unlock(QueuedDevice *q, const D3DDDIARG_UNLOCK *args)
   {
      Caller caller(q);
      const HANDLE resource = args ? args->hResource : nullptr;
      if (caller.first())
         if (Surface *const res = q->find(resource);
             res && res->queued.waiting && !(args->Flags.Value | args->SubResourceIndex) && Unlock::record(q, args)) {
            q->unlocked(res->queued);
            return S_OK;
         }
      caller.finish();
      caller.alone();
      caller.keep_track();
      const HRESULT hr = q->direct.pfnUnlock(q->device, args);
      q->count_locks(q->find(resource));
      return hr;
   }

   static HRESULT APIENTRY destroy_resource(HANDLE h, HANDLE resource)
   {
      auto *q = static_cast<QueuedDevice *>(h);
      Caller caller(q);
      caller.finish();
      caller.alone();
      caller.goes();
      if (Surface *const res = q->find(resource)) {
         q->count_locks(res, 0, false);
         q->drop_stores(res);
         for (UINT i = 0; i < max_vertex_streams; ++i) {
            if (q->streams[i] != res) continue;
            q->streams[i] = nullptr;
            q->mark(1u << i, false);
         }
         if (q->indices == res) {
            q->indices = nullptr;
            q->mark(OUTSIDE_INDICES, false);
         }
         q->known_buffer(resource) = {};
      }
      return q->direct.pfnDestroyResource(q->device, resource);
   }

   static HRESULT APIENTRY flush(HANDLE h, UINT flags)
   {
      auto *q = static_cast<QueuedDevice *>(h);
      Caller caller(q);
      caller.finish();
      if (caller.first() && (flags & D3DDDI_TRIM_MEMORY))
         for (Surface *res = q->device->surfaces; res; res = res->next) q->drop_stores(res);
      return q->direct.pfnFlush1(q->device, flags);
   }

   static HRESULT APIENTRY issue_query(HANDLE h, const D3DDDIARG_ISSUEQUERY *args)
   {
      auto *q = static_cast<QueuedDevice *>(h);
      Caller caller(q);
      if (caller.first()) {
         auto *const query = args ? find_query(q->device, args->hQuery) : nullptr;
         if (query && State<&Functions::pfnIssueQuery>::record(q, args)) {
            query->issued = q->calls.here();
            return S_OK;
         }
      }
      caller.finish();
      return q->direct.pfnIssueQuery(q->device, args);
   }
   static HRESULT APIENTRY get_query_data(HANDLE h, const D3DDDIARG_GETQUERYDATA *args)
   {
      auto *q = static_cast<QueuedDevice *>(h);
      Caller caller(q);
      if (caller.first()) {
         const auto *const query = args ? find_query(q->device, args->hQuery) : nullptr;
         const uint64_t issued = query ? query->issued : 0;
         // The question itself still waits. The runtime may have all calls made
         // when it hears that the worker begins, or destroy the query then.
         if (query && !q->calls.made(issued) && q->calls.push() && !q->calls.made(issued)) return S_FALSE;
      }
      caller.finish();
      return q->direct.pfnGetQueryData(q->device, args);
   }

   void trace_counters() const
   {
      const auto &sum = calls.counters();
      trace(TGD3D_TRACE_LEGACY9, S_OK, (UINT64_C(15) << 32) | sum.offers, (sum.written >> 10 << 32) | uint32_t(sum.made >> 10));
      trace(TGD3D_TRACE_LEGACY9, S_OK, (UINT64_C(16) << 32) | sum.wakes, (uint64_t(sum.waits) << 32) | sum.sleeps);
   }
   static HRESULT APIENTRY present(HANDLE h, D3DDDIARG_PRESENT1 *args)
   {
      auto *q = static_cast<QueuedDevice *>(h);
      Caller caller(q);
      if (caller.first() && trace_timing_enabled()) {
         const Emptied emptied = q->timed_finish();
         const Device &graphics = *q->device->slot.state;
         trace_timing(TGD3D_TIMING_LEGACY9_QUEUE, S_OK, graphics.submitted, graphics.completedCache, emptied.qpc, emptied.value);
      }
      caller.finish();
      if (caller.first() && ++q->frames % 256 == 0) q->trace_counters();
      return q->direct.pfnPresent1(q->device, args);
   }
   static HRESULT APIENTRY destroy_device(HANDLE h)
   {
      auto *q = static_cast<QueuedDevice *>(h);
      HRESULT hr;
      {
         Caller caller(q);
         caller.finish();
         q->trace_counters();
         hr = q->direct.pfnDestroyDevice(q->device);
         q->kept.store(false, std::memory_order_relaxed); // All of that was the device's.
      }
      q->calls.close(); // Which may be the end of `q`.
      return hr;
   }
};

inline QueuedDevice::Emptied QueuedDevice::timed_finish()
{
   const auto &now = calls.counters();
   const auto pair = [](uint32_t high, uint32_t low) { return uint64_t(high) << 32 | low; };
   const CallQueue::Counters before = now, &last = told_before;
   Emptied result{};
   emptying = result.qpc;
   result.qpc[0] = qpc_now();
   calls.finish();
   result.qpc[3] = qpc_now();
   emptying = nullptr;
   const uint64_t values[] = {
      now.made - before.made, now.written - last.written, now.made - last.made,
      pair(now.offers - last.offers, now.wakes - last.wakes), pair(now.waits - last.waits, now.sleeps - last.sleeps),
      UINT(now.waits != before.waits) | UINT(now.sleeps != before.sleeps) << 1,
   };
   std::copy(std::begin(values), std::end(values), result.value);
   told_before = now;
   return result;
}

inline bool QueuedDevice::install(Functions *table)
{
   Functions mine{};
#define TGD3D_QUEUED(member, ...) mine.member = __VA_ARGS__
#define TGD3D_QUEUED_AS(kind, member) mine.member = kind<&Functions::member>::call
   TGD3D_QUEUED_AS(Now, pfnSetDisplayMode);
   TGD3D_QUEUED(pfnPresent1, present);
   TGD3D_QUEUED_AS(Creation, pfnCreateResource2);
   TGD3D_QUEUED_AS(Now, pfnBufBlt1);
   TGD3D_QUEUED_AS(Now, pfnTexBlt1);
   TGD3D_QUEUED_AS(Now, pfnVolBlt1);
   TGD3D_QUEUED_AS(Creation, pfnOpenResource);
   TGD3D_QUEUED_AS(Now, pfnQueryResourceResidency);
   TGD3D_QUEUED_AS(Now, pfnSetPriority);
   TGD3D_QUEUED_AS(Now, pfnUpdateSubresourceUP);
   TGD3D_QUEUED(pfnDestroyResource, destroy_resource);
   TGD3D_QUEUED(pfnLock, lock);
   TGD3D_QUEUED(pfnUnlock, unlock);
   // Target views may be created lazily. Report a failed change before
   // the runtime can draw or clear into the previously bound surface.
   TGD3D_QUEUED_AS(Now, pfnSetRenderTarget);
   TGD3D_QUEUED_AS(Copy, pfnBlt);
   TGD3D_QUEUED(pfnClear, clear);
   TGD3D_QUEUED_AS(Copy, pfnColorFill);
   TGD3D_QUEUED_AS(Creation, pfnCreateQuery);
   TGD3D_QUEUED_AS(Deletion, pfnDestroyQuery);
   TGD3D_QUEUED(pfnIssueQuery, issue_query);
   TGD3D_QUEUED(pfnGetQueryData, get_query_data);
   TGD3D_QUEUED(pfnFlush1, flush);
   TGD3D_QUEUED_AS(Now, pfnCheckCounterInfo);
   TGD3D_QUEUED_AS(Now, pfnCheckCounter);
   TGD3D_QUEUED_AS(Now, pfnSetMarkerMode);
   TGD3D_QUEUED_AS(Now, pfnSetMarker);
   TGD3D_QUEUED(pfnDestroyDevice, destroy_device);
   TGD3D_QUEUED(pfnCreateVertexShaderDecl, create_declaration);
   TGD3D_QUEUED(pfnSetVertexShaderDecl, set_declaration);
   TGD3D_QUEUED(pfnDeleteVertexShaderDecl, delete_declaration);
   TGD3D_QUEUED(pfnSetStreamSource, set_stream_source);
   TGD3D_QUEUED(pfnSetStreamSourceUm, set_stream_memory);
   TGD3D_QUEUED_AS(State, pfnSetStreamSourceFreq);
   TGD3D_QUEUED_AS(State, pfnUpdateWInfo);
   TGD3D_QUEUED_AS(Now, pfnValidateDevice);
   TGD3D_QUEUED_AS(State, pfnSetViewport);
   TGD3D_QUEUED_AS(State, pfnSetScissorRect);
   TGD3D_QUEUED_AS(State, pfnSetZRange);
   TGD3D_QUEUED_AS(State, pfnSetRenderState);
   TGD3D_QUEUED_AS(State, pfnSetClipPlane);
   TGD3D_QUEUED_AS(Now, pfnSetDepthStencil);
   TGD3D_QUEUED(pfnSetTexture, set_texture);
   TGD3D_QUEUED_AS(State, pfnSetTextureStageState);
   TGD3D_QUEUED(pfnSetIndices, set_indices);
   TGD3D_QUEUED(pfnSetIndicesUm, set_index_memory);
   TGD3D_QUEUED_AS(Draw, pfnDrawIndexedPrimitive);
   TGD3D_QUEUED_AS(Draw, pfnDrawIndexedPrimitive2);
   TGD3D_QUEUED_AS(Draw, pfnDrawPrimitive);
   TGD3D_QUEUED_AS(Draw, pfnDrawPrimitive2);
   TGD3D_QUEUED_AS(Now, pfnCreateVertexShaderFunc);
   TGD3D_QUEUED_AS(Now, pfnCreatePixelShader);
   TGD3D_QUEUED_AS(Object, pfnSetVertexShaderFunc);
   TGD3D_QUEUED_AS(Object, pfnSetPixelShader);
   TGD3D_QUEUED_AS(Deletion, pfnDeleteVertexShaderFunc);
   TGD3D_QUEUED_AS(Deletion, pfnDeletePixelShader);
   TGD3D_QUEUED(pfnSetVertexShaderConst, Registers<&Functions::pfnSetVertexShaderConst, 16>::call);
   TGD3D_QUEUED(pfnSetVertexShaderConstI, Registers<&Functions::pfnSetVertexShaderConstI, 16>::call);
   TGD3D_QUEUED(pfnSetVertexShaderConstB, Registers<&Functions::pfnSetVertexShaderConstB, 4>::call);
   TGD3D_QUEUED(pfnSetPixelShaderConst, Registers<&Functions::pfnSetPixelShaderConst, 16>::call);
   TGD3D_QUEUED(pfnSetPixelShaderConstI, Registers<&Functions::pfnSetPixelShaderConstI, 16>::call);
   TGD3D_QUEUED(pfnSetPixelShaderConstB, Registers<&Functions::pfnSetPixelShaderConstB, 4>::call);
#undef TGD3D_QUEUED
#undef TGD3D_QUEUED_AS
   constexpr size_t slots = offsetof(Functions, pfnTrimResidencySet) / sizeof(void *) + 1;
   void *known[slots], *there[slots];
   std::memcpy(known, static_cast<const void *>(&mine), sizeof(known));
   std::memcpy(there, static_cast<const void *>(table), sizeof(there));
   for (size_t i = 0; i < slots; ++i)
      if (!known[i] != !there[i]) return false;
   std::memcpy(static_cast<void *>(&direct), there, sizeof(there));
   std::memcpy(static_cast<void *>(table), known, sizeof(known));
   return true;
}

} // namespace tgd3d::legacy9
