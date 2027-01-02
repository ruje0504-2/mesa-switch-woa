/* SPDX-License-Identifier: MIT
 *
 * QueuedDevice in front of the production driver, and that in front of the
 * counting backend. What the driver does is checked where it does it: after
 * all earlier calls of the application, by one thread at a time, and by the
 * worker only while it may call the runtime back. Where the worker has to be
 * at a certain place it waits there, so that nothing depends on how the
 * threads are scheduled. */

// Functions of the driver which these tests have no use for.
template<typename Function> struct Unused;
template<typename Result, typename... Args> struct Unused<Result (APIENTRY *)(HANDLE, Args...)> {
   static Result APIENTRY call(HANDLE, Args...) { return Result(); }
};
template<typename Function> void fill_unused(Function &slot) { if (!slot) slot = Unused<Function>::call; }

struct QueueSizes { uint32_t batch = 512, wake = 4096, spin = 30; };

struct QueueFixture : TriangleFixture {
   static inline QueueFixture *current = nullptr;
   enum Kind { Plain, ReadOnly, Promise, Renew }; // Of a lock.
   using Corners = std::array<FLOAT, 9>;

   D3DDDI_DEVICEFUNCS front{}; // What the runtime calls,
   QueuedDevice *queue;
   HANDLE handle;              // and with what.
   HANDLE declaration = nullptr;
   HRESULT answer;             // Of the runtime when the worker is about to begin.
   std::function<void()> beginning, returning, during; // What it does when that one begins or is through, and in finish().
   const uint64_t completedBefore = completed;

   // These belong to whoever has the turn.
   bool announced = false, ended = false;
   std::atomic<bool> busy{false};
   UINT draws = 0, byWorker = 0, flushes = 0, made = 0;
   bool withIndices = false; // The last draw.
   std::vector<FLOAT> expected; // Of the next draw: the positions.
   struct Read { uint64_t seq; const Resource *buffer; size_t at; std::vector<BYTE> bytes; };
   std::vector<Read> reads;     // Of draws which the GPU has yet to make.
   const void *last = nullptr;  // The addresses which the device kept in the end.
   decltype(D3D10DDI_DEVICEFUNCS::pfnDestroyResource) destroyCommon;

   // The rest is the application's.
   UINT recorded = 0, vertices = 0; // The latter in the buffer which was bound last.
   std::mutex widthsLock;
   std::map<HANDLE, UINT> widths; // Of all buffers from here, also of those which are gone.
   std::atomic<bool> held{false}, released{false};

   explicit QueueFixture(bool granted, HRESULT toBegin = S_OK, const QueueSizes &sizes = {}) : answer(toBegin)
   {
      current = this;
      completed = 0;
      install_query_functions(&table);
      fill_unused(table.pfnCheckCounter);
      fill_unused(table.pfnSetMarkerMode);
      fill_unused(table.pfnSetMarker);
      table.pfnFlush1 = [](HANDLE h, UINT) APIENTRY { CHECK(h == &current->legacy); ++current->flushes; return S_OK; };
      table.pfnCheckCounterInfo = [](HANDLE h, D3DDDIARG_COUNTER_INFO *) APIENTRY {
         CHECK(h == &current->legacy && !current->announced);
         if (current->during) current->during();
      };
      table.pfnDestroyDevice = [](HANDLE h) APIENTRY {
         // Nothing is left out, and the worker does not come back.
         CHECK(h == &current->legacy && !current->announced && !current->ended && current->made == current->recorded);
         current->ended = true;
         current->last = current->legacy.addresses.first;
         return S_OK;
      };
      legacy.queued = true;
      CHECK(prepare_draw_state(&legacy));
      queue = new QueuedDevice(&legacy, this, announce);
      queue->calls.batchBytes = sizes.batch;
      queue->calls.wakeBytes = sizes.wake;
      queue->calls.spinMicroseconds = sizes.spin;
      handle = queue;
      // It has to know all functions which the driver has.
      front = table;
      front.pfnSetMarker = nullptr;
      CHECK(!queue->install(&front) && front.pfnDrawPrimitive == table.pfnDrawPrimitive);
      front = table;
      CHECK(queue->install(&front) && front.pfnDrawPrimitive != table.pfnDrawPrimitive &&
            queue->direct.pfnDrawPrimitive == table.pfnDrawPrimitive);
      // Every call takes the short way through the queue's lock, or none does.
      if (granted) queue->mutex.grant_to_this_thread();
      else queue->mutex.entriesForGrant = UINT_MAX;

      legacy.graphics.pfnDraw = [](D3D10DDI_HDEVICE h, UINT count, UINT start) APIENTRY { current->fetch(D(h), count, start, 0, false); };
      legacy.graphics.pfnDrawIndexed = [](D3D10DDI_HDEVICE h, UINT count, UINT start, INT base) APIENTRY {
         current->fetch(D(h), count, start, base, true);
      };
      legacy.graphics.pfnDynamicIABufferMapDiscard = [](D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT sub, D3D10_DDI_MAP mode,
                                                        UINT flags, D3D10DDI_MAPPED_SUBRESOURCE *out) APIENTRY {
         current->unharmed(R(r)); // Those draws keep the storage which goes.
         current->forget([&](const Read &read) { return read.buffer == R(r); });
         cpu_map(h, r, sub, mode, flags, out);
      };
      legacy.graphics.pfnDynamicIABufferUnmap = [](D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT sub) APIENTRY {
         unmap_buffer(h, r, sub);
         current->unharmed(R(r));
      };
      destroyCommon = legacy.graphics.pfnDestroyResource;
      legacy.graphics.pfnDestroyResource = [](D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r) APIENTRY {
         current->forget([&](const Read &read) { return read.buffer == R(r); });
         current->destroyCommon(h, r);
      };
      declaration = declare(0);
      CHECK(front.pfnSetVertexShaderDecl(handle, declaration) == S_OK);
   }
   ~QueueFixture()
   {
      if (!ended) end();
      legacy.graphics.pfnDestroyResource = destroyCommon;
      completed = completedBefore;
      device.submitted = 0;
      current = nullptr;
   }
   // Whatever waits is made before the end. The queue is gone after that, or as
   // soon as the worker has left it. What the device has kept is not its own.
   void end()
   {
      CHECK(front.pfnDestroyDevice(handle) == S_OK && ended && legacy.addresses.first == last);
   }

   static HRESULT APIENTRY announce(HANDLE h, BOOL enable)
   {
      auto &f = *static_cast<QueueFixture *>(h);
      CHECK(&f == current && !f.queue->calls.on_worker() && !f.busy.load() && f.announced != bool(enable));
      f.announced = false;
      if (const auto &other = enable ? f.beginning : f.returning) other();
      if (enable && FAILED(f.answer)) return f.answer;
      f.announced = enable;
      return S_OK;
   }

   /* For whoever has the turn. */

   // The memory of a buffer that is kept for the next time, while nothing waits.
   static UINT unused_stores(const Surface *buffer)
   {
      UINT count = 0;
      BYTE *next = nullptr; // Each begins with its address.
      for (const BYTE *store : {buffer->queued.spare, buffer->queued.returned.load()})
         for (; store; store = next, ++count) std::memcpy(&next, store, sizeof(next));
      return count;
   }

   template<typename Which> void forget(Which &&which) { reads.erase(std::remove_if(reads.begin(), reads.end(), which), reads.end()); }
   // What draws in flight read has not changed.
   void unharmed(const Resource *buffer) const
   {
      const auto &bytes = nativeIo->memory.at(const_cast<Resource *>(buffer));
      for (const Read &read : reads)
         if (read.buffer == buffer) CHECK(!std::memcmp(&bytes[read.at], read.bytes.data(), read.bytes.size()));
   }
   const BYTE *look(Device *d, Resource *buffer, int64_t at, UINT size)
   {
      const auto &bytes = nativeIo->memory.at(buffer);
      CHECK(at >= 0 && size_t(at) + size <= bytes.size());
      const BYTE *const from = &bytes[size_t(at)];
      reads.push_back({d->recordingSeq(), buffer, size_t(at), {from, from + size}});
      buffer->sliceLastUse = d->recordingSeq();
      return from;
   }
   void fetch(Device *d, UINT count, UINT start, INT base, bool indexed)
   {
      CHECK(!busy.exchange(true) && queue->calls.on_worker() == announced && d->ddiMutex.held());
      CHECK(d->inputLayout && d->inputLayout->count == 1 && expected.size() == 3 * size_t(count));
      const auto &element = d->inputLayout->elements[0];
      const VertexBinding &vb = d->vb[element.InputSlot];
      CHECK(vb.buffer && (!indexed || d->indexBuffer));
      for (UINT k = 0; k < count; ++k) {
         int64_t vertex = int64_t(start) + k;
         if (indexed) {
            const UINT size = d->indexFormat == DXGI_FORMAT_R16_UINT ? 2 : 4;
            UINT index = 0;
            std::memcpy(&index, look(d, d->indexBuffer, int64_t(d->indexOffset) + vertex * size, size), size);
            vertex = int64_t(index) + base;
         }
         const int64_t at = int64_t(vb.offset) + vertex * vb.stride + element.AlignedByteOffset;
         CHECK(!std::memcmp(look(d, vb.buffer, at, 12), &expected[3 * k], 12));
      }
      ++draws;
      withIndices = indexed;
      byWorker += announced;
      CHECK(busy.exchange(false));
   }

   /* For the application. */

   static void run(void *, void *arguments)
   {
      std::function<void()> *call;
      std::memcpy(&call, arguments, sizeof(call));
      (*call)();
      delete call;
      ++current->made;
   }
   // Something for the driver's side to do or to look at after all calls so far.
   void then(std::function<void()> what)
   {
      auto *call = new std::function<void()>(std::move(what));
      auto *const by = queue->mutex.enter();
      ++recorded;
      if (void *const at = queue->calls.record(run, sizeof(call))) {
         std::memcpy(at, &call, sizeof(call));
      } else {
         queue->calls.finish();
         run(nullptr, &call);
      }
      queue->mutex.leave(by);
   }
   // All calls so far are made, and what belongs to the driver's side is here.
   void finish()
   {
      front.pfnCheckCounterInfo(handle, nullptr);
      CHECK(queue->calls.idle() && !announced && made == recorded);
   }
   // The end of a frame. The backend can not show anything, but by then the
   // driver has done what it does between two frames.
   HRESULT present()
   {
      D3DDDIARG_PRESENT1 args{};
      args.Flags.ColorFill = 1;
      const HRESULT hr = front.pfnPresent1(handle, &args);
      CHECK(queue->calls.idle() && !announced && made == recorded);
      return hr;
   }
   // The worker comes to this place and stays there, inside of a call, until it
   // is let go or the application needs the driver. `held` tells which.
   void hold()
   {
      released = false;
      then([this] {
         if (!queue->calls.on_worker()) return;
         held = true;
         CallQueueTest::wait_until([this] { return released.load() || CallQueueTest::wanted(queue->calls); });
         held = false;
      });
      CHECK(queue->calls.push());
      CallQueueTest::wait_until([this] { return held.load(); });
   }
   // The worker makes all calls so far without being asked for the turn.
   void let_go()
   {
      released = true;
      CHECK(queue->calls.push());
      const auto here = queue->calls.here();
      CallQueueTest::wait_until([&] { return queue->calls.made(here); });
      CHECK(!held.load());
   }
   // The GPU gets another submission and has all but so many behind it.
   void progress(UINT left)
   {
      then([this, left] {
         ++device.submitted;
         completed = device.submitted - std::min<uint64_t>(left, device.submitted - completed);
         forget([](const Read &read) { return read.seq <= completed; });
      });
   }

   HANDLE declare(UINT stream, UINT offset = 0)
   {
      const D3DDDIVERTEXELEMENT element{WORD(stream), WORD(offset), D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
      D3DDDIARG_CREATEVERTEXSHADERDECL args{};
      args.NumVertexElements = 1;
      CHECK(front.pfnCreateVertexShaderDecl(handle, &args, &element) == S_OK);
      return args.ShaderHandle;
   }
   Surface *buffer(UINT bytes, bool dynamic = true, UINT indexSize = 0, bool drawnLocked = false, const void *external = nullptr)
   {
      D3DDDI_SURFACEINFO info{};
      info.Width = bytes;
      info.Height = info.Depth = 1;
      info.pSysMem = external;
      D3DDDIARG_CREATERESOURCE2 desc{};
      desc.Format = indexSize == 2 ? D3DDDIFMT_INDEX16 : indexSize == 4 ? D3DDDIFMT_INDEX32 : D3DDDIFMT_VERTEXDATA;
      desc.Pool = external ? D3DDDIPOOL_SYSTEMMEM : D3DDDIPOOL_VIDEOMEMORY;
      desc.pSurfList = &info;
      desc.SurfCount = desc.MipLevels = 1;
      desc.Flags.VertexBuffer = !indexSize;
      desc.Flags.IndexBuffer = indexSize != 0;
      desc.Flags.Dynamic = dynamic;
      desc.Flags.MightDrawFromLocked = drawnLocked;
      CHECK(front.pfnCreateResource2(handle, &desc) == S_OK);
      auto *const made = static_cast<Surface *>(desc.hResource);
      CHECK(made->concurrent == (dynamic && !external) && made->queued.width == (made->concurrent ? bytes : 0));
      std::lock_guard<std::mutex> lock(widthsLock);
      widths[made] = bytes;
      return made;
   }
   static constexpr UINT size = 8; // Of the first of their two levels.
   Surface *surface(bool target, bool system)
   {
      D3DDDI_SURFACEINFO levels[2]{};
      for (UINT i = 0; i < 2; ++i) {
         levels[i].Width = levels[i].Height = size >> i;
         levels[i].Depth = 1;
      }
      D3DDDIARG_CREATERESOURCE2 args{};
      args.Format = D3DDDIFMT_A8R8G8B8;
      args.Pool = system ? D3DDDIPOOL_SYSTEMMEM : D3DDDIPOOL_VIDEOMEMORY;
      args.pSurfList = levels;
      args.SurfCount = args.MipLevels = 2;
      args.Flags.Texture = 1;
      args.Flags.RenderTarget = target;
      CHECK(front.pfnCreateResource2(handle, &args) == S_OK);
      return static_cast<Surface *>(args.hResource);
   }
   void destroy(Surface *surface) { CHECK(front.pfnDestroyResource(handle, surface) == S_OK); }
   // It goes, and another one like it is made. That one comes to its address if
   // the program does not keep it.
   Surface *replace(Surface *one)
   {
      const UINT bytes = one->isBuffer() ? one->width : 0, indexSize = one->indexSize;
      program_hand_on(one, sizeof(Surface));
      destroy(one);
      auto *const next = bytes ? buffer(bytes, true, indexSize) : surface(true, false);
      program_hand_on(nullptr, 0);
      return next;
   }

   BYTE *lock(Surface *buffer, UINT first, UINT bytes, Kind kind, bool drawn = false)
   {
      D3DDDIARG_LOCK args{};
      args.hResource = buffer;
      args.Flags.RangeValid = 1;
      args.Flags.ReadOnly = kind == ReadOnly;
      args.Flags.NoOverwrite = kind == Promise;
      args.Flags.Discard = kind == Renew;
      args.Flags.MightDrawFromLocked = drawn;
      args.Range.Offset = first;
      args.Range.Size = bytes;
      CHECK(front.pfnLock(handle, &args) == S_OK && args.pSurfData && args.Pitch == buffer->width);
      return static_cast<BYTE *>(args.pSurfData);
   }
   HRESULT try_unlock(Surface *buffer)
   {
      D3DDDIARG_UNLOCK args{};
      args.hResource = buffer;
      return front.pfnUnlock(handle, &args);
   }
   void unlock(Surface *buffer) { CHECK(try_unlock(buffer) == S_OK); }

   // The corners of a triangle, others for every number.
   static Corners corners(UINT number)
   {
      Corners result;
      for (UINT i = 0; i < 3; ++i) {
         result[3 * i] = FLOAT(number % 200);
         result[3 * i + 1] = FLOAT(number / 200 % 200);
         result[3 * i + 2] = FLOAT(number / 40000 * 3 + i);
      }
      return result;
   }
   static void put(void *at, UINT number)
   {
      const Corners c = corners(number);
      std::memcpy(at, c.data(), sizeof(c));
   }
   static bool holds(const void *at, UINT number)
   {
      const Corners c = corners(number);
      return !std::memcmp(at, c.data(), sizeof(c));
   }
   HRESULT set_stream(HANDLE buffer, UINT offset = 0, UINT stride = 12, UINT stream = 0)
   {
      const D3DDDIARG_SETSTREAMSOURCE args{stream, buffer, offset, stride};
      const HRESULT hr = front.pfnSetStreamSource(handle, &args);
      std::lock_guard<std::mutex> lock(widthsLock);
      const auto width = widths.find(buffer); // The buffer itself may be gone.
      if (hr == S_OK && width != widths.end()) vertices = (width->second - offset) / stride;
      return hr;
   }
   HRESULT set_indices(HANDLE buffer, UINT size = 2)
   {
      const D3DDDIARG_SETINDICES args{buffer, size};
      return front.pfnSetIndices(handle, &args);
   }
   HRESULT set_memory(const void *data, UINT stride = 12, UINT stream = 0)
   {
      const D3DDDIARG_SETSTREAMSOURCEUM args{stream, stride};
      return front.pfnSetStreamSourceUm(handle, &args, data);
   }
   // What the next draw has to find.
   void expect(UINT number, UINT triangles = 1)
   {
      then([this, number, triangles] {
         expected.clear();
         for (UINT i = 0; i < triangles; ++i) {
            const Corners c = corners(number + i);
            expected.insert(expected.end(), c.begin(), c.end());
         }
      });
   }
   HRESULT draw(UINT first, UINT triangles = 1)
   {
      const D3DDDIARG_DRAWPRIMITIVE args{D3DPT_TRIANGLELIST, 3 * first, triangles};
      return front.pfnDrawPrimitive(handle, &args, nullptr);
   }
   HRESULT draw_indexed(UINT start, INT base = 0)
   {
      const D3DDDIARG_DRAWINDEXEDPRIMITIVE args{D3DPT_TRIANGLELIST, base, 0, vertices, start, 1};
      return front.pfnDrawIndexedPrimitive(handle, &args);
   }
   void show(UINT first, UINT number) { expect(number); CHECK(draw(first) == S_OK); }
   // The first failure which nobody has heard of yet: a clear of nothing tells.
   HRESULT failure()
   {
      finish();
      D3DDDIARG_CLEAR nothing{};
      nothing.Flags = D3DCLEAR_TARGET;
      return front.pfnClear(handle, &nothing, 0, nullptr);
   }
};
using Corners = QueueFixture::Corners;

// Appending needs nothing from the driver. Each draw finds what was there when
// it was called, and nothing of the rest is looked at, not even at the first
// use, since the application may be writing it.
void queued_appends(bool granted)
{
   QueueFixture f(granted);
   constexpr UINT triangles = 50, triangle = QueueFixture::triangle;
   auto *buffer = f.buffer(triangles * triangle);
   CHECK(f.set_stream(buffer) == S_OK);
   for (UINT round = 0; round < 4; ++round) {
      f.lock(buffer, 0, 0, QueueFixture::Plain); // The promises begin anew.
      f.unlock(buffer);
      f.then([&] { f.io.bufferBoxes.clear(); });
      f.hold();
      BYTE *store = nullptr;
      for (UINT i = 0; i < triangles; ++i) {
         BYTE *const at = f.lock(buffer, i * triangle, triangle, QueueFixture::Promise);
         if (!i) store = at;
         CHECK(at == store + i * triangle);
         f.put(at, 1 + round * triangles + i);
         f.unlock(buffer);
         f.show(i, 1 + round * triangles + i);
         if (i == triangles / 2 && round & 1) f.progress(0);
      }
      CHECK(f.held.load() && store == buffer->bufferData());
      if (round & 2) f.let_go();
      f.finish();
      CHECK(f.draws == (round + 1) * triangles && !buffer->locked && !buffer->queued.locks && !buffer->queued.stores);
      CHECK(f.byWorker == (round & 2 ? round - 1 : 0) * triangles);
      for (const auto &box : f.io.bufferBoxes) CHECK(box.second - box.first <= triangle && box.first % triangle == 0);
      if (!round) CHECK(f.io.residentCreates == 1 && f.io.bufferUploadBytes == triangles * triangle);
   }
   // Without its flag the range says nothing.
   D3DDDIARG_LOCK whole{};
   whole.hResource = buffer;
   whole.Flags.NoOverwrite = 1;
   whole.Range.Offset = whole.Range.Size = triangle;
   f.hold();
   CHECK(f.front.pfnLock(f.handle, &whole) == S_OK && whole.pSurfData == buffer->bufferData() && f.held.load());
   f.put(static_cast<BYTE *>(whole.pSurfData), 7);
   f.unlock(buffer);
   f.show(0, 7);
   CHECK(f.held.load());
}

// To discard gives other memory as long as something still reads the former,
// and that is used again as soon as nothing does.
void queued_discards(bool granted)
{
   QueueFixture f(granted);
   constexpr UINT triangles = 6, triangle = QueueFixture::triangle;
   auto *buffer = f.buffer(triangles * triangle), *order = f.buffer(triangles * 6, true, 2);
   CHECK(f.set_stream(buffer) == S_OK && f.set_indices(order) == S_OK);
   UINT number = 1;
   std::vector<void *> used;
   bool created = true; // Then it has nothing in it which was there before.
   const auto fresh = [&](BYTE *at, UINT bytes) {
      CHECK(std::find(used.begin(), used.end(), at) == used.end());
      CHECK(!created || std::all_of(at, at + bytes, [](BYTE value) { return !value; }));
      used.push_back(at);
   };
   for (const auto *res : {buffer, order}) {
      std::array<std::unique_ptr<volatile BYTE[]>, 8> before;
      for (auto &memory : before) {
         memory.reset(new volatile BYTE[QueuedSurface::bytes(res->width)]);
         for (UINT i = 0; i < res->width; ++i) memory[i] = 0xcd;
      }
   }
   const auto frame = [&](bool waits) {
      BYTE *const at = f.lock(buffer, 0, buffer->width, QueueFixture::Renew);
      BYTE *const to = f.lock(order, 0, order->width, QueueFixture::Renew);
      if (waits) fresh(at, buffer->width), fresh(to, order->width);
      for (UINT i = 0; i < triangles; ++i) {
         const UINT other = (i + number) % triangles;
         const uint16_t indices[]{uint16_t(3 * other), uint16_t(3 * other + 1), uint16_t(3 * other + 2)};
         f.put(at + i * triangle, number + i);
         std::memcpy(to + 6 * i, indices, 6);
      }
      f.unlock(buffer);
      f.unlock(order);
      for (UINT i = 0; i < triangles; ++i) {
         f.expect(number + (i + number) % triangles);
         CHECK(f.draw_indexed(3 * i) == S_OK);
         f.show(i, number + i);
      }
      number += triangles;
   };
   f.finish();
   BYTE *const first = buffer->bufferData();
   CHECK(f.lock(buffer, 0, 0, QueueFixture::Renew) == first); // Nobody reads it.
   f.unlock(buffer);
   for (UINT round = 0; round < 30; ++round) {
      used.clear();
      f.hold();
      for (UINT i = 0; i < 4; ++i) frame(true);
      created = false;
      CHECK(f.held.load() && buffer->queued.stores == 4 && order->queued.stores == 4);
      if (round & 1) f.let_go();
      if (round & 2) f.progress(round % 3);
      f.finish();
      CHECK(buffer->bufferData() == used[6] && order->bufferData() == used[7]);
      CHECK(f.draws == 8 * triangles * (round + 1));
   }
   CHECK(f.byWorker == f.draws / 2);
   // The runtime may ask for all memory which is not in use.
   CHECK(f.front.pfnFlush1(f.handle, 0) == S_OK && f.flushes == 1);
   for (const auto *res : {buffer, order}) CHECK(res->queued.stores == 4 && QueueFixture::unused_stores(res) == 4);
   CHECK(f.front.pfnFlush1(f.handle, D3DDDI_TRIM_MEMORY) == S_OK && f.flushes == 2);
   for (const auto *res : {buffer, order}) CHECK(!res->queued.stores && !QueueFixture::unused_stores(res));
   frame(false);
   f.finish();
}

// More memory than that is not kept in addition, and without memory it goes
// on, too: the queue is emptied first, then nobody reads the store any more.
void queued_surface_stores()
{
   QueuedSurface surface;
   std::array<BYTE *, 5> all;
   for (BYTE *&store : all) store = new BYTE[QueuedSurface::bytes(1)];
   CHECK(!surface.take());
   for (UINT i = 0; i < 2; ++i) surface.keep(all[i]);
   for (UINT i = 2; i < 5; ++i) surface.give_back(all[i]);
   // First its own, then what has come back since, all of it at once.
   for (const UINT i : {1u, 0u, 4u}) CHECK(surface.take() == all[i]);
   surface.give_back(all[0]);
   for (const UINT i : {3u, 2u, 0u}) CHECK(surface.take() == all[i]);
   CHECK(!surface.take());
   surface.give_back(all[0]);
   surface.keep(all[1]);
   surface.stores = 2;
   surface.drop();
   CHECK(!surface.stores && !surface.take());
   for (UINT i = 2; i < 5; ++i) surface.keep(all[i]); // The destructor finds them.
}

void queued_store_limits(bool granted)
{
   QueueFixture f(granted);
   constexpr UINT most = 32u << 20;
   auto *large = f.buffer(most / 4);
   CHECK(f.set_stream(large) == S_OK);
   BYTE *last = nullptr;
   for (UINT i = 0; i < 6; ++i) {
      if (!i) f.hold();
      BYTE *const at = f.lock(large, 0, QueueFixture::triangle, QueueFixture::Renew);
      CHECK(f.held.load() == (i < 4) && (at == last) == (i == 4) && large->queued.stores == std::min(i + 1, 4u));
      last = at;
      f.put(at, 1 + i);
      f.unlock(large);
      f.show(0, 1 + i);
   }
   f.finish();
   f.destroy(large); // Which makes room again.
   auto *small = f.buffer(QueueFixture::triangle);
   CHECK(f.set_stream(small) == S_OK);
   last = nullptr;
   for (UINT i = 0; i < 4; ++i) {
      f.hold();
      if (i & 1) program_fail_new_after(0);
      BYTE *const at = f.lock(small, 0, QueueFixture::triangle, QueueFixture::Renew);
      program_fail_new_after(-1);
      // The second store is made at once, but returned before the next lock.
      CHECK(f.held.load() && at != last && small->queued.stores == 1);
      last = at;
      f.put(at, 10 + i);
      f.unlock(small);
      if (i & 1) {
         program_fail_new_after(0);
         CHECK(f.lock(small, 0, QueueFixture::triangle, QueueFixture::Renew) == at && !f.held.load());
         program_fail_new_after(-1);
         f.unlock(small);
      }
      f.show(0, 10 + i);
      f.finish();
   }
}

// Draws from a dynamic buffer do not look beside what they need. If much of it
// is missing here and there they had to search a long list, for ever: somebody
// has to catch up at the end of a frame.
void queued_late_chores(bool granted)
{
   constexpr UINT triangle = QueueFixture::triangle, chores = 8 * BufferUploadState::chore_bytes;
   QueueFixture f(granted);
   const auto &uploaded = f.io.bufferUploadBytes;
   const auto fill = [&](Surface *buffer, UINT first, UINT count, UINT number, QueueFixture::Kind kind) {
      BYTE *const at = f.lock(buffer, first * triangle, count * triangle, kind);
      for (UINT i = 0; i < count; ++i) f.put(at + i * triangle, number + i);
      f.unlock(buffer);
   };
   // These two are for the time between a frame and the next one.
   const auto lacks = [](Surface *buffer) {
      UINT bytes = 0;
      for (const auto &range : missing(buffer)) bytes += range.second - range.first;
      return bytes;
   };
   const auto end = [&](UINT waiting) {
      f.finish();
      CHECK(f.legacy.lateCount == waiting);
      CHECK(f.present() == D3DERR_NOTAVAILABLE && !f.legacy.lateCount && f.legacy.error == S_OK);
   };

   // The meshes of a level, written once. Every frame draws a part of them, in
   // any order, and more pieces than there is room for in other lists. All of
   // it arrives once: what is drawn with the first draw, the rest bit by bit.
   {
      constexpr UINT meshes = 12000, drawn = 1500, piece = 7;
      auto *pool = f.buffer(meshes * triangle);
      fill(pool, 0, meshes, 1, QueueFixture::Renew);
      CHECK(f.set_stream(pool) == S_OK);
      UINT frames = 0;
      for (; !frames || !pool->bufferUpload.settled(); ++frames) {
         CHECK(frames < 8);
         for (UINT i = 0; i < drawn; ++i) {
            const UINT mesh = (i * 7 + frames) % drawn * piece;
            f.show(mesh, 1 + mesh);
         }
         f.progress(2);
         f.finish();
         const uint64_t before = uploaded;
         CHECK(before + lacks(pool) == pool->width && (frames || before == drawn * triangle));
         end(1);
         CHECK(uploaded + lacks(pool) == pool->width && uploaded - before <= chores);
         // Less than half of the draws have to search any longer.
         if (frames == 1) CHECK(missing(pool).size() < drawn / 2);
      }
      CHECK(uploaded == pool->width && f.io.residentCreates == 1);
      f.destroy(pool);
   }

   // One which is filled from front to back, with a lock in every frame and
   // many draws after that. What the application is about to write is not sent
   // before it has done so. Only if it does not go on the rest follows.
   {
      constexpr UINT each = 300, frames = 10;
      auto *list = f.buffer((frames + 2) * each * triangle);
      CHECK(f.set_stream(list) == S_OK);
      const uint64_t before = uploaded;
      const auto frame = [&](UINT first) {
         for (UINT i = 0; i < 2 * each; ++i) f.show(first + i % each, 1 + first + i % each);
         f.progress(2);
         end(1);
      };
      for (UINT i = 0; i < frames; ++i) {
         fill(list, i * each, each, 1 + i * each, QueueFixture::Promise);
         frame(i * each);
         CHECK(uploaded - before == (i + 1) * each * triangle);
      }
      for (UINT quiet = each; !list->bufferUpload.settled(); quiet += 2 * each) {
         CHECK(quiet < 6000);
         frame(0);
         if (quiet + 2 * each < 16 * BufferUploadState::chore_draws) CHECK(uploaded - before == frames * each * triangle);
      }
      CHECK(uploaded - before == list->width);
      f.destroy(list);
   }

   // A draw keeps to its own part, even if a little more would shorten a long
   // list: the application may be writing that.
   {
      constexpr UINT count = 60;
      auto *pairs = f.buffer(3 * count * triangle);
      fill(pairs, 0, 3 * count, 1, QueueFixture::Renew);
      CHECK(f.set_stream(pairs) == S_OK);
      const uint64_t before = uploaded;
      for (UINT i = 0; i < count; ++i) {
         f.expect(1 + 3 * i, 2);
         CHECK(f.draw(3 * i, 2) == S_OK);
      }
      f.finish();
      CHECK(uploaded - before == 2 * count * triangle && missing(pairs).size() == count);
      f.destroy(pairs);
   }

   // Nothing has to search in a short list, so what it says can wait.
   {
      auto *few = f.buffer(16 * triangle);
      fill(few, 0, 16, 1, QueueFixture::Renew);
      CHECK(f.set_stream(few) == S_OK);
      for (UINT mesh = 0; mesh < 16; mesh += 5) f.show(mesh, 1 + mesh);
      end(0);
      CHECK(lacks(few) == 12 * triangle);
      // Nor if there are draws which still need what the storage holds.
      fill(few, 1, 1, 2, QueueFixture::Plain);
      f.show(1, 2);
      end(0);
      CHECK(lacks(few) == 11 * triangle);
      f.destroy(few);
   }

   // Eight have their turn in one frame, the others later. None is touched
   // while the application may be writing to it, or when it is gone.
   constexpr UINT meshes = 100, piece = 5, rest = (piece - 1) * triangle;
   const auto pool = [&](UINT number) {
      auto *const buffer = f.buffer(meshes * triangle);
      fill(buffer, 0, meshes, number, QueueFixture::Renew);
      return buffer;
   };
   const auto draw = [&](Surface *buffer, UINT number, UINT first = 0) {
      CHECK(f.set_stream(buffer) == S_OK);
      for (UINT mesh = first; mesh < meshes; mesh += piece) f.show(mesh, number + mesh);
   };
   std::array<Surface *, 10> pools;
   for (UINT i = 0; i < pools.size(); ++i) draw(pools[i] = pool(1 + i * meshes), 1 + i * meshes);
   f.finish();
   CHECK(f.legacy.lateCount == 8 && pools[7]->late && !pools[8]->late && !pools[9]->late);
   for (const UINT gone : {2u, 7u, 9u}) f.destroy(pools[gone]);
   CHECK(f.legacy.lateCount == 6);
   BYTE *const at = f.lock(pools[1], 3 * triangle, triangle, QueueFixture::Promise);
   end(6);
   // One of the parts is left: all are of the same size, but it is the longest.
   for (const UINT i : {0u, 3u, 4u, 5u, 6u}) CHECK(!pools[i]->late && lacks(pools[i]) == rest);
   for (const UINT i : {1u, 8u}) CHECK(!pools[i]->late && lacks(pools[i]) == meshes / piece * rest);
   f.put(at, 7777);
   f.unlock(pools[1]);
   for (const UINT i : {0u, 1u, 8u}) {
      draw(pools[i], 1 + i * meshes);
      f.show(3, i == 1 ? 7777 : 1 + i * meshes + 3);
   }
   end(2);
   CHECK(lacks(pools[0]) == rest - triangle);
   for (const UINT i : {1u, 3u, 4u, 5u, 6u, 8u}) CHECK(lacks(pools[i]) == rest);

   // A failure only means that the rest has to wait. A lost device is noticed
   // when the driver asks what the GPU is through with, and ends it.
   auto *const other = pool(9001), *const last = pool(1);
   draw(other, 9001);
   f.finish();
   f.io.failBufferUpload = true;
   end(1);
   CHECK(!f.io.failBufferUpload && lacks(other) == meshes / piece * rest);
   CHECK(f.set_stream(last) == S_OK);
   f.show(0, 1);
   f.progress(2);
   f.finish();
   fill(last, 1, meshes - 1, 5002, QueueFixture::Plain);
   CHECK(f.set_stream(other) == S_OK);
   f.show(2, 9003);
   draw(last, 5001, piece);
   f.finish();
   CHECK(f.legacy.lateCount == 2 && other->late && last->late);
   const UINT attempts = f.io.bufferUpdateAttempts, lack = lacks(last);
   const auto report = std::exchange(f.device.um.pfnSetErrorCb,
      [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY { nativeIo->owner->error = hr; });
   const uint64_t through = std::exchange(completed, UINT64_MAX);
   CHECK(FAILED(f.present()) && FAILED(f.device.lost) && f.io.bufferUpdateAttempts == attempts && lacks(last) == lack);
   completed = through;
   f.device.lost = S_OK;
   f.device.um.pfnSetErrorCb = report;
   f.show(3 * piece + 1, 5001 + 3 * piece + 1);
   end(2);
   CHECK(lacks(other) == rest && lacks(last) == rest);
   CHECK(!f.io.vertexMaps && !f.io.bufferRenames);
}

// The runtime hears of the first failure from the next call which can tell it,
// once, and that call is made nevertheless.
void queued_failures(bool granted)
{
   QueueFixture f(granted);
   auto *buffer = f.buffer(4 * QueueFixture::triangle);
   BYTE *const at = f.lock(buffer, 0, buffer->width, QueueFixture::Renew);
   for (UINT i = 0; i < 4; ++i) f.put(at + i * QueueFixture::triangle, 1 + i);
   f.unlock(buffer);
   CHECK(f.set_stream(buffer) == S_OK);
   for (const bool worker : {true, false}) {
      const UINT draws = f.draws;
      f.hold();
      f.show(0, 1);
      CHECK(f.draw(4) == S_OK); // Beyond the end, which nobody knows yet.
      CHECK(f.set_stream(buffer, 0, 8) == S_OK && f.draw(0) == S_OK && f.set_stream(buffer) == S_OK); // Fails for another reason.
      f.show(1, 2);
      CHECK(f.held.load());
      if (worker) f.let_go();
      else f.finish();
      f.expect(3);
      CHECK(f.draw(2) == E_INVALIDARG);
      f.show(3, 4);
      f.show(0, 1);
      f.finish();
      CHECK(f.draws == draws + 5);
   }
   // Any call which has a result of that kind tells it, also one which does not wait.
   CHECK(f.draw(4) == S_OK);
   CHECK(f.failure() == E_INVALIDARG && f.failure() == S_OK);
   D3DDDIARG_COLORFILL unknown{};
   CHECK(f.draw(4) == S_OK && f.front.pfnColorFill(f.handle, &unknown) == E_INVALIDARG);
   f.show(0, 1);
   const FLOAT outside[9]{};
   CHECK(f.draw(4) == S_OK && f.set_memory(outside) == S_OK && f.set_memory(nullptr) == S_OK && f.set_stream(buffer) == S_OK);
   f.finish();
   f.expect(2);
   CHECK(f.draw(1) == E_INVALIDARG && f.draw(1) == S_OK);
   // A lost device, too.
   const auto report = std::exchange(f.device.um.pfnSetErrorCb,
      [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY { nativeIo->owner->error = hr; });
   f.then([&] { f.device.lost = D3DDDIERR_DEVICEREMOVED; });
   CHECK(f.draw(1) == S_OK);
   f.finish();
   CHECK(f.draw(1) == D3DDDIERR_DEVICEREMOVED);
   f.finish();
   f.device.lost = S_OK;
   CHECK(f.draw(1) == D3DDDIERR_DEVICEREMOVED && f.draw(1) == S_OK);
   f.finish();
   f.device.um.pfnSetErrorCb = report;
}

// Calls from the inside of others, out of functions of the runtime which the
// driver calls.
void queued_nested(bool granted)
{
   constexpr UINT triangle = QueueFixture::triangle;
   for (const bool worker : {true, false}) {
      QueueFixture f(granted);
      Surface *buffers[2]{f.buffer(2 * triangle), f.buffer(2 * triangle)};
      for (UINT i = 0; i < 2; ++i) {
         BYTE *const at = f.lock(buffers[i], 0, 2 * triangle, QueueFixture::Renew);
         f.put(at, 10 * i + 1);
         f.put(at + triangle, 10 * i + 2);
         f.unlock(buffers[i]);
      }
      CHECK(f.set_stream(buffers[0]) == S_OK);
      const auto draw_here = [&](UINT first, UINT number) {
         const UINT draws = f.draws;
         const auto c = QueueFixture::corners(number);
         f.expected.assign(c.begin(), c.end());
         CHECK(f.draw(first) == S_OK && f.draws == draws + 1);
      };
      // One which changes nothing that is kept track of here. What the
      // application has bound since is not for it.
      const Corners memory = QueueFixture::corners(7);
      f.hold();
      f.show(0, 1);
      f.then([&] {
         const D3DDDIARG_RENDERSTATE state{D3DDDIRENDERSTATETYPE(D3DRS_CULLMODE), D3DCULL_NONE};
         CHECK(f.queue->calls.on_worker() == worker && f.front.pfnSetRenderState(f.handle, &state) == S_OK);
         draw_here(1, 2);
      });
      f.show(0, 1);
      CHECK(f.set_memory(memory.data()) == S_OK);
      f.show(0, 7);
      CHECK(f.set_memory(memory.data()) == S_OK && f.held.load());
      if (worker) f.let_go();
      f.finish();
      CHECK(f.draws == 4 && f.queue->calls.open());

      // From a call which does not wait: the next ones know of it.
      const Corners outside = QueueFixture::corners(5);
      auto *external = f.buffer(triangle, false, 0, false, outside.data());
      f.during = [&] { CHECK(f.set_stream(external) == S_OK); draw_here(0, 5); };
      f.finish();
      f.during = nullptr;
      const UINT draws = f.draws;
      f.show(0, 5);
      CHECK(f.queue->calls.idle() && f.draws == draws + 1 && f.queue->calls.open());

      // When the runtime hears that the worker is through.
      CHECK(f.set_stream(buffers[0]) == S_OK);
      f.hold();
      f.show(1, 2);
      f.returning = [&] { CHECK(f.set_stream(buffers[1]) == S_OK); };
      f.finish();
      f.returning = nullptr;
      f.show(1, 12);
      f.finish();
      CHECK(f.draws == draws + 3 && f.queue->calls.open());

      // One which comes too late for what has been written down since. After
      // that nothing is, and the driver knows best.
      f.hold();
      f.then([&] { CHECK(f.queue->calls.on_worker() == worker && f.set_stream(external) == S_OK); });
      if (worker) f.let_go();
      else f.finish();
      CHECK(!f.queue->calls.open());
      // Return straight from the callback to the next draw. There can
      // still be room in the ring, but the stream is now external.
      f.show(0, 5);
      CHECK(f.draws == draws + 4 && f.queue->calls.idle());
      CHECK(f.set_stream(buffers[0]) == S_OK);
      f.show(0, 1);
      CHECK(f.draws == draws + 5 && f.queue->calls.idle());
   }
}

// The runtime comes back with calls of its own when it hears that the worker
// begins or that it is through, just when another call is to be written down or
// goes to the driver. That one is the last of them, for the driver and for what
// is kept track of here.
void queued_between(bool granted)
{
   constexpr UINT triangle = QueueFixture::triangle;
   enum : UINT { Own, Another, Beside, Memory, Outside }; // Where vertices are,
   enum : UINT { Order, OutsideOrder, OrderInMemory };    // and indices.
   enum : UINT { Begins, Restarts, Closed, occasions };
   constexpr UINT firsts = 11, lasts = 12; // Kinds of calls.
   const uint16_t low[]{0, 1, 2}, high[]{3, 4, 5};
   for (UINT all = 0; all < occasions * firsts * lasts; ++all) {
      const UINT occasion = all / firsts / lasts, first = all / lasts % firsts, last = all % lasts;
      QueueFixture f(granted);
      CallQueue &calls = f.queue->calls;
      Surface *const buffers[]{f.buffer(2 * triangle), f.buffer(2 * triangle), f.buffer(2 * triangle)};
      std::array<BYTE, 2 * triangle> memory, outside;
      UINT number = 1, shows[5]{}; // In each of them the first of two triangles.
      const auto fill = [&](UINT source, BYTE *at) {
         f.put(at, shows[source] = number);
         f.put(at + triangle, number + 1);
         number += 2;
      };
      const auto renew = [&](UINT source) {
         fill(source, f.lock(buffers[source], 0, 2 * triangle, QueueFixture::Renew));
         f.unlock(buffers[source]);
      };
      for (const UINT source : {Own, Another, Beside}) renew(source);
      fill(Memory, memory.data());
      fill(Outside, outside.data());
      auto *const external = f.buffer(2 * triangle, false, 0, false, outside.data());
      auto *const order = f.buffer(6, true, 2), *const externalOrder = f.buffer(6, false, 2, false, high);
      std::memcpy(f.lock(order, 0, 6, QueueFixture::Renew), low, 6);
      f.unlock(order);
      auto *const spare = f.buffer(triangle);
      const HANDLE declarations[]{f.declaration, f.declare(1)};
      // What is bound.
      UINT streams[]{Own, Beside}, declared = 0, indices = Order;
      CHECK(f.set_stream(buffers[Beside], 0, 12, 1) == S_OK && f.set_stream(buffers[Own]) == S_OK && f.set_indices(order) == S_OK);
      if (first == 8) { // Which of the streams counts makes a difference then.
         CHECK(f.set_memory(memory.data(), 12, 1) == S_OK);
         streams[1] = Memory;
      }
      const auto change = [&](UINT kind, UINT declaration) {
         switch (kind) {
         case 0: CHECK(f.set_stream(buffers[Own]) == S_OK); streams[0] = Own; break;
         case 1: CHECK(f.set_stream(buffers[Another]) == S_OK); streams[0] = Another; break;
         case 2: CHECK(f.set_stream(external) == S_OK); streams[0] = Outside; break;
         case 3: CHECK(f.set_memory(memory.data()) == S_OK); streams[0] = Memory; break;
         case 4: CHECK(f.set_memory(memory.data(), 12, 1) == S_OK); streams[1] = Memory; break;
         case 5: CHECK(f.set_indices(order) == S_OK); indices = Order; break;
         case 6: CHECK(f.set_indices(externalOrder) == S_OK); indices = OutsideOrder; break;
         case 7: CHECK(f.front.pfnSetIndicesUm(f.handle, 2, high) == S_OK); indices = OrderInMemory; break;
         case 8: CHECK(f.front.pfnSetVertexShaderDecl(f.handle, declarations[declaration]) == S_OK); declared = declaration; break;
         case 9: renew(Own); break;
         case 10: CHECK(f.draw(0) == S_OK); break;
         case 11: f.unlock(spare); break;
         case 12: CHECK(f.front.pfnFlush1(f.handle, D3DDDI_TRIM_MEMORY) == S_OK); break;
         }
      };
      UINT visits = 0;
      const auto visit = [&] {
         ++visits;
         change(first < 10 ? first : 12, 1);
         const Corners c = QueueFixture::corners(shows[streams[declared]]);
         f.expected.assign(c.begin(), c.end());
         const UINT draws = f.draws;
         CHECK(f.draw(0) == S_OK && f.draws == draws + 1 && calls.idle());
      };
      if (last == 11) f.lock(spare, 0, 0, QueueFixture::Promise);
      f.finish();
      calls.batchBytes = calls.wakeBytes = 1;
      f.expect(shows[Own]); // One call waits, and there is no room for the next one.
      if (occasion == Begins) {
         f.beginning = visit;
      } else {
         CHECK(calls.push());
         f.returning = visit;
         calls.restartBytes = 1;
         calls.open(occasion != Closed);
      }
      change(last, first != 8);
      // Memory of the application is only noted as long as that is possible.
      const bool noted = occasion != Closed && (last == 3 || last == 7);
      CHECK(visits == !noted);
      f.beginning = f.returning = nullptr;
      calls.batchBytes = 1u << 20; // From here on the worker hears of nothing.
      calls.wakeBytes = calls.restartBytes = 1u << 30;
      calls.open(true);
      const UINT before = visits + (last == 10);
      for (const bool indexed : {false, true}) {
         f.finish();
         const UINT source = streams[declared];
         f.expect(shows[source] + (indexed && indices != Order));
         CHECK((indexed ? f.draw_indexed(0) : f.draw(0)) == S_OK);
         const bool held = source < Memory, copied = source == Memory && !declared;
         CHECK(calls.idle() != (!indexed ? held || copied : indices == Order ? held : indices == OrderInMemory && copied));
      }
      f.finish();
      CHECK(f.draws == before + 2 && f.withIndices && calls.open() && !spare->queued.locks && !spare->locked);
      for (const Surface *res : buffers) CHECK(QueueFixture::unused_stores(res) == res->queued.stores);
   }
}

// A change of what is kept track of which comes out of a call that has waited
// is too late for what has been written down since. From then on no call waits.
void queued_late_changes(bool granted)
{
   constexpr UINT triangle = QueueFixture::triangle;
   const Corners outside = QueueFixture::corners(5);
   const uint16_t indices[]{0, 1, 2};
   for (UINT kind = 0; kind < 9; ++kind)
      for (const bool worker : {true, false}) {
         QueueFixture f(granted);
         auto *buffer = f.buffer(triangle), *order = f.buffer(6, true, 2), *other = f.buffer(triangle), *last = f.buffer(triangle);
         f.put(f.lock(buffer, 0, triangle, QueueFixture::Renew), 1);
         f.unlock(buffer);
         CHECK(f.set_stream(buffer) == S_OK && f.set_indices(order) == S_OK);
         const HANDLE declaration = f.declare(0);
         if (kind == 6 || kind == 8) f.lock(other, 0, triangle, QueueFixture::Promise);
         if (kind == 8) CHECK(f.set_stream(last) == S_OK);
         f.finish();
         f.hold();
         f.then([&] {
            CHECK(f.queue->calls.on_worker() == worker);
            switch (kind) {
            case 0: CHECK(f.set_stream(other) == S_OK); break;
            case 1: CHECK(f.set_memory(outside.data()) == S_OK); break;
            case 2: CHECK(f.set_indices(nullptr, 0) == S_OK); break;
            case 3: CHECK(f.front.pfnSetIndicesUm(f.handle, 2, indices) == S_OK); break;
            case 4: CHECK(f.front.pfnSetVertexShaderDecl(f.handle, declaration) == S_OK); break;
            case 5: f.lock(other, 0, triangle, QueueFixture::Promise); break;
            case 6: f.unlock(other); break;
            case 7: f.destroy(other); break;
            case 8: f.destroy(last); break;
            }
         });
         CHECK(f.held.load() && f.queue->calls.open());
         if (worker) f.let_go();
         f.finish();
         CHECK(!f.queue->calls.open());
         if (kind == 8) CHECK(FAILED(f.draw(0))); // Nobody looks at what is gone.
         CHECK(f.set_stream(buffer) == S_OK);
         f.show(0, 1);
         CHECK(f.draws == 1 && f.queue->calls.idle());
      }
}

// Everything that can be bound, in any order: buffers of which the queue knows
// all, others in memory of the application, that memory itself, and nothing.
// Every draw finds what was bound when it was called, and waits if it can. No
// draw begins with the first vertex or index, so what is not there is no null.
void queued_bindings(bool granted, bool closed, uint32_t seed)
{
   QueueFixture f(granted);
   constexpr UINT triangle = QueueFixture::triangle;
   const auto pick = [&](uint32_t n) { seed = seed * 1103515245 + 12345; return (seed >> 16) % n; };
   if (closed) {
      f.finish();
      f.queue->calls.give_up();
   }

   enum class From { Nothing, Buffer, Foreign, Memory };
   struct Source {
      From from;
      UINT indexSize;              // Zero for vertices.
      Surface *buffer = nullptr;
      bool locked = false;
      UINT number = 0;             // What the vertices are,
      std::array<UINT, 3> order{}; // or the indices.
      alignas(4) std::array<BYTE, 2 * triangle> memory{};
   };
   std::array<Source, 7> meshes{{{From::Nothing, 0}, {From::Buffer, 0}, {From::Buffer, 0}, {From::Buffer, 0}, {From::Foreign, 0},
                                 {From::Memory, 0}, {From::Memory, 0}}};
   std::array<Source, 6> orders{{{From::Nothing, 2}, {From::Buffer, 2}, {From::Buffer, 4}, {From::Foreign, 2}, {From::Memory, 2},
                                 {From::Memory, 4}}};
   UINT number = 0, locks = 0;
   const auto write = [&](Source &source, BYTE *to, UINT base = 0) {
      const UINT half = source.indexSize ? 3 * source.indexSize : triangle;
      std::memset(to, 0xee, half);
      to += half;
      if (!source.indexSize) return f.put(to, source.number = ++number % 5000);
      const UINT first = pick(3);
      source.order = {first, (first + 1 + pick(2)) % 3, 0};
      source.order[2] = 3 - source.order[0] - source.order[1];
      for (UINT i = 0; i < 3; ++i) {
         const UINT value = base + source.order[i];
         std::memcpy(to + i * source.indexSize, &value, source.indexSize);
      }
   };
   const auto make = [&](Source &source) {
      const UINT bytes = 2 * (source.indexSize ? 3 * source.indexSize : triangle);
      if (source.from == From::Foreign) write(source, source.memory.data());
      if (source.from == From::Foreign) source.buffer = f.buffer(bytes, false, source.indexSize, false, source.memory.data());
      if (source.from != From::Buffer) return;
      source.buffer = f.buffer(bytes, true, source.indexSize);
      write(source, f.lock(source.buffer, 0, bytes, QueueFixture::Renew));
      f.unlock(source.buffer);
   };
   for (Source &source : meshes) make(source);
   for (Source &source : orders) make(source);

   Source *streams[2]{&meshes[0], &meshes[0]}, *indices = &orders[0];
   HANDLE declarations[2]{f.declare(0), f.declare(1)};
   CHECK(f.front.pfnSetVertexShaderDecl(f.handle, declarations[0]) == S_OK);
   UINT reads = 0;    // The stream of the last declaration,
   bool gone = false; // which may be there no more.
   UINT drawn = 0, failed = 0, waited = 0, here = 0;
   for (UINT i = 0; i < 12000; ++i) {
      if (!f.held.load() && !closed && !pick(4)) f.hold();
      switch (const UINT what = pick(20); what) {
      case 0: case 1: case 2: case 3: case 4: {
         const UINT stream = pick(2);
         Source &source = *(streams[stream] = &meshes[pick(UINT(meshes.size()))]);
         const bool memory = source.from == From::Memory || (source.from == From::Nothing && pick(2));
         CHECK((memory ? f.set_memory(source.from == From::Memory ? source.memory.data() : nullptr, 12, stream) :
                f.set_stream(source.buffer, 0, 12, stream)) == S_OK);
         break;
      }
      case 5: case 6: case 7: case 8: {
         Source &source = *(indices = &orders[pick(UINT(orders.size()))]);
         const bool memory = source.from == From::Memory || (source.from == From::Nothing && pick(2));
         CHECK((memory ? f.front.pfnSetIndicesUm(f.handle, source.indexSize, source.from == From::Memory ? source.memory.data() : nullptr) :
                f.set_indices(source.buffer, source.buffer ? source.indexSize : 0)) == S_OK);
         break;
      }
      case 9: case 10:
         reads = pick(2);
         gone = false;
         CHECK(f.front.pfnSetVertexShaderDecl(f.handle, declarations[reads]) == S_OK);
         break;
      case 11: { // Others, perhaps at the same addresses.
         for (const HANDLE one : declarations) CHECK(f.front.pfnDeleteVertexShaderDecl(f.handle, one) == S_OK);
         const UINT first = pick(2);
         declarations[first] = f.declare(first);
         declarations[1 - first] = f.declare(1 - first);
         gone = true;
         break;
      }
      case 12: case 13: {
         Source *const buffers[]{&meshes[1], &meshes[2], &meshes[3], &orders[1], &orders[2]};
         Source *one = buffers[pick(5)];
         if (locks && pick(4)) // Nearly always no more than one.
            for (Source *other : buffers) if (other->locked) one = other;
         Source &source = *one;
         if (source.locked) f.unlock(source.buffer);
         else f.lock(source.buffer, 0, 1, QueueFixture::Promise);
         source.locked = !source.locked;
         source.locked ? ++locks : --locks;
         break;
      }
      case 14: {
         Source &source = pick(2) ? meshes[1 + pick(4)] : orders[1 + pick(3)];
         f.destroy(source.buffer);
         locks -= source.locked;
         source.locked = false;
         for (Source *&stream : streams)
            if (stream == &source) stream = &meshes[0];
         if (indices == &source) indices = &orders[0];
         make(source);
         break;
      }
      default: {
         Source &mesh = *streams[reads], &order = *indices;
         const bool indexed = pick(2), own = indexed && !pick(3); // With indices of its own.
         if (mesh.from == From::Memory) write(mesh, mesh.memory.data());
         Source given{From::Memory, 2};
         const UINT base = reads ? 3 : 0; // What such a draw calls the base is for the first stream.
         write(given, given.memory.data(), base);
         if (order.from == From::Memory) write(order, order.memory.data());
         const auto fails = [](const Source &source) { return source.from == From::Nothing || source.locked; };
         const auto known = [](const Source &source) { return source.from == From::Nothing || (source.from == From::Buffer && !source.locked); };
         const bool fail = gone || fails(mesh) || (indexed && !own && fails(order));
         const bool copied = !reads && mesh.from == From::Memory && !locks && (!indexed || own || order.from == From::Memory);
         const bool waits = !closed && ((known(mesh) && !own && (!indexed || known(order))) || copied);
         const Corners c = QueueFixture::corners(mesh.number);
         const std::array<UINT, 3> last = !indexed ? std::array<UINT, 3>{0, 1, 2} : own ? given.order : order.order;
         f.then([&f, c, last] {
            f.expected.clear();
            for (const UINT corner : last) f.expected.insert(f.expected.end(), &c[3 * corner], &c[3 * corner] + 3);
         });
         const bool held = f.held.load();
         f.vertices = 3; // From the base on.
         const D3DDDIARG_DRAWINDEXEDPRIMITIVE2 args{D3DPT_TRIANGLELIST, reads ? 0 : INT(triangle), base, 3, 6, 1};
         const HRESULT hr = own ? f.front.pfnDrawIndexedPrimitive2(f.handle, &args, 2, given.memory.data(), nullptr) :
                            indexed ? f.draw_indexed(3, 3) : f.draw(1);
         CHECK((hr == S_OK) == (waits || !fail) && (!held || f.held.load() == waits));
         drawn += !fail;
         failed += fail;
         waited += held && waits;
         here += !waits;
         // It may have been changed since.
         if (mesh.from == From::Memory) mesh.memory.fill(0xee);
         if (order.from == From::Memory) order.memory.fill(0xee);
         if (fail || !pick(8)) CHECK((f.failure() == S_OK) == (!fail || !waits) && f.failure() == S_OK);
         break;
      }
      }
   }
   f.finish();
   CHECK(f.draws == drawn && drawn > 500 && failed > 500 && here > 500 && (closed || waited > 300));
}

// The runtime can retire the next declaration in the callback that
// returns the turn. A failed bind must keep the previous stream selection.
void queued_decl_at_return(bool granted)
{
   QueueFixture f(granted);
   const HANDLE other = f.declare(1);
   const auto corners = QueueFixture::corners(5);
   auto *external = f.buffer(QueueFixture::triangle, false, 0, false, corners.data());
   CHECK(f.set_stream(external) == S_OK);
   f.finish();
   f.hold();
   f.queue->calls.open(false);
   unsigned visits = 0;
   f.returning = [&] {
      ++visits;
      CHECK(f.front.pfnDeleteVertexShaderDecl(f.handle, other) == S_OK);
   };
   CHECK(f.front.pfnSetVertexShaderDecl(f.handle, other) == E_INVALIDARG);
   f.returning = nullptr;
   CHECK(visits == 1 && f.queue->calls.idle());
   f.queue->calls.open(true);
   // Stream zero belongs to the caller. The earlier declaration still
   // refers to it, so this draw must finish on the calling thread.
   f.hold();
   f.show(0, 5);
   CHECK(!f.held.load() && f.draws == 1);
   f.finish();
}

// The same from the inside of an earlier call, while the one which binds the
// declaration waits already. To the runtime it was bound when it went.
void queued_decl_in_between(bool granted)
{
   const auto corners = QueueFixture::corners(5);
   for (const bool worker : {true, false}) {
      QueueFixture f(granted);
      const HANDLE other = f.declare(1);
      auto *external = f.buffer(QueueFixture::triangle, false, 0, false, corners.data());
      CHECK(f.set_stream(external) == S_OK);
      for (const HANDLE one : {other, f.declaration}) CHECK(f.front.pfnSetVertexShaderDecl(f.handle, one) == S_OK);
      f.finish();
      f.hold();
      f.then([&] { CHECK(f.queue->calls.on_worker() == worker && f.front.pfnDeleteVertexShaderDecl(f.handle, other) == S_OK); });
      CHECK(f.front.pfnSetVertexShaderDecl(f.handle, other) == S_OK && f.held.load());
      if (worker) f.let_go();
      f.finish();
      // So none is, as if it had been bound without a queue.
      CHECK(!f.queue->calls.open() && f.draw(0) == D3DERR_INVALIDCALL && !f.draws);
      CHECK(f.front.pfnSetVertexShaderDecl(f.handle, f.declaration) == S_OK);
      f.show(0, 5);
      CHECK(f.queue->calls.idle() && f.draws == 1);
   }
}

// Queries of which there is only the state.
void stand_in_queries(D3D10DDI_DEVICEFUNCS &graphics)
{
   graphics.pfnCreateQuery = [](D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATEQUERY *, D3D10DDI_HQUERY query, D3D10DDI_HRTQUERY) APIENTRY {
      new (query.pDrvPrivate) Query{D(h)};
   };
   graphics.pfnDestroyQuery = [](D3D10DDI_HDEVICE, D3D10DDI_HQUERY query) APIENTRY { static_cast<Query *>(query.pDrvPrivate)->~Query(); };
   graphics.pfnQueryBegin = [](D3D10DDI_HDEVICE, D3D10DDI_HQUERY query) APIENTRY {
      static_cast<Query *>(query.pDrvPrivate)->state = QueryState::Active;
   };
   graphics.pfnQueryEnd = [](D3D10DDI_HDEVICE, D3D10DDI_HQUERY query) APIENTRY {
      static_cast<Query *>(query.pDrvPrivate)->state = QueryState::Ended;
   };
}
HANDLE make_query(QueueFixture &f)
{
   D3DDDIARG_CREATEQUERY args{D3DDDIQUERYTYPE_OCCLUSION, nullptr};
   CHECK(f.front.pfnCreateQuery(f.handle, &args) == S_OK && args.hQuery);
   return args.hQuery;
}
void drop_query(QueueFixture &f, HANDLE query) { CHECK(f.front.pfnDestroyQuery(f.handle, query) == S_OK); }

// For functions of the driver in which the runtime comes back, once.
std::function<void()> visitBefore, visitAfter;
template<auto member> struct Visited;
template<typename Result, typename... Args, Result (APIENTRY *D3DDDI_DEVICEFUNCS::*member)(HANDLE, Args...)>
struct Visited<member> {
   static inline Result (APIENTRY *driver)(HANDLE, Args...);
   static Result APIENTRY call(HANDLE h, Args... args)
   {
      if (visitBefore) std::exchange(visitBefore, nullptr)();
      const Result result = driver(h, args...);
      if (visitAfter) std::exchange(visitAfter, nullptr)();
      return result;
   }
   static void install(D3DDDI_DEVICEFUNCS &table)
   {
      driver = table.*member;
      table.*member = call;
   }
};
// The number of allocations, as soon as no worker of an earlier fixture is about
// to leave any more, and the same again when a fixture and all that came into
// being with it are gone.
long allocations_before()
{
   long allocations = program_live_allocations();
   for (UINT same = 0; same < 20; ++same) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      if (program_live_allocations() == allocations) continue;
      allocations = program_live_allocations();
      same = 0;
   }
   return allocations;
}
void nothing_left(long allocations)
{
   for (UINT polls = 0; program_live_allocations() != allocations && polls < 5000; ++polls)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
   CHECK(program_live_allocations() == allocations);
}

// The runtime destroys what a call is about while that is on its way: as soon
// as it hears that the worker begins or is through, from the inside of an
// earlier call, whoever makes that, or from the inside of this one. The driver
// refuses it then. Nobody looks at what is gone, nothing stays behind, and what
// is kept track of here is as it has to be. Nor does the call take another one
// for it which the runtime makes instead, where an allocator may put that to the
// same place.
void queued_vanishing(bool granted)
{
   constexpr UINT triangle = QueueFixture::triangle;
   enum : UINT { Promised, Renewed, Order, Stream, Declare, Issue, Waiting, records, // These are written down.
                 Plain = records, Locked, Ask, Destroy, DropQuery, DropDeclaration, kinds };
   enum : UINT { Begins, Restarts, Earlier, Behind, inRecord, // While there is no room for it, or
                 Closed = inRecord, EarlierClosed, BehindClosed, Before, After, occasions }; // on the way to the driver.
   const Corners memory = QueueFixture::corners(7);
   const long allocations = allocations_before();
   for (UINT all = 0; all < 2 * occasions * kinds; ++all) {
      const UINT occasion = all / 2 / kinds, kind = all / 2 % kinds;
      const bool replaced = all & 1;
      // To ask has the worker begin, too, if the end of the query waits.
      const bool begins = occasion == Begins && kind == Ask;
      if ((occasion < inRecord && kind >= records && !begins) || (occasion == After && kind >= Destroy)) continue;
      const bool query = kind == Issue || kind == Ask || kind == DropQuery, declaration = kind == Declare || kind == DropDeclaration;
      {
         QueueFixture f(granted);
         CallQueue &calls = f.queue->calls;
         stand_in_queries(f.legacy.graphics);
         auto *const buffer = kind == Order ? f.buffer(6, true, 2) : f.buffer(triangle);
         const HANDLE asked = make_query(f), declared = f.declare(1);
         const size_t declaredBytes = program_block_bytes(declared);
         HANDLE next = nullptr; // Another one like that.
         // What is bound until then is in memory of the application.
         Corners outside = QueueFixture::corners(5);
         std::array<uint16_t, 3> order{0, 1, 2};
         auto *const vertices = f.buffer(triangle, kind == Order, 0, false, kind == Order ? nullptr : outside.data());
         if (kind == Order) {
            f.put(f.lock(vertices, 0, triangle, QueueFixture::Renew), 5);
            f.unlock(vertices);
         }
         CHECK(f.set_stream(vertices) == S_OK && f.set_indices(f.buffer(6, false, 2, false, order.data())) == S_OK);
         if (kind == Waiting || kind == Locked) {
            f.lock(buffer, 0, triangle, kind == Waiting ? QueueFixture::Promise : QueueFixture::Plain);
            CHECK(buffer->queued.waiting == (kind == Waiting));
         }
         f.finish();
         UINT visits = 0;
         const auto vanish = [&] {
            ++visits;
            if (replaced && !query && !declaration) {
               next = f.replace(buffer);
               return;
            }
            if (replaced) program_hand_on(query ? asked : declared, query ? sizeof(LegacyQuery) : declaredBytes);
            if (query) drop_query(f, asked);
            else if (declaration) CHECK(f.front.pfnDeleteVertexShaderDecl(f.handle, declared) == S_OK);
            else f.destroy(buffer);
            if (replaced) next = query ? make_query(f) : f.declare(1);
            program_hand_on(nullptr, 0);
         };
         // One call waits, and there is no room for the next one.
         calls.batchBytes = calls.wakeBytes = 1;
         std::atomic<bool> inside{false};
         switch (occasion) {
         case Begins: {
            D3DDDIARG_ISSUEQUERY args{asked, {}};
            args.Flags.End = 1;
            f.beginning = vanish;
            if (begins) CHECK(f.front.pfnIssueQuery(f.handle, &args) == S_OK && !calls.idle());
            else f.expect(1);
            break;
         }
         case Restarts: case Closed: f.expect(1); CHECK(calls.push()); f.returning = vanish; break;
         case Earlier: case EarlierClosed: f.then(vanish); break;
         case Behind: case BehindClosed:
            f.then([&] {
               CHECK(calls.on_worker());
               inside = true;
               CallQueueTest::wait_until([&] { return CallQueueTest::wanted(calls); });
               vanish();
            });
            CHECK(calls.push());
            CallQueueTest::wait_until([&] { return inside.load(); });
            break;
         case Before: visitBefore = vanish; break;
         case After: visitAfter = vanish; break;
         }
         if (occasion != Begins) calls.restartBytes = 1;
         if (occasion >= inRecord) calls.open(false);
         auto &direct = f.queue->direct;
         HRESULT hr = S_OK;
         switch (kind) {
         case Promised: case Renewed: case Plain: {
            Visited<&D3DDDI_DEVICEFUNCS::pfnLock>::install(direct);
            D3DDDIARG_LOCK args{};
            args.hResource = buffer;
            args.Flags.NoOverwrite = kind == Promised;
            args.Flags.Discard = kind == Renewed;
            hr = f.front.pfnLock(f.handle, &args);
            break;
         }
         case Waiting: case Locked:
            Visited<&D3DDDI_DEVICEFUNCS::pfnUnlock>::install(direct);
            hr = f.try_unlock(buffer);
            break;
         case Stream:
            Visited<&D3DDDI_DEVICEFUNCS::pfnSetStreamSource>::install(direct);
            hr = f.set_stream(buffer);
            break;
         case Order:
            Visited<&D3DDDI_DEVICEFUNCS::pfnSetIndices>::install(direct);
            hr = f.set_indices(buffer);
            break;
         case Declare:
            Visited<&D3DDDI_DEVICEFUNCS::pfnSetVertexShaderDecl>::install(direct);
            hr = f.front.pfnSetVertexShaderDecl(f.handle, declared);
            break;
         case Issue: {
            Visited<&D3DDDI_DEVICEFUNCS::pfnIssueQuery>::install(direct);
            D3DDDIARG_ISSUEQUERY args{asked, {}};
            args.Flags.End = 1;
            hr = f.front.pfnIssueQuery(f.handle, &args);
            break;
         }
         case Ask: {
            Visited<&D3DDDI_DEVICEFUNCS::pfnGetQueryData>::install(direct);
            DWORD pixels = 0;
            const D3DDDIARG_GETQUERYDATA args{asked, &pixels};
            hr = f.front.pfnGetQueryData(f.handle, &args);
            break;
         }
         case Destroy:
            Visited<&D3DDDI_DEVICEFUNCS::pfnDestroyResource>::install(direct);
            hr = f.front.pfnDestroyResource(f.handle, buffer);
            break;
         case DropQuery:
            Visited<&D3DDDI_DEVICEFUNCS::pfnDestroyQuery>::install(direct);
            hr = f.front.pfnDestroyQuery(f.handle, asked);
            break;
         case DropDeclaration:
            Visited<&D3DDDI_DEVICEFUNCS::pfnDeleteVertexShaderDecl>::install(direct);
            hr = f.front.pfnDeleteVertexShaderDecl(f.handle, declared);
            break;
         }
         CHECK(visits == 1 && hr == (occasion == After ? S_OK : E_INVALIDARG) && calls.idle());
         if (replaced && query) CHECK(static_cast<LegacyQuery *>(next)->common()->state == QueryState::Idle);
         f.beginning = f.returning = nullptr;
         calls.batchBytes = 1u << 20; // From here on the worker hears of nothing.
         calls.wakeBytes = calls.restartBytes = 1u << 30;
         calls.open(true);
         // No call waits any more if one which had waited has brought that about.
         const bool late = occasion == Earlier || occasion == Behind || occasion == EarlierClosed || occasion == BehindClosed;
         CHECK(calls.open() == !late);
         // What the driver has refused leaves what was bound before, and the
         // next draw reads that before it returns. What it had bound and lost
         // is nothing.
         const bool nothing = occasion == After && (kind == Order || kind == Stream || kind == Declare);
         f.expect(5);
         const HRESULT drawn = kind == Order ? f.draw_indexed(0) : f.draw(0);
         CHECK(nothing || (drawn == S_OK && calls.idle()));
         outside.fill(0);
         order.fill(0);
         f.finish();
         CHECK(f.draws == !nothing && nothing == (FAILED(drawn) || FAILED(f.failure())));
         // Nothing counts as locked: a draw takes along what it reads.
         CHECK(f.front.pfnSetVertexShaderDecl(f.handle, f.declaration) == S_OK && f.set_memory(memory.data()) == S_OK);
         f.show(0, 7);
         CHECK(calls.idle() == late);
         f.finish();
         CHECK(f.draws == 1u + !nothing);
         // The next one is as it was made, and can be used.
         if (replaced && query) {
            D3DDDIARG_ISSUEQUERY args{next, {}};
            args.Flags.Begin = 1;
            CHECK(f.front.pfnIssueQuery(f.handle, &args) == S_OK);
            f.finish();
            CHECK(static_cast<LegacyQuery *>(next)->common()->state == QueryState::Active);
         } else if (replaced && declaration) {
            CHECK(f.front.pfnSetVertexShaderDecl(f.handle, next) == S_OK && f.set_memory(memory.data(), 12, 1) == S_OK);
            f.show(0, 7);
         } else if (replaced) {
            auto *const made = static_cast<Surface *>(next);
            const auto &known = made->queued;
            CHECK(find_surface(&f.legacy, next) == made && !made->locked && !made->furtherLocks && !known.locks && !known.waiting);
            CHECK(!known.stores && known.newest == made->bufferData());
            for (UINT i = 0; i < made->width; ++i) CHECK(!made->bufferData()[i]);
            CHECK(f.try_unlock(made) == E_INVALIDARG);
            BYTE *const at = f.lock(made, 0, made->width, QueueFixture::Renew);
            if (kind == Order) std::memcpy(at, std::array<uint16_t, 3>{0, 1, 2}.data(), 6);
            else f.put(at, 9);
            f.unlock(made);
            CHECK((kind == Order ? f.set_indices(made) : f.set_stream(made)) == S_OK);
            f.expect(kind == Order ? 7 : 9);
            CHECK((kind == Order ? f.draw_indexed(0) : f.draw(0)) == S_OK);
         }
         f.finish();
         CHECK(f.draws == 1u + !nothing + (replaced && !query));
         if (!query) drop_query(f, asked);
         else if (replaced) drop_query(f, next);
      }
      nothing_left(allocations);
   }
}

// A lock which waits has other memory for its buffer, and a call before it
// destroys that, or even puts another one into its place.
void queued_orphans(bool granted)
{
   constexpr UINT triangle = QueueFixture::triangle;
   const long allocations = allocations_before();
   for (UINT all = 0; all < 4; ++all) {
      const bool worker = all & 1, replaced = all & 2;
      {
         QueueFixture f(granted);
         auto *const buffer = f.buffer(triangle), *const other = f.buffer(triangle);
         Surface *next = nullptr;
         f.hold();
         f.then([&] {
            CHECK(f.queue->calls.on_worker() == worker);
            if (replaced) next = f.replace(buffer);
            else f.destroy(buffer);
         });
         // Locked and unlocked again and again, each time with memory of its own.
         for (UINT i = 0; i < 3; ++i) {
            f.put(f.lock(buffer, 0, triangle, QueueFixture::Renew), 1 + i);
            f.unlock(buffer);
         }
         CHECK(f.held.load() && buffer->queued.stores == 3);
         if (worker) f.let_go();
         f.finish();
         CHECK(!f.queue->calls.open());
         if (next) {
            CHECK(!next->locked && !next->queued.stores && next->queued.newest == next->bufferData());
            for (UINT i = 0; i < triangle; ++i) CHECK(!next->bufferData()[i]);
         }
         f.put(f.lock(other, 0, triangle, QueueFixture::Renew), 9);
         f.unlock(other);
         CHECK(f.set_stream(other) == S_OK);
         f.show(0, 9);
         CHECK(f.draws == 1);
      }
      nothing_left(allocations);
   }
}

// A call before them destroys a buffer while its locks and their ends wait, and
// makes another one. They are not for that one: it does not get locked, and if
// it has a lock of its own that goes on.
void queued_successors(bool granted)
{
   constexpr UINT triangle = QueueFixture::triangle;
   enum : UINT { Promised, Renewed, Pairs, End, kinds }; // What waits.
   const long allocations = allocations_before();
   for (UINT all = 0; all < 4 * kinds; ++all) {
      const bool worker = all & 1, locked = all & 2;
      const UINT kind = all / 4;
      {
         QueueFixture f(granted);
         auto *const buffer = f.buffer(triangle);
         f.put(f.lock(buffer, 0, triangle, QueueFixture::Promise), 1); // From here on it is known.
         if (kind != End) f.unlock(buffer);
         f.finish();
         Surface *next = nullptr;
         BYTE *own = nullptr;
         f.hold();
         f.then([&] {
            CHECK(f.queue->calls.on_worker() == worker);
            next = f.replace(buffer);
            if (locked) own = f.lock(next, 0, triangle, QueueFixture::Plain);
         });
         switch (kind) {
         case Promised: f.lock(buffer, 0, triangle, QueueFixture::Promise); break;
         case Renewed: f.lock(buffer, 0, triangle, QueueFixture::Renew); break;
         case Pairs:
            for (const auto how : {QueueFixture::Promise, QueueFixture::Renew, QueueFixture::Promise}) {
               f.put(f.lock(buffer, 0, triangle, how), 2);
               f.unlock(buffer);
            }
            break;
         case End: f.unlock(buffer); break;
         }
         CHECK(f.held.load());
         if (worker) f.let_go();
         f.finish();
         CHECK(!f.queue->calls.open());
         CHECK(next->locked == locked && !next->furtherLocks && next->queued.locks == UINT(locked) && !next->queued.waiting);
         // Nor does it get their memory.
         CHECK(!next->queued.stores && next->queued.newest == next->bufferData());
         for (UINT i = 0; i < triangle; ++i) CHECK(!next->bufferData()[i]);
         if (!locked) {
            CHECK(f.try_unlock(next) == E_INVALIDARG);
            own = f.lock(next, 0, triangle, QueueFixture::Promise);
         }
         f.put(own, 5);
         f.unlock(next);
         CHECK(!next->locked && !next->queued.locks && f.set_stream(next) == S_OK);
         f.show(0, 5);
         CHECK(f.draws == 1);
      }
      nothing_left(allocations);
   }
}

// The same with fills and copies of a surface, and with the end of a query. Nor
// are they for the next one if that is made while they are on their way.
void queued_strangers(bool granted)
{
   enum : UINT { Fill, From, To, Issue, kinds };
   enum : UINT { Worker, Finish, Begins, Returns, places }; // The first two are in calls before this one.
   for (UINT all = 0; all < places * kinds; ++all) {
      const UINT place = all % places, kind = all / places;
      const bool waits = place < Begins;
      QueueFixture f(granted);
      stand_in_queries(f.legacy.graphics);
      static UINT copies;
      copies = 0;
      f.queue->direct.pfnColorFill = [](HANDLE h, const D3DDDIARG_COLORFILL *args) APIENTRY -> HRESULT {
         copies += find_surface(static_cast<LegacyDevice *>(h), args->hResource) != nullptr;
         return find_surface(static_cast<LegacyDevice *>(h), args->hResource) ? S_OK : E_INVALIDARG;
      };
      f.queue->direct.pfnBlt = [](HANDLE h, const D3DDDIARG_BLT *args) APIENTRY -> HRESULT {
         auto *const dev = static_cast<LegacyDevice *>(h);
         const bool there = find_surface(dev, args->hSrcResource) && find_surface(dev, args->hDstResource);
         copies += there;
         return there ? S_OK : E_INVALIDARG;
      };
      Surface *const other = f.surface(true, false);
      const HANDLE one = kind == Issue ? make_query(f) : f.surface(true, false);
      const auto call = [&](HANDLE object, bool begin = false) {
         const RECT all{0, 0, LONG(QueueFixture::size), LONG(QueueFixture::size)};
         D3DDDIARG_COLORFILL fill{};
         D3DDDIARG_BLT copy{};
         D3DDDIARG_ISSUEQUERY issue{object, {}};
         fill.hResource = object;
         copy.hSrcResource = kind == From ? object : other;
         copy.hDstResource = kind == From ? other : object;
         fill.DstRect = copy.SrcRect = copy.DstRect = all;
         issue.Flags.Begin = begin;
         issue.Flags.End = !begin;
         return kind == Fill ? f.front.pfnColorFill(f.handle, &fill) : kind == Issue ? f.front.pfnIssueQuery(f.handle, &issue) :
            f.front.pfnBlt(f.handle, &copy);
      };
      const auto active = [](HANDLE query) { return static_cast<LegacyQuery *>(query)->common()->state == QueryState::Active; };
      // As long as nothing comes in between they are made.
      f.finish();
      f.hold();
      CHECK(call(one, true) == S_OK && f.held.load());
      f.finish();
      CHECK(kind == Issue ? active(one) : copies == 1);
      HANDLE next = nullptr;
      const auto visit = [&] {
         CHECK(f.queue->calls.on_worker() == (place == Worker) && !next);
         if (kind != Issue) {
            next = f.replace(static_cast<Surface *>(one));
            return;
         }
         program_hand_on(one, sizeof(LegacyQuery));
         drop_query(f, one);
         next = make_query(f);
         program_hand_on(nullptr, 0);
         CHECK(call(next, true) == S_OK);
      };
      CallQueue &calls = f.queue->calls;
      const uint32_t sizes[]{calls.batchBytes, calls.wakeBytes, calls.restartBytes};
      if (waits) {
         f.hold();
         f.then(visit);
      } else {
         // One call waits, and there is no room for the next one.
         calls.batchBytes = calls.wakeBytes = 1;
         f.expect(1);
         if (place == Returns) {
            CHECK(calls.push());
            calls.restartBytes = 1;
         }
         (place == Begins ? f.beginning : f.returning) = visit;
      }
      CHECK(call(one) == (waits ? S_OK : E_INVALIDARG) && waits == !next);
      CHECK(!waits || f.held.load());
      f.beginning = f.returning = nullptr;
      calls.batchBytes = sizes[0];
      calls.wakeBytes = sizes[1];
      calls.restartBytes = sizes[2];
      if (place == Worker) f.let_go();
      f.finish();
      CHECK(calls.open() == !waits);
      if (kind == Issue) {
         CHECK(active(next) && f.failure() == S_OK);
      } else {
         // It fails as it would if it had not waited.
         CHECK(copies == 1 && f.failure() == (waits ? E_INVALIDARG : S_OK) && f.failure() == S_OK);
      }
      CHECK(call(next) == S_OK);
      f.finish();
      CHECK(kind == Issue ? !active(next) : copies == 2);
      if (kind == Issue) drop_query(f, next);
   }
}

// What goes from the inside of another call keeps its address, which that one and
// those which wait know it by. Otherwise the next object that is made may have
// it. Once nothing is on its way any more the memory is free.
void queued_addresses(bool granted)
{
   enum : UINT { Buffer, Texture, Declaration, VertexShader, PixelShader, Question, kinds };
   enum : UINT { Worker, Finish, Begins, Returns, Inside, Nobody, from }; // The first two are calls which have waited.
   const long allocations = allocations_before();
   for (UINT all = 0; all < from * kinds; ++all) {
      const UINT kind = all / from, who = all % from;
      {
         QueueFixture f(granted);
         stand_in_queries(f.legacy.graphics);
         const auto make = [&]() -> HANDLE {
            const UINT vs[]{0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000, 0x02000001, 0xc00f0000, 0x90e40000, 0xffff};
            const UINT ps[]{0xffff0200, 0x02000001, 0x800f0800, 0xa0e40000, 0xffff};
            D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs), nullptr};
            D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps), nullptr};
            switch (kind) {
            case Buffer: return f.buffer(QueueFixture::triangle);
            case Texture: return f.surface(true, false);
            case Declaration: return f.declare(1);
            case VertexShader: CHECK(f.front.pfnCreateVertexShaderFunc(f.handle, &v, vs) == S_OK); return v.ShaderHandle;
            case PixelShader: CHECK(f.front.pfnCreatePixelShader(f.handle, &p, ps) == S_OK); return p.ShaderHandle;
            default: return make_query(f);
            }
         };
         // Another one, and whether it has the same address.
         const auto replace = [&](HANDLE &one, size_t bytes) {
            const HANDLE former = one;
            program_hand_on(one, bytes);
            switch (kind) {
            case Buffer: case Texture: f.destroy(static_cast<Surface *>(one)); break;
            case Declaration: CHECK(f.front.pfnDeleteVertexShaderDecl(f.handle, one) == S_OK); break;
            case VertexShader: CHECK(f.front.pfnDeleteVertexShaderFunc(f.handle, one) == S_OK); break;
            case PixelShader: CHECK(f.front.pfnDeletePixelShader(f.handle, one) == S_OK); break;
            default: drop_query(f, one); break;
            }
            one = make();
            program_hand_on(nullptr, 0);
            return one == former;
         };
         HANDLE one = make();
         const size_t bytes = program_block_bytes(one);
         CHECK(bytes);
         bool same = false;
         UINT visits = 0;
         f.finish();
         const auto kept = [&] {
            UINT count = 0;
            for (const auto *block = f.legacy.addresses.first; block; block = block->next) ++count;
            return count;
         };
         CHECK(!kept());
         const auto visit = [&] {
            ++visits;
            CHECK(f.queue->calls.on_worker() == (who == Worker));
            same = replace(one, bytes) || replace(one, bytes);
            CHECK(kept() == 2);
         };
         switch (who) {
         case Worker: case Finish:
            f.hold();
            f.then(visit);
            if (who == Worker) f.let_go();
            break;
         case Begins: {
            // One call waits, and there is no room for the next one.
            f.queue->calls.batchBytes = f.queue->calls.wakeBytes = 1;
            f.expect(1);
            f.beginning = visit;
            const D3DDDIARG_RENDERSTATE state{D3DDDIRENDERSTATETYPE(D3DRS_CULLMODE), D3DCULL_NONE};
            CHECK(f.front.pfnSetRenderState(f.handle, &state) == S_OK && !kept());
            break;
         }
         case Returns:
            f.hold();
            f.returning = visit;
            break;
         case Inside: f.during = visit; break;
         }
         f.finish();
         f.beginning = f.returning = f.during = nullptr;
         CHECK(visits == (who != Nobody) && !same && f.queue->calls.open() == (who > Finish));
         // That call is over, nothing waits: the memory is free.
         CHECK(!kept() && replace(one, bytes) && !kept());
         if (kind == Question) drop_query(f, one);
      }
      nothing_left(allocations);
   }
}

// The application may ask for a query while the worker still makes the calls in
// front of its end, and hears at once that there is no result yet. Something has
// gone from the inside of one of those, and others behind it still name that.
void queued_question(bool granted)
{
   const long allocations = allocations_before();
   {
      QueueFixture f(granted);
      stand_in_queries(f.legacy.graphics);
      const HANDLE asked = make_query(f);
      Surface *const buffer = f.buffer(QueueFixture::triangle);
      f.finish();
      const auto &calls = f.queue->calls;
      std::atomic<UINT> stage{0};
      f.hold();
      f.then([&] {
         CHECK(calls.on_worker());
         f.destroy(buffer);
         stage = 1;
         CallQueueTest::wait_until([&] { return stage.load() == 2; });
      });
      D3DDDIARG_ISSUEQUERY end{asked, {}};
      end.Flags.End = 1;
      CHECK(f.set_stream(buffer) == S_OK && f.front.pfnIssueQuery(f.handle, &end) == S_OK);
      f.released = true;
      CHECK(f.queue->calls.push());
      CallQueueTest::wait_until([&] { return stage.load() == 1; });
      DWORD pixels = 0;
      const D3DDDIARG_GETQUERYDATA question{asked, &pixels};
      CHECK(f.front.pfnGetQueryData(f.handle, &question) == S_FALSE && !calls.idle() && !calls.open());
      CHECK(f.legacy.addresses.has(buffer));
      stage = 2;
      f.finish();
      CHECK(!f.legacy.addresses.first && !f.legacy.vertexStreams[0]);
      drop_query(f, asked);
   }
   nothing_left(allocations);
}

// The last call of all is that for the device. The runtime may come back while
// it empties the queue, and one more object goes. The device keeps the address,
// and frees it when it goes itself. Nobody looks there any more after that.
void queued_last_address(bool granted)
{
   enum : UINT { Worker, Finish, Returns, places };
   const long allocations = allocations_before();
   for (UINT place = 0; place < places; ++place) {
      {
         QueueFixture f(granted);
         Surface *const buffer = f.buffer(QueueFixture::triangle);
         f.finish();
         UINT visits = 0;
         const auto visit = [&] {
            CHECK(f.queue->calls.on_worker() == (place == Worker));
            f.destroy(buffer);
            CHECK(f.legacy.addresses.has(buffer));
            ++visits;
         };
         f.hold();
         if (place == Returns) f.returning = visit;
         else f.then(visit);
         if (place == Worker) f.let_go();
         f.end();
         CHECK(visits == 1 && f.last && f.legacy.addresses.has(buffer));
      }
      nothing_left(allocations);
   }
}

// A texture or a shader goes, or another one comes after it, before the call
// which binds it is made. Then none is bound, as if it had not waited. One which
// the driver refuses for another reason leaves what was there, also if something
// else has gone: a shader of the other stage, or what there has never been.
void queued_unbound(bool granted)
{
   enum : UINT { Texture, VertexShader, PixelShader, Refused, NoVertexShader, NoPixelShader, NoTexture, Nothing, kinds };
   for (UINT all = 0; all < 4 * kinds; ++all) {
      const bool worker = all & 1, replaced = all & 2;
      const UINT kind = all / 4, stage = D3DVERTEXTEXTURESAMPLER0;
      const bool refused = kind >= Refused;
      UINT unknown[64]{};
      QueueFixture f(granted);
      const auto shader = [&](bool vertex) -> HANDLE {
         const UINT vs[]{0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000, 0x02000001, 0xc00f0000, 0x90e40000, 0xffff};
         const UINT ps[]{0xffff0200, 0x02000001, 0x800f0800, 0xa0e40000, 0xffff};
         D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs), nullptr};
         D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps), nullptr};
         CHECK((vertex ? f.front.pfnCreateVertexShaderFunc(f.handle, &v, vs) : f.front.pfnCreatePixelShader(f.handle, &p, ps)) == S_OK);
         return vertex ? v.ShaderHandle : p.ShaderHandle;
      };
      const auto make = [&]() -> HANDLE {
         switch (kind) {
         case Texture: case Refused: return f.surface(false, kind == Refused);
         case VertexShader: case NoPixelShader: return shader(true);
         case PixelShader: case NoVertexShader: case NoTexture: return shader(false);
         default: return &unknown;
         }
      };
      const auto bind = [&](HANDLE object) {
         switch (kind) {
         case VertexShader: case NoVertexShader: return f.front.pfnSetVertexShaderFunc(f.handle, object);
         case Nothing: if (worker) return f.front.pfnSetVertexShaderFunc(f.handle, object); [[fallthrough]];
         case PixelShader: case NoPixelShader: return f.front.pfnSetPixelShader(f.handle, object);
         default: return f.front.pfnSetTexture(f.handle, stage, object);
         }
      };
      Surface *const former = f.surface(false, false);
      const HANDLE one = make();
      const size_t bytes = program_block_bytes(one);
      CHECK((bytes || kind == Nothing) && f.front.pfnSetTexture(f.handle, stage, former) == S_OK);
      f.finish();
      const auto &bound = f.legacy.sampled[legacy_sampler_index(stage)];
      CHECK(bound == former && programmable_shader_mask(&f.legacy) == 3);
      f.hold();
      f.then([&] {
         CHECK(f.queue->calls.on_worker() == worker);
         if (refused) {
            f.destroy(f.surface(false, false)); // After that the others look closer, too.
            return;
         }
         program_hand_on(one, bytes);
         if (kind == Texture) f.destroy(static_cast<Surface *>(one));
         else CHECK((kind == VertexShader ? f.front.pfnDeleteVertexShaderFunc(f.handle, one) : f.front.pfnDeletePixelShader(f.handle, one)) == S_OK);
         if (replaced) make();
         program_hand_on(nullptr, 0);
      });
      CHECK(bind(one) == S_OK && f.held.load());
      if (worker) f.let_go();
      f.finish();
      CHECK(!f.queue->calls.open() && f.failure() == S_OK);
      CHECK(bound == (kind == Texture ? nullptr : former));
      CHECK(programmable_shader_mask(&f.legacy) == (kind == VertexShader ? 2u : kind == PixelShader ? 1u : 3u));
   }

   // The driver may also refuse a buffer or a declaration which is there, if it
   // has no memory for example. The draws behind it have the former one.
   enum : UINT { Stream, Order, Declare, bindings };
   static HANDLE poor;
   static UINT refusals;
   static D3DDDI_DEVICEFUNCS driver;
   for (UINT all = 0; all < 2 * bindings; ++all) {
      const bool worker = all & 1;
      const UINT kind = all / 2;
      QueueFixture f(granted);
      auto *const own = f.buffer(QueueFixture::triangle), *const order = f.buffer(6, true, 2);
      f.put(f.lock(own, 0, QueueFixture::triangle, QueueFixture::Renew), 1);
      f.unlock(own);
      std::memcpy(f.lock(order, 0, 6, QueueFixture::Renew), std::array<uint16_t, 3>{0, 1, 2}.data(), 6);
      f.unlock(order);
      CHECK(f.set_stream(own) == S_OK && f.set_indices(order) == S_OK);
      const HANDLE one = kind == Stream ? f.buffer(QueueFixture::triangle) : kind == Order ? f.buffer(6, true, 2) : f.declare(1);
      f.finish();
      poor = one;
      refusals = 0;
      auto &direct = f.queue->direct;
      driver = direct;
      direct.pfnSetStreamSource = [](HANDLE h, const D3DDDIARG_SETSTREAMSOURCE *args) APIENTRY -> HRESULT {
         return args->hVertexBuffer == poor ? ++refusals, E_OUTOFMEMORY : driver.pfnSetStreamSource(h, args);
      };
      direct.pfnSetIndices = [](HANDLE h, const D3DDDIARG_SETINDICES *args) APIENTRY -> HRESULT {
         return args->hIndexBuffer == poor ? ++refusals, E_OUTOFMEMORY : driver.pfnSetIndices(h, args);
      };
      direct.pfnSetVertexShaderDecl = [](HANDLE h, HANDLE declaration) APIENTRY -> HRESULT {
         return declaration == poor ? ++refusals, E_OUTOFMEMORY : driver.pfnSetVertexShaderDecl(h, declaration);
      };
      f.hold();
      f.then([&] {
         CHECK(f.queue->calls.on_worker() == worker);
         f.destroy(f.surface(false, false));
      });
      CHECK((kind == Stream ? f.set_stream(one) : kind == Order ? f.set_indices(one) : f.front.pfnSetVertexShaderDecl(f.handle, one)) == S_OK);
      f.expect(1);
      CHECK((kind == Order ? f.draw_indexed(0) : f.draw(0)) == S_OK && f.held.load());
      if (worker) f.let_go();
      f.finish();
      CHECK(!f.queue->calls.open() && f.failure() == S_OK && refusals == 1 && f.draws == 1);
   }
}

// What a call would bind that waits is destroyed by one before it, and draws
// wait behind that already. What was bound before does not come back for them:
// it is memory which the application has released by now. The runtime hears
// that they are not made.
void queued_gone(bool granted)
{
   constexpr UINT triangle = QueueFixture::triangle, wide = 24;
   enum : UINT { Declare, Stream, Order, Copied, kinds };
   const long allocations = allocations_before();
   for (UINT all = 0; all < 2 * kinds; ++all) {
      const bool worker = all & 1;
      const UINT kind = all / 2;
      {
         QueueFixture f(granted);
         const uint16_t straight[]{0, 1, 2};
         const auto vertices = [&](UINT number) {
            auto *const made = f.buffer(triangle);
            f.put(f.lock(made, 0, triangle, QueueFixture::Renew), number);
            f.unlock(made);
            return made;
         };
         auto *const own = vertices(1), *const order = f.buffer(6, true, 2), *const spare = vertices(2);
         std::memcpy(f.lock(order, 0, 6, QueueFixture::Renew), straight, 6);
         f.unlock(order);
         // The former declaration reads more of a vertex than the next one, or
         // the same of another stream.
         const HANDLE former = kind == Copied ? f.declare(0, 12) : f.declaration, next = f.declare(kind == Declare);
         const UINT stride = kind == Copied ? wide : 12;
         std::unique_ptr<BYTE[]> memory(new BYTE[3 * wide]());
         const Corners c = QueueFixture::corners(7);
         for (UINT i = 0; i < 3; ++i) std::memcpy(&memory[i * stride + stride - 12], &c[3 * i], 12);
         if (kind == Order) std::memcpy(memory.get(), straight, 6);
         CHECK(f.front.pfnSetVertexShaderDecl(f.handle, former) == S_OK && f.set_stream(own, 0, 12, 1) == S_OK);
         CHECK(f.set_stream(own) == S_OK && f.set_indices(order) == S_OK);
         CHECK((kind == Order ? f.front.pfnSetIndicesUm(f.handle, 2, memory.get()) : f.set_memory(memory.get(), stride)) == S_OK);
         const auto draw = [&] { return kind == Order ? f.draw_indexed(0) : f.draw(0); };
         // The driver knows of it after a draw which is made at once.
         f.lock(spare, 0, 0, QueueFixture::Plain);
         f.expect(kind == Order ? 1 : 7);
         CHECK(draw() == S_OK && f.queue->calls.idle() && f.draws == 1);
         f.unlock(spare);

         f.hold();
         f.then([&] {
            CHECK(f.queue->calls.on_worker() == worker);
            if (kind == Stream) f.destroy(own);
            else if (kind == Order) f.destroy(order);
            else CHECK(f.front.pfnDeleteVertexShaderDecl(f.handle, next) == S_OK);
         });
         CHECK((kind == Stream ? f.set_stream(own) : kind == Order ? f.set_indices(order) :
                f.front.pfnSetVertexShaderDecl(f.handle, next)) == S_OK);
         f.expect(1);
         CHECK(draw() == S_OK && f.held.load());
         memory.reset();
         if (worker) f.let_go();
         f.finish();
         CHECK(f.draws == 1 && !f.queue->calls.open() && f.failure() == D3DERR_INVALIDCALL && f.failure() == S_OK);
         // Nor is one which goes to the driver at once.
         CHECK(draw() == D3DERR_INVALIDCALL && f.draws == 1);
         CHECK(f.front.pfnSetVertexShaderDecl(f.handle, f.declaration) == S_OK && f.set_stream(spare) == S_OK);
         f.show(0, 2);
         CHECK(f.draws == 2);
      }
      nothing_left(allocations);
   }
}

// A call from the inside of another one changes what is bound while draws wait
// behind that. They are made with it, unless it is memory of the application:
// nobody knows whether that is still there.
void queued_foreign(bool granted)
{
   constexpr UINT triangle = QueueFixture::triangle, wide = 24;
   enum : UINT { Own, Declared, Ordered, External, Memory, ExternalOrder, OrderInMemory, Outside, // Before a draw from buffers,
                 Copied, Larger, Elsewhere, Farther, kinds }; // and before one which takes its vertices along.
   for (UINT all = 0; all < 2 * kinds; ++all) {
      const bool worker = all & 1;
      const UINT kind = all / 2;
      QueueFixture f(granted);
      const uint16_t low[]{0, 1, 2}, high[]{3, 4, 5};
      Corners outside = QueueFixture::corners(8);
      const auto vertices = [&](UINT number) {
         auto *const made = f.buffer(2 * triangle);
         BYTE *const at = f.lock(made, 0, 2 * triangle, QueueFixture::Renew);
         f.put(at, number);
         f.put(at + triangle, number + 1);
         f.unlock(made);
         return made;
      };
      const auto indices = [&](const uint16_t *values) {
         auto *const made = f.buffer(6, true, 2);
         std::memcpy(f.lock(made, 0, 6, QueueFixture::Renew), values, 6);
         f.unlock(made);
         return made;
      };
      auto *const own = vertices(1), *const another = vertices(3), *const order = indices(low), *const otherOrder = indices(high);
      auto *const external = f.buffer(triangle, false, 0, false, outside.data()), *const externalOrder = f.buffer(6, false, 2, false, low);
      // Streams one and two are for other declarations.
      const HANDLE beside = f.declare(1), farther = f.declare(2), larger = f.declare(0, 12);
      std::unique_ptr<BYTE[]> memory(new BYTE[3 * wide]());
      const Corners c = QueueFixture::corners(7);
      for (UINT i = 0; i < 3; ++i) std::memcpy(&memory[i * wide], &c[3 * i], 12);
      CHECK(f.set_stream(own) == S_OK && f.set_stream(another, 0, 12, 1) == S_OK && f.set_indices(order) == S_OK);
      CHECK(f.set_memory(outside.data(), 12, 2) == S_OK);
      f.finish();

      f.hold();
      f.then([&] {
         CHECK(f.queue->calls.on_worker() == worker);
         const Corners inside = QueueFixture::corners(9); // Which is gone when this returns.
         const std::array<uint16_t, 3> insideOrder{0, 1, 2};
         switch (kind) {
         case Own: CHECK(f.set_stream(another) == S_OK); break;
         case Declared: case Elsewhere: CHECK(f.front.pfnSetVertexShaderDecl(f.handle, beside) == S_OK); break;
         case Ordered: CHECK(f.set_indices(otherOrder) == S_OK); break;
         case External: CHECK(f.set_stream(external) == S_OK); break;
         case Memory: CHECK(f.set_memory(inside.data()) == S_OK); break;
         case ExternalOrder: CHECK(f.set_indices(externalOrder) == S_OK); break;
         case OrderInMemory: CHECK(f.front.pfnSetIndicesUm(f.handle, 2, insideOrder.data()) == S_OK); break;
         case Outside: case Farther: CHECK(f.front.pfnSetVertexShaderDecl(f.handle, farther) == S_OK); break;
         case Copied: break;
         case Larger: CHECK(f.front.pfnSetVertexShaderDecl(f.handle, larger) == S_OK); break;
         }
      });
      const bool indexed = kind == Ordered || kind == ExternalOrder || kind == OrderInMemory;
      const bool made = kind == Own || kind == Declared || kind == Ordered || kind == Copied || kind == Elsewhere;
      if (kind >= Copied) CHECK(f.set_memory(memory.get(), wide) == S_OK);
      f.expect(kind == Ordered ? 2 : kind == Copied ? 7 : 3);
      CHECK((indexed ? f.draw_indexed(0) : f.draw(0)) == S_OK && f.held.load());
      // The next draw has other memory.
      memory.reset();
      outside.fill(0);
      if (worker) f.let_go();
      f.finish();
      CHECK(f.queue->calls.open() == (kind == Copied) && f.draws == made);
      CHECK(f.failure() == (made ? S_OK : D3DERR_INVALIDCALL) && f.failure() == S_OK);
      CHECK(f.front.pfnSetVertexShaderDecl(f.handle, f.declaration) == S_OK && f.set_stream(own) == S_OK && f.set_indices(order) == S_OK);
      f.show(0, 1);
      f.expect(1);
      CHECK(f.draw_indexed(0) == S_OK);
      f.finish();
      CHECK(f.draws == 2u + made);
   }

   // What the application has bound counts again behind them, and the copy of a
   // draw is for nobody else.
   for (const bool worker : {true, false}) {
      QueueFixture f(granted);
      auto *const own = f.buffer(triangle);
      f.put(f.lock(own, 0, triangle, QueueFixture::Renew), 1);
      f.unlock(own);
      Corners memory = QueueFixture::corners(5);
      CHECK(f.set_memory(memory.data()) == S_OK);
      f.finish();
      f.hold();
      f.show(0, 5);
      f.then([&] {
         const UINT draws = f.draws;
         CHECK(f.queue->calls.on_worker() == worker && f.draw(0) == D3DERR_INVALIDCALL && f.draws == draws);
         CHECK(f.set_stream(own) == S_OK);
      });
      memory = QueueFixture::corners(6);
      f.show(0, 6);
      CHECK(f.held.load());
      memory = QueueFixture::corners(7);
      if (worker) f.let_go();
      f.finish();
      CHECK(f.draws == 2 && !f.queue->calls.open());
      f.show(0, 7);
      CHECK(f.draws == 3 && f.failure() == S_OK);
   }
}

// A draw from the inside of a call that has waited reads what the driver has
// bound by then. The application may have bound something else behind that call,
// and released its memory. So nothing is read there, and the runtime hears of
// it at once. Buffers are still there, also those in memory of the application.
void queued_released(bool granted)
{
   constexpr UINT triangle = QueueFixture::triangle;
   enum : UINT { Vertices, Further, Order, External, kinds };      // What the driver has from there,
   enum : UINT { Plain, Bytes, Indexed, Given, forms };            // which function draws,
   enum : UINT { Worker, Finish, Inside, places };                 // and where: nothing waits at the last one.
   const long allocations = allocations_before();
   for (UINT all = 0; all < places * forms * kinds; ++all) {
      const UINT place = all % places, form = all / places % forms, kind = all / places / forms;
      {
         QueueFixture f(granted);
         const uint16_t low[]{0, 1, 2}, high[]{3, 4, 5};
         auto *const own = f.buffer(2 * triangle), *const ownOrder = f.buffer(6, true, 2), *const spare = f.buffer(triangle);
         BYTE *const at = f.lock(own, 0, 2 * triangle, QueueFixture::Renew);
         f.put(at, 1);
         f.put(at + triangle, 2);
         f.unlock(own);
         std::memcpy(f.lock(ownOrder, 0, 6, QueueFixture::Renew), low, 6);
         f.unlock(ownOrder);
         CHECK(f.set_stream(own) == S_OK && f.set_stream(own, 0, 12, 1) == S_OK && f.set_indices(ownOrder) == S_OK);
         // Where the vertices are is for the declaration.
         if (kind == Further) CHECK(f.front.pfnSetVertexShaderDecl(f.handle, f.declare(1)) == S_OK);
         std::unique_ptr<BYTE[]> memory(new BYTE[2 * triangle]);
         f.put(memory.get(), 7);
         f.put(memory.get() + triangle, 8);
         if (kind == Order) std::memcpy(memory.get(), high, 6);
         auto *const external = kind == External ? f.buffer(2 * triangle, false, 0, false, memory.get()) : nullptr;
         switch (kind) {
         case Vertices: CHECK(f.set_memory(memory.get()) == S_OK); break;
         case Further: CHECK(f.set_memory(memory.get(), 12, 1) == S_OK); break;
         case Order: CHECK(f.front.pfnSetIndicesUm(f.handle, 2, memory.get()) == S_OK); break;
         case External: CHECK(f.set_stream(external) == S_OK); break;
         }
         const UINT first = kind == Order ? 1 : 7;
         const auto draw = [&](UINT how) {
            const D3DDDIARG_DRAWPRIMITIVE2 bytes{D3DPT_TRIANGLELIST, 0, 1};
            const D3DDDIARG_DRAWINDEXEDPRIMITIVE2 given{D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1};
            return how == Plain ? f.draw(0) : how == Bytes ? f.front.pfnDrawPrimitive2(f.handle, &bytes) :
               how == Indexed ? f.draw_indexed(0) : f.front.pfnDrawIndexedPrimitive2(f.handle, &given, 2, low, nullptr);
         };
         // The driver knows of it after a draw which is made at once.
         f.lock(spare, 0, 0, QueueFixture::Plain);
         f.expect(first + (kind == Order));
         CHECK(draw(Indexed) == S_OK && f.queue->calls.idle() && f.draws == 1);
         f.unlock(spare);

         const bool reads = kind == Vertices || kind == Further || (kind == Order && form == Indexed);
         const bool made = !reads || place == Inside;
         UINT visits = 0;
         const auto visit = [&] {
            CHECK(f.queue->calls.on_worker() == (place == Worker));
            const UINT draws = f.draws;
            const Corners c = QueueFixture::corners(first + (kind == Order && form == Indexed));
            f.expected.assign(c.begin(), c.end());
            CHECK(draw(form) == (made ? S_OK : D3DERR_INVALIDCALL) && f.draws == draws + made);
            ++visits;
         };
         if (place == Inside) {
            // There it is what the application has now.
            f.during = visit;
            f.finish();
            f.during = nullptr;
         } else {
            f.hold();
            f.then(visit);
         }
         CHECK(f.set_stream(own) == S_OK && f.set_stream(own, 0, 12, 1) == S_OK && f.set_indices(ownOrder) == S_OK);
         f.expect(1);
         CHECK(f.draw_indexed(0) == S_OK && (place == Inside || f.held.load()));
         // Only the memory of a buffer stays until that goes.
         if (kind != External) memory.reset();
         if (place == Worker) f.let_go();
         f.finish();
         CHECK(visits == 1 && f.draws == 2u + made && f.failure() == S_OK && f.queue->calls.open());
         if (external) f.destroy(external);
         memory.reset();
         f.show(1, 2);
         f.finish();
         CHECK(f.draws == 3u + made);
      }
      nothing_left(allocations);
   }
}

// The runtime binds something else from the inside of a call which binds
// something, before the driver looks at that, or when it has done so. The next
// draw has what the driver has in the end, whether it has refused one or not.
void queued_overtaken(bool granted)
{
   constexpr UINT triangle = QueueFixture::triangle;
   enum : UINT { Stream, Order, Declare, kinds };
   enum : UINT { Own, External, Memory, sources, Unknown = sources }; // And what the driver refuses.
   for (UINT all = 0; all < 2 * kinds * (sources + 1) * sources; ++all) {
      const bool after = all & 1;
      const UINT kind = all / 2 % kinds, outer = all / 2 / kinds % (sources + 1), inner = all / 2 / kinds / (sources + 1);
      QueueFixture f(granted);
      // Each source of vertices has other ones, and each of indices takes others.
      std::array<BYTE, 3 * triangle> vertices[2];
      std::array<uint16_t, 3> order[2];
      const auto fill = [&](BYTE *at, UINT number) { for (UINT i = 0; i < 3; ++i) f.put(at + i * triangle, number + i); };
      const auto count = [&](void *at, UINT first) {
         const uint16_t values[]{uint16_t(3 * first), uint16_t(3 * first + 1), uint16_t(3 * first + 2)};
         std::memcpy(at, values, 6);
      };
      auto *const own = f.buffer(3 * triangle), *const ownOrder = f.buffer(6, true, 2);
      fill(f.lock(own, 0, 3 * triangle, QueueFixture::Renew), 10 * (1 + Own));
      f.unlock(own);
      count(f.lock(ownOrder, 0, 6, QueueFixture::Renew), Own);
      f.unlock(ownOrder);
      for (const UINT i : {External, Memory}) {
         fill(vertices[i - 1].data(), 10 * (1 + i));
         count(order[i - 1].data(), i);
      }
      auto *const external = f.buffer(3 * triangle, false, 0, false, vertices[0].data());
      auto *const externalOrder = f.buffer(6, false, 2, false, order[0].data());
      UINT unknown = 0;
      const auto stream = [&](UINT source, UINT at) {
         return source == Memory ? f.set_memory(vertices[1].data(), 12, at) :
            f.set_stream(source == Own ? HANDLE(own) : source == External ? HANDLE(external) : &unknown, 0, 12, at);
      };
      const HANDLE declarations[]{f.declaration, f.declare(1), f.declare(2), &unknown};
      if (kind == Declare) for (const UINT i : {Own, External, Memory}) CHECK(stream(i, i) == S_OK);
      else CHECK(stream(Own, 0) == S_OK);
      CHECK(f.set_indices(ownOrder) == S_OK);
      const auto bind = [&](UINT source) {
         if (kind == Stream) return stream(source, 0);
         if (kind == Declare) return f.front.pfnSetVertexShaderDecl(f.handle, declarations[source]);
         return source == Memory ? f.front.pfnSetIndicesUm(f.handle, 2, order[1].data()) :
            f.set_indices(source == Own ? HANDLE(ownOrder) : source == External ? HANDLE(externalOrder) : &unknown);
      };
      f.finish();
      CallQueue &calls = f.queue->calls;
      calls.open(false);
      auto &direct = f.queue->direct;
      Visited<&D3DDDI_DEVICEFUNCS::pfnSetStreamSource>::install(direct);
      Visited<&D3DDDI_DEVICEFUNCS::pfnSetStreamSourceUm>::install(direct);
      Visited<&D3DDDI_DEVICEFUNCS::pfnSetIndices>::install(direct);
      Visited<&D3DDDI_DEVICEFUNCS::pfnSetIndicesUm>::install(direct);
      Visited<&D3DDDI_DEVICEFUNCS::pfnSetVertexShaderDecl>::install(direct);
      (after ? visitAfter : visitBefore) = [&] { CHECK(bind(inner) == S_OK); };
      CHECK(bind(outer) == (outer == Unknown ? E_INVALIDARG : S_OK) && !visitBefore && !visitAfter && calls.idle());
      calls.open(true);
      CHECK(calls.open());
      const UINT last = after || outer == Unknown ? inner : outer;
      f.expect(kind == Order ? 10 * (1 + Own) + last : 10 * (1 + last));
      CHECK((kind == Order ? f.draw_indexed(0) : f.draw(0)) == S_OK);
      // Only now the application changes what it has.
      for (auto &one : vertices) one.fill(0xee);
      for (auto &one : order) one.fill(0);
      f.finish();
      CHECK(f.draws == 1 && f.failure() == S_OK);
   }
}

// What creates, destroys or locks something has to wait, if it comes from the
// worker, until the application's thread is outside of the functions of the
// queue: that looks at surfaces, queries and declarations without the turn. If
// it waits for the turn itself nobody waits for the other.
void queued_alone(bool granted)
{
   constexpr UINT triangle = QueueFixture::triangle;
   enum : UINT { Outside, Inside, Nested, Wants, places };
   for (UINT all = 0; all < 9 * places; ++all) {
      const UINT kind = all / places, place = all % places;
      QueueFixture f(granted);
      CallQueue &calls = f.queue->calls;
      stand_in_queries(f.legacy.graphics);
      auto *const buffer = f.buffer(triangle), *const locked = f.buffer(triangle);
      const HANDLE query = make_query(f), declaration = f.declare(1);
      HANDLE other = nullptr;
      f.lock(locked, 0, 0, QueueFixture::Plain);
      f.finish();
      std::atomic<bool> ready{false}, go{false}, done{false};
      f.then([&] {
         CHECK(calls.on_worker());
         ready = true;
         CallQueueTest::wait_until([&] { return go.load(); });
         switch (kind) {
         case 0: f.buffer(triangle); break;
         case 1: f.destroy(buffer); break;
         case 2: f.lock(buffer, 0, 0, QueueFixture::Plain); break;
         case 3: f.unlock(locked); break;
         case 4: f.declare(0); break;
         case 5: CHECK(f.front.pfnDeleteVertexShaderDecl(f.handle, declaration) == S_OK); break;
         case 6: other = make_query(f); break;
         case 7: drop_query(f, query); break;
         case 8: { D3DDDIARG_OPENRESOURCE none{}; CHECK(f.front.pfnOpenResource(f.handle, &none) != S_OK); break; }
         }
         done = true;
      });
      CHECK(calls.push());
      CallQueueTest::wait_until([&] { return ready.load(); });
      auto &mutex = f.queue->mutex;
      auto *const by = place == Outside ? nullptr : mutex.enter(); // As all those functions begin.
      auto *const again = place == Nested ? mutex.enter() : nullptr;
      go = true;
      if (place == Wants) {
         calls.finish();
         CHECK(done.load());
      } else if (by) {
         std::this_thread::sleep_for(std::chrono::milliseconds(3));
         CHECK(!done.load());
      }
      if (again) mutex.leave(again);
      if (by) mutex.leave(by);
      CallQueueTest::wait_until([&] { return done.load(); });
      f.finish();
      // Only what goes or changes ends the waiting of calls.
      CHECK(calls.open() == (kind == 0 || kind == 4 || kind == 6 || kind == 8));
      f.put(f.lock(f.buffer(triangle), 0, triangle, QueueFixture::Renew), 1);
      if (kind != 7) drop_query(f, query);
      if (other) drop_query(f, other);
   }
}

// The same without any order, for a sanitizer: the worker creates objects while
// the application's thread looks for others, and destroys one which that uses.
void queued_visits(bool granted, uint32_t seed)
{
   constexpr UINT triangle = QueueFixture::triangle;
   std::mt19937 random(seed);
   const auto pick = [&](size_t count) { return UINT(random() % count); };
   {
      QueueFixture f(granted, S_OK, {64, 256, 5});
      stand_in_queries(f.legacy.graphics);
      // More than are remembered.
      std::vector<Surface *> buffers(900);
      std::vector<HANDLE> declarations(150), queries(20), created_queries;
      for (auto &one : buffers) one = f.buffer(triangle);
      for (UINT i = 0; i < declarations.size(); ++i) declarations[i] = f.declare(i % 4);
      for (auto &one : queries) one = make_query(f);
      UINT created = 0, byWorker = 0;
      for (UINT i = 0; i < 3000; ++i) {
         if (!pick(4)) f.then([&, kind = pick(3)] {
            ++created;
            byWorker += f.queue->calls.on_worker();
            if (!kind) f.buffer(triangle);
            else if (kind == 1) f.declare(0);
            else created_queries.push_back(make_query(f));
         });
         CHECK(f.set_stream(buffers[pick(buffers.size())]) == S_OK);
         CHECK(f.front.pfnSetVertexShaderDecl(f.handle, declarations[pick(declarations.size())]) == S_OK);
         D3DDDIARG_ISSUEQUERY args{queries[pick(queries.size())], {}};
         args.Flags.End = 1;
         CHECK(f.front.pfnIssueQuery(f.handle, &args) == S_OK);
         auto *const one = buffers[pick(buffers.size())];
         f.lock(one, 0, triangle, pick(2) ? QueueFixture::Promise : QueueFixture::Renew);
         f.unlock(one);
      }
      f.finish();
      CHECK(f.queue->calls.open() && created > 500);
      for (const auto *all : {&queries, &created_queries})
         for (const HANDLE one : *all) drop_query(f, one);
      std::printf("%u of %u objects created by the worker\n", byWorker, created);
   }
   const long allocations = allocations_before();
   for (UINT round = 0; round < 60; ++round) {
      {
         QueueFixture f(granted, S_OK, {64, 64, 5});
         stand_in_queries(f.legacy.graphics);
         auto *const buffer = f.buffer(triangle), *const order = f.buffer(6, true, 2);
         const HANDLE declaration = f.declare(1), query = make_query(f);
         const UINT when = pick(40), kind = round % 4;
         std::atomic<bool> gone{false};
         UINT refused = 0;
         for (UINT i = 0, after = 0; after < 5; ++i) {
            if (i == when) f.then([&] {
               switch (kind) {
               case 0: f.destroy(buffer); break;
               case 1: f.destroy(order); break;
               case 2: CHECK(f.front.pfnDeleteVertexShaderDecl(f.handle, declaration) == S_OK); break;
               case 3: drop_query(f, query); break;
               }
               gone = true;
            });
            after += gone.load();
            // Until then the results depend on who is faster. Nothing is
            // written into what is locked.
            D3DDDIARG_ISSUEQUERY args{query, {}};
            args.Flags.End = 1;
            D3DDDIARG_LOCK lock{};
            lock.hResource = buffer;
            lock.Flags.NoOverwrite = pick(2);
            lock.Flags.Discard = !lock.Flags.NoOverwrite;
            const HRESULT results[]{f.set_stream(buffer), f.set_indices(order), f.front.pfnSetVertexShaderDecl(f.handle, declaration),
                                    f.front.pfnIssueQuery(f.handle, &args), f.front.pfnLock(f.handle, &lock), f.try_unlock(buffer)};
            for (const HRESULT hr : results) {
               CHECK(hr == S_OK || hr == E_INVALIDARG);
               refused += hr != S_OK;
            }
         }
         f.finish();
         CHECK(!f.queue->calls.open() && refused >= 5);
         if (kind != 3) drop_query(f, query);
      }
      nothing_left(allocations);
   }
}

// What the driver refuses leaves the former binding, as it knows at once.
void queued_refusals(bool granted)
{
   QueueFixture f(granted);
   constexpr UINT triangle = QueueFixture::triangle;
   auto *buffer = f.buffer(4 * triangle), *order = f.buffer(12, true, 2);
   BYTE *const at = f.lock(buffer, 0, buffer->width, QueueFixture::Renew);
   for (UINT i = 0; i < 4; ++i) f.put(at + i * triangle, 1 + i);
   f.unlock(buffer);
   const uint16_t indices[]{6, 7, 8, 0, 1, 2};
   std::memcpy(f.lock(order, 0, sizeof(indices), QueueFixture::Renew), indices, sizeof(indices));
   f.unlock(order);
   UINT unknown = 0;
   D3DDDI_SURFACEINFO level{};
   level.Width = level.Height = 4;
   level.Depth = 1;
   D3DDDIARG_CREATERESOURCE2 picture{};
   picture.Format = D3DDDIFMT_A8R8G8B8;
   picture.Pool = D3DDDIPOOL_VIDEOMEMORY;
   picture.pSurfList = &level;
   picture.SurfCount = picture.MipLevels = 1;
   picture.Flags.Texture = 1;
   CHECK(f.front.pfnCreateResource2(f.handle, &picture) == S_OK);
   const HANDLE former = f.declare(0);
   CHECK(f.front.pfnSetVertexShaderDecl(f.handle, former) == S_OK && f.front.pfnSetVertexShaderDecl(f.handle, f.declaration) == S_OK);
   CHECK(f.front.pfnDeleteVertexShaderDecl(f.handle, former) == S_OK);
   // These were known, too. No other surface takes their place.
   auto *const gone = f.buffer(2 * triangle), *const goneOrder = f.buffer(12, true, 2);
   CHECK(f.set_stream(gone) == S_OK && f.set_indices(goneOrder) == S_OK);
   f.destroy(gone);
   f.destroy(goneOrder);
   CHECK(f.set_stream(buffer, triangle) == S_OK && f.set_indices(order) == S_OK);
   const FLOAT values[8]{};
   const INT whole[8]{};
   // One which would not wait but for a single thing.
   const auto lock = [&](HANDLE h, UINT offset, UINT bytes, UINT flags = 0, UINT subresource = 0) {
      D3DDDIARG_LOCK args{};
      args.Flags.RangeValid = args.Flags.NoOverwrite = 1;
      args.Flags.Value |= flags;
      args.hResource = h;
      args.SubResourceIndex = subresource;
      args.Range.Offset = offset;
      args.Range.Size = bytes;
      return f.front.pfnLock(f.handle, &args);
   };
   D3DDDI_LOCKFLAGS discard{}, readOnly{}, drawn{}, notify{};
   discard.Discard = readOnly.ReadOnly = drawn.MightDrawFromLocked = notify.NotifyOnly = 1;
   const std::function<HRESULT()> refused[]{
      [&] { return f.set_stream(order); },
      [&] { return f.set_stream(&unknown); },
      [&] { return f.set_stream(f.declaration); },
      [&] { return f.set_stream(gone); },
      [&] { return f.set_indices(goneOrder); },
      [&] { return lock(gone, 0, triangle); },
      [&] { return f.try_unlock(gone); },
      [&] { return f.set_stream(picture.hResource); }, // Twice, when it is known.
      [&] { return f.set_stream(picture.hResource); },
      [&] { return f.set_stream(buffer, buffer->width + 4); },
      [&] { return f.set_stream(buffer, 0, 12, max_vertex_streams); },
      [&] { return f.set_stream(nullptr, 0, 12, UINT_MAX); },
      [&] { return f.set_memory(at, 12, max_vertex_streams); },
      [&] { return f.front.pfnSetStreamSource(f.handle, nullptr); },
      [&] { return f.front.pfnSetStreamSourceUm(f.handle, nullptr, at); },
      [&] { return f.set_indices(buffer); },
      [&] { return f.set_indices(buffer, 0); },
      [&] { return f.set_indices(order, 4); },
      [&] { return f.set_indices(&unknown); },
      [&] { return f.front.pfnSetIndices(f.handle, nullptr); },
      [&] { return f.front.pfnSetIndicesUm(f.handle, 3, indices); },
      [&] { return f.front.pfnSetVertexShaderDecl(f.handle, &unknown); },
      [&] { return f.front.pfnSetVertexShaderDecl(f.handle, buffer); },
      [&] { return f.front.pfnSetVertexShaderDecl(f.handle, former); },
      [&] { return f.front.pfnDrawPrimitive(f.handle, nullptr, nullptr); },
      [&] { return f.front.pfnDrawIndexedPrimitive(f.handle, nullptr); },
      [&] { return f.front.pfnClear(f.handle, nullptr, 0, nullptr); },
      [&] { D3DDDIARG_CLEAR all{}; all.Flags = D3DCLEAR_TARGET; return f.front.pfnClear(f.handle, &all, 1, nullptr); },
      [&] { return f.front.pfnBlt(f.handle, nullptr); },
      [&] { return f.front.pfnLock(f.handle, nullptr); },
      [&] { return f.front.pfnUnlock(f.handle, nullptr); },
      [&] { return f.front.pfnIssueQuery(f.handle, nullptr); },
      [&] { return f.front.pfnGetQueryData(f.handle, nullptr); },
      [&] { return lock(buffer, triangle, buffer->width); },
      [&] { return lock(buffer, buffer->width, 0); },
      [&] { return lock(buffer, UINT_MAX, 2); },
      [&] { return lock(buffer, 0, triangle, 0, 1); },
      [&] { return lock(buffer, 0, triangle, discard.Value); },
      [&] { return lock(buffer, 0, triangle, readOnly.Value); },
      [&] { return lock(buffer, 0, triangle, drawn.Value); }, // It was not created for that.
      [&] { return lock(buffer, 0, triangle, notify.Value); },
      [&] { return lock(buffer, 0, triangle, 1u << 31); },
      [&] { return f.try_unlock(buffer); },
      [&] { return f.front.pfnDestroyResource(f.handle, &unknown); },
      [&] { return f.front.pfnSetRenderState(f.handle, nullptr); },
      [&] { return f.front.pfnSetTextureStageState(f.handle, nullptr); },
      [&] { return f.front.pfnSetViewport(f.handle, nullptr); },
      [&] { return f.front.pfnSetScissorRect(f.handle, nullptr); },
      [&] { return f.front.pfnSetZRange(f.handle, nullptr); },
      [&] { return f.front.pfnSetClipPlane(f.handle, nullptr); },
      [&] { return f.front.pfnSetStreamSourceFreq(f.handle, nullptr); },
      [&] { return f.front.pfnSetRenderTarget(f.handle, nullptr); },
      [&] { return f.front.pfnSetDepthStencil(f.handle, nullptr); },
      [&] { return f.front.pfnSetVertexShaderConst(f.handle, nullptr, values); },
      [&] { return f.front.pfnSetPixelShaderConstI(f.handle, nullptr, whole); },
      [&] { return f.front.pfnSetVertexShaderConstB(f.handle, nullptr, whole); },
      [&] { const D3DDDIARG_SETVERTEXSHADERCONST two{0, 2}; return f.front.pfnSetVertexShaderConst(f.handle, &two, nullptr); },
   };
   // Behind another call there is room for one more, which takes a shorter way.
   const D3DDDIARG_RENDERSTATE other{D3DDDIRS_VERTEXBLEND, 0};
   for (const auto &call : refused)
      for (const bool behind : {false, true}) {
         f.hold();
         CHECK(!behind || (f.front.pfnSetRenderState(f.handle, &other) == S_OK && f.held.load()));
         const HRESULT hr = call();
         CHECK(hr == E_INVALIDARG && !f.held.load());
         f.hold();
         f.show(1, 3);
         f.expect(4);
         CHECK(f.draw_indexed(0) == S_OK && f.held.load());
         f.finish();
      }
   // The end of a lock, too, and then it stays.
   for (UINT i = 0; i < 2; ++i) {
      D3DDDIARG_UNLOCK odd{};
      odd.hResource = buffer;
      odd.SubResourceIndex = i;
      odd.Flags.NotifyOnly = !i;
      f.hold();
      f.lock(buffer, 0, triangle, QueueFixture::Promise);
      CHECK(f.held.load() && f.front.pfnUnlock(f.handle, &odd) == E_INVALIDARG && !f.held.load());
      CHECK(buffer->locked && buffer->queued.locks == 1);
      f.unlock(buffer);
   }
   for (const bool behind : {false, true}) {
      f.hold();
      CHECK(!behind || (f.front.pfnSetRenderState(f.handle, &other) == S_OK && f.held.load()));
      CHECK(f.set_stream(buffer, 0, max_stream_stride + 1) == D3DERR_NOTAVAILABLE && !f.held.load());
      f.show(1, 3);
   }
   // No binding is one, too.
   f.hold();
   CHECK(f.set_indices(nullptr, 0) == S_OK && f.set_stream(nullptr) == S_OK && f.draw(0) == S_OK && f.held.load());
   f.finish();
   CHECK(f.set_stream(buffer) == S_OK);
   f.expect(1);
   CHECK(f.draw(0) == D3DERR_INVALIDCALL);
   f.show(3, 4);
}

// More of everything than is remembered at a time.
void queued_many(bool granted, uint32_t seed)
{
   QueueFixture f(granted);
   const auto pick = [&](uint32_t n) { seed = seed * 1103515245 + 12345; return (seed >> 16) % n; };
   constexpr UINT triangle = QueueFixture::triangle;
   struct Mesh { Surface *vertices, *order; UINT number; };
   std::vector<Mesh> meshes;
   const uint16_t indices[]{0, 1, 2};
   const auto make = [&](UINT number) {
      Mesh mesh{f.buffer((1 + pick(3)) * triangle, pick(4) != 0), f.buffer(6, pick(4) != 0, 2), number};
      for (BYTE *at : {f.lock(mesh.vertices, mesh.vertices->width - triangle, triangle, pick(2) ? QueueFixture::Renew : QueueFixture::Plain)}) f.put(at, number);
      f.unlock(mesh.vertices);
      std::memcpy(f.lock(mesh.order, 0, 6, QueueFixture::Plain), indices, 6);
      f.unlock(mesh.order);
      return mesh;
   };
   UINT number = 1;
   while (meshes.size() < 700) meshes.push_back(make(number++));
   // Every other declaration reads the second stream, which has nothing to do
   // with whether draws with the others can wait.
   std::vector<HANDLE> declarations;
   for (UINT i = 0; i < 100; ++i) declarations.push_back(f.declare(i & 1));
   Corners outside = QueueFixture::corners(9);
   auto *external = f.buffer(triangle, false, 0, false, outside.data());
   UINT waited = 0, here = 0;
   for (UINT i = 0; i < 6000; ++i) {
      if (!pick(40)) { // Another one, perhaps at the same address and of the other kind.
         Mesh &mesh = meshes[pick(UINT(meshes.size()))];
         f.destroy(mesh.vertices);
         f.destroy(mesh.order);
         mesh = make(number++);
      }
      if (!pick(60)) {
         HANDLE &one = declarations[pick(UINT(declarations.size()))];
         CHECK(f.front.pfnDeleteVertexShaderDecl(f.handle, one) == S_OK);
         one = f.declare(UINT(&one - declarations.data()) & 1);
      }
      const Mesh &mesh = meshes[pick(UINT(meshes.size()))];
      const UINT which = pick(UINT(declarations.size())), first = mesh.vertices->width - triangle;
      CHECK(f.front.pfnSetVertexShaderDecl(f.handle, declarations[which]) == S_OK);
      CHECK(f.set_stream(which & 1 ? external : mesh.vertices, which & 1 ? 0 : first) == S_OK);
      CHECK(f.set_stream(which & 1 ? mesh.vertices : external, which & 1 ? first : 0, 12, 1) == S_OK);
      CHECK(f.set_indices(mesh.order) == S_OK);
      const bool indexed = pick(2);
      if (!pick(16)) f.hold();
      const bool held = f.held.load();
      f.expect(mesh.number);
      CHECK((indexed ? f.draw_indexed(0) : f.draw(0)) == S_OK);
      if (held) {
         CHECK(f.held.load());
         ++waited;
      }
      if (held) f.finish();
      if (pick(16)) continue;
      CHECK(f.set_stream(external, 0, 12, which & 1) == S_OK); // What the declaration reads.
      f.expect(9);
      f.hold();
      CHECK(f.draw(0) == S_OK && !f.held.load() && f.queue->calls.idle());
      ++here;
   }
   f.finish();
   CHECK(f.draws == 6000 + here && waited > 200 && here > 200 && f.byWorker > 100);
}

/* What arrives at the driver, and what the application has sent: which function
 * it is, and everything its arguments refer to. */
struct Travel {
   using Functions = D3DDDI_DEVICEFUNCS;
   using Bytes = std::vector<BYTE>;
   static inline std::vector<Bytes> arrived; // This belongs to whoever has the turn.
   static inline std::vector<Bytes> sent;

   static void add(Bytes &to, const void *from, size_t bytes)
   {
      const auto *const at = static_cast<const BYTE *>(from);
      to.insert(to.end(), at, at + bytes);
   }
   template<UINT, typename Args> static void describe(Bytes &to, const Args *args) { add(to, args, sizeof(Args)); }
   template<UINT> static void describe(Bytes &to, HANDLE object) { add(to, &object, sizeof(object)); }
   template<UINT> static void describe(Bytes &to, UINT stage, HANDLE object) { add(to, &stage, sizeof(stage)); add(to, &object, sizeof(object)); }
   template<UINT size, typename Args, typename Value> static void describe(Bytes &to, const Args *args, const Value *values)
   {
      static_assert(size == 4 || size == 16);
      add(to, args, sizeof(Args));
      add(to, values, args->Count * size);
   }
   template<UINT> static void describe(Bytes &to, const D3DDDIARG_CLEAR *args, UINT count, const RECT *rects)
   {
      add(to, args, sizeof(*args));
      add(to, &count, sizeof(count));
      add(to, rects, count * sizeof(RECT));
   }
};
// The last argument is the size of a register if there are any.
template<auto member, UINT size = 0> struct Function;
template<typename... Args, HRESULT (APIENTRY *D3DDDI_DEVICEFUNCS::*member)(HANDLE, Args...), UINT size>
struct Function<member, size> : Travel {
   static Bytes told(Args... args)
   {
      static const Functions table{};
      const auto slot = UINT(reinterpret_cast<const BYTE *>(&(table.*member)) - reinterpret_cast<const BYTE *>(&table));
      Bytes result;
      add(result, &slot, sizeof(slot));
      describe<size>(result, args...);
      return result;
   }
   static HRESULT APIENTRY arrive(HANDLE h, Args... args)
   {
      auto &f = *QueueFixture::current;
      CHECK(h == &f.legacy && f.queue->calls.on_worker() == f.announced);
      arrived.push_back(told(args...));
      return S_OK;
   }
   static void send(QueueFixture &f, Args... args)
   {
      // The worker may be reading it, but not before the first call.
      if (f.queue->direct.*member != arrive) f.queue->direct.*member = arrive;
      sent.push_back(told(args...));
      BYTE *const from = CallQueueTest::next(f.queue->calls);
      const size_t room = CallQueueTest::room(f.queue->calls);
      if (room) std::memset(from, 0xee, room);
      CHECK((f.front.*member)(f.handle, args...) == S_OK);
      // What is behind a call has nothing to do with it.
      const BYTE *const to = CallQueueTest::next(f.queue->calls);
      if (to > from && size_t(to - from) <= room) {
         const size_t behind = room - size_t(to - from);
         CHECK(size_t(std::count(to, to + behind, 0xee)) == behind);
      }
   }
   // Those calls must not wait which return something, or take what the
   // application may change as soon as they return.
   static void send(QueueFixture &f, bool waits, Args... args)
   {
      f.hold();
      send(f, args...);
      CHECK(f.held.load() == waits && f.queue->calls.idle() == !waits);
   }
};

template<typename Args, typename Value> const Value *registers_of(HRESULT (APIENTRY *D3DDDI_DEVICEFUNCS::*)(HANDLE, const Args *, const Value *));

// Every function of the driver gets the calls which are for it, with all that
// they refer to, in the same order.
void queued_arguments(bool granted, uint32_t seed)
{
   using F = D3DDDI_DEVICEFUNCS;
   const QueueSizes sizes[]{{}, {1, 1, 30}, {64, 256, 0}, {1, 64, 200}};
   QueueFixture f(granted, S_OK, sizes[seed % 4]);
   const auto random = [&](UINT limit) { seed = seed * 1664525u + 1013904223u; return UINT(uint64_t(seed) * limit >> 32); };
   const auto fill = [&](void *at, size_t bytes) { for (size_t i = 0; i < bytes; ++i) static_cast<BYTE *>(at)[i] = BYTE(random(256)); };
   f.finish();
   const F driver = f.queue->direct;
   Travel::arrived.clear();
   Travel::sent.clear();
   const auto same = [&] {
      f.finish();
      CHECK(Travel::arrived == Travel::sent);
      Travel::arrived.clear();
      Travel::sent.clear();
   };

   struct Everything {
      D3DDDIARG_SETSTREAMSOURCEFREQ frequency;
      D3DDDIARG_WINFO w;
      D3DDDIARG_VIEWPORTINFO viewport;
      RECT scissor;
      D3DDDIARG_ZRANGE depths;
      D3DDDIARG_RENDERSTATE state;
      D3DDDIARG_SETCLIPPLANE plane;
      D3DDDIARG_TEXTURESTAGESTATE stage;
      D3DDDIARG_SETRENDERTARGET target;
      D3DDDIARG_SETDEPTHSTENCIL depth;
      HANDLE object;
      D3DDDIARG_SETVERTEXSHADERCONST vertex;
      D3DDDIARG_SETVERTEXSHADERCONSTI vertexInt;
      D3DDDIARG_SETVERTEXSHADERCONSTB vertexBool;
      D3DDDIARG_SETPIXELSHADERCONST pixel;
      D3DDDIARG_SETPIXELSHADERCONSTI pixelInt;
      D3DDDIARG_SETPIXELSHADERCONSTB pixelBool;
      D3DDDIARG_CLEAR clear;
      RECT rects[300];
      alignas(16) BYTE values[300 * 16];
   };
   static Everything all; // Which changes as soon as a call has returned.
   constexpr UINT kinds = 20;
   const auto send = [&](UINT kind, UINT count, auto... how) {
      switch (kind) {
      case 0: Function<&F::pfnSetStreamSourceFreq>::send(f, how..., &all.frequency); break;
      case 1: Function<&F::pfnUpdateWInfo>::send(f, how..., &all.w); break;
      case 2: Function<&F::pfnSetViewport>::send(f, how..., &all.viewport); break;
      case 3: Function<&F::pfnSetScissorRect>::send(f, how..., &all.scissor); break;
      case 4: Function<&F::pfnSetZRange>::send(f, how..., &all.depths); break;
      case 5: Function<&F::pfnSetRenderState>::send(f, how..., &all.state); break;
      case 6: Function<&F::pfnSetClipPlane>::send(f, how..., &all.plane); break;
      case 7: Function<&F::pfnSetTextureStageState>::send(f, how..., &all.stage); break;
      case 8: Function<&F::pfnSetRenderTarget>::send(f, how..., &all.target); break;
      case 9: Function<&F::pfnSetDepthStencil>::send(f, how..., &all.depth); break;
      case 10: Function<&F::pfnSetVertexShaderFunc>::send(f, how..., all.object); break;
      case 11: Function<&F::pfnSetPixelShader>::send(f, how..., all.object); break;
      case 12: Function<&F::pfnSetTexture>::send(f, how..., all.stage.Stage, all.object); break;
#define REGISTERS(number, member, args, size) \
      case number: all.args.Count = count; Function<&F::member, size>::send(f, how..., &all.args, \
         reinterpret_cast<decltype(registers_of(&F::member))>(all.values)); break
      REGISTERS(13, pfnSetVertexShaderConst, vertex, 16);
      REGISTERS(14, pfnSetVertexShaderConstI, vertexInt, 16);
      REGISTERS(15, pfnSetVertexShaderConstB, vertexBool, 4);
      REGISTERS(16, pfnSetPixelShaderConst, pixel, 16);
      REGISTERS(17, pfnSetPixelShaderConstI, pixelInt, 16);
      REGISTERS(18, pfnSetPixelShaderConstB, pixelBool, 4);
#undef REGISTERS
      case 19: Function<&F::pfnClear>::send(f, how..., &all.clear, count, count ? all.rects : nullptr); break;
      default: CHECK(false);
      }
   };
   for (UINT kind = 0; kind < kinds; ++kind)
      for (UINT count : {0u, 1u, 3u, 4u, 63u, 64u, 65u, 256u, 257u}) {
         fill(&all, sizeof(all));
         send(kind, count, kind != 8 && kind != 9 && (kind < 13 || count <= 256));
      }
   same();
   for (UINT i = 0; i < 6000; ++i) {
      fill(&all, sizeof(all));
      // Often a few registers, as games set them.
      send(random(2) ? 13 + random(6) : random(kinds), random(4) ? random(12) : random(300));
      if (!random(200)) f.hold();
      else if (!random(200)) f.finish();
      else if (!random(200)) f.queue->calls.push();
   }
   same();

   // And everything which cannot wait.
   D3DDDIARG_SETDISPLAYMODE mode;
   D3DDDIARG_PRESENT1 present;
   D3DDDIARG_CREATERESOURCE2 resource;
   D3DDDIARG_BUFFERBLT1 bufferCopy;
   D3DDDIARG_TEXBLT1 textureCopy;
   D3DDDIARG_VOLUMEBLT1 volumeCopy;
   D3DDDIARG_OPENRESOURCE open;
   D3DDDIARG_QUERYRESOURCERESIDENCY residency;
   D3DDDIARG_SETPRIORITY priority;
   D3DDDIARG_UPDATESUBRESOURCEUP update;
   D3DDDIARG_CREATEQUERY query;
   D3DDDIARG_VALIDATETEXTURESTAGESTATE validate;
#define AT_ONCE(member, ...) Function<&F::member>::send(f, false, __VA_ARGS__)
#define WITH(member, args) do { fill(&args, sizeof(args)); AT_ONCE(member, &args); } while (0)
   WITH(pfnSetDisplayMode, mode);
   WITH(pfnPresent1, present);
   WITH(pfnCreateResource2, resource);
   WITH(pfnBufBlt1, bufferCopy);
   WITH(pfnTexBlt1, textureCopy);
   WITH(pfnVolBlt1, volumeCopy);
   WITH(pfnOpenResource, open);
   WITH(pfnQueryResourceResidency, residency);
   WITH(pfnSetPriority, priority);
   WITH(pfnUpdateSubresourceUP, update);
   WITH(pfnCreateQuery, query);
   WITH(pfnValidateDevice, validate);
   AT_ONCE(pfnDestroyQuery, all.object);
   AT_ONCE(pfnDeleteVertexShaderFunc, all.object);
   AT_ONCE(pfnDeletePixelShader, all.object);
   AT_ONCE(pfnDeleteVertexShaderDecl, all.object);
   AT_ONCE(pfnDestroyResource, all.object);
#undef WITH
#undef AT_ONCE
   same();
   f.queue->direct = driver;
   // Those with arguments of their own are used by all of these tests, or do
   // nothing here.
   for (UINT i = 0; i < 6; ++i) {
      f.hold();
      const UINT flushes = f.flushes;
      switch (i) {
      case 0: CHECK(f.front.pfnFlush1(f.handle, 0) == S_OK && f.flushes == flushes + 1); break;
      case 1: CHECK(f.front.pfnSetMarkerMode(f.handle, {}, 0) == S_OK); break;
      case 2: CHECK(f.front.pfnSetMarker(f.handle) == S_OK); break;
      case 3: CHECK(f.front.pfnCheckCounter(f.handle, {}, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr) == S_OK); break;
      case 4: f.destroy(f.buffer(64)); break;
      case 5: CHECK(f.front.pfnDeleteVertexShaderDecl(f.handle, f.declare(3)) == S_OK); break;
      }
      CHECK(!f.held.load() && f.queue->calls.idle());
   }
   f.finish();
}

// Clears, fills and copies of surfaces wait if the driver is going to make
// them. If it refuses one, or if memory of the application is concerned, the
// call is made at once. So is everything which might use a surface while any
// of them is locked: the runtime hears of a refusal from that call.
void queued_surfaces(bool granted)
{
   using F = D3DDDI_DEVICEFUNCS;
   constexpr UINT triangle = QueueFixture::triangle, size = QueueFixture::size;
   QueueFixture f(granted);
   auto *buffer = f.buffer(triangle);
   f.put(f.lock(buffer, 0, triangle, QueueFixture::Renew), 1);
   f.unlock(buffer);
   CHECK(f.set_stream(buffer) == S_OK);
   Surface *const first = f.surface(true, false), *const second = f.surface(true, false), *const plain = f.surface(false, false),
           *const system = f.surface(false, true);
   f.finish();
   const F driver = f.queue->direct;
   Travel::arrived.clear();
   Travel::sent.clear();
   const RECT whole{0, 0, size, size}, half{0, 0, size / 2, size / 2}, part{1, 2, 3, 5}, none{3, 3, 3, 5}, beyond{4, 4, size + 1, size};
   const auto fill = [&](bool waits, HANDLE what, const RECT &area, UINT sub = 0, UINT flags = 0) {
      D3DDDIARG_COLORFILL args{};
      args.hResource = what;
      args.SubResourceIndex = sub;
      args.DstRect = area;
      args.Color = 0xff123456;
      args.Flags.Value = flags;
      Function<&F::pfnColorFill>::send(f, waits, &args);
   };
   const auto copy = [&](bool waits, HANDLE from, HANDLE to, const RECT &a, const RECT &b, UINT sub = 0, UINT flags = 0) {
      D3DDDIARG_BLT args{};
      args.hSrcResource = from;
      args.hDstResource = to;
      args.SrcSubResourceIndex = args.DstSubResourceIndex = sub;
      args.SrcRect = a;
      args.DstRect = b;
      args.Flags.Value = flags;
      Function<&F::pfnBlt>::send(f, waits, &args);
   };
   UINT unknown = 0;
   fill(true, first, whole);
   fill(true, first, half, 1);
   fill(true, second, part);
   for (const HANDLE what : {HANDLE(plain), HANDLE(system), HANDLE(buffer), HANDLE(&unknown), HANDLE(nullptr)}) fill(false, what, whole);
   fill(false, first, none);
   fill(false, first, beyond);
   fill(false, first, whole, 1);
   fill(false, first, half, 2);
   fill(false, first, whole, 0, 1);
   copy(true, first, second, whole, whole);
   copy(true, second, first, half, half, 1);
   copy(true, first, plain, part, part);
   copy(true, first, second, whole, whole, 0, 1);
   for (const HANDLE other : {HANDLE(system), HANDLE(buffer), HANDLE(&unknown), HANDLE(nullptr)}) {
      copy(false, other, second, whole, whole);
      copy(false, first, other, whole, whole);
   }
   // Buffer locks can be in flight. Both directions must go directly
   // to the driver, which gives the caller the result before returning.
   f.lock(buffer, 0, triangle, QueueFixture::Promise);
   copy(false, buffer, second, whole, whole);
   copy(false, first, buffer, whole, whole);
   f.unlock(buffer);
   copy(false, first, second, whole, part);
   copy(false, first, second, beyond, beyond);
   copy(false, first, second, whole, whole, 2);
   copy(false, first, second, whole, whole, 0, 4);

   const Corners outside = QueueFixture::corners(9);
   const auto all = [&](bool waits) {
      fill(waits, first, whole);
      copy(waits, first, second, whole, whole);
      const D3DDDIARG_CLEAR clear{};
      Function<&F::pfnClear>::send(f, waits, &clear, 0u, nullptr);
      const D3DDDIARG_SETRENDERTARGET target{1, second, 0};
      Function<&F::pfnSetRenderTarget>::send(f, false, &target);
      const D3DDDIARG_SETDEPTHSTENCIL depth{nullptr};
      Function<&F::pfnSetDepthStencil>::send(f, false, &depth);
      f.hold();
      f.show(0, 1);
      CHECK(f.held.load() == waits && f.set_memory(outside.data()) == S_OK);
      f.hold();
      f.show(0, 9);
      CHECK(f.held.load() == waits && f.set_stream(buffer) == S_OK);
   };
   all(true);
   for (const bool unlock : {false, true})
      for (UINT sub = 0; sub < 2; ++sub) {
         D3DDDIARG_LOCK lock{};
         lock.hResource = plain;
         lock.SubResourceIndex = sub;
         D3DDDIARG_UNLOCK end{};
         end.hResource = plain;
         end.SubResourceIndex = sub;
         f.hold();
         CHECK((unlock ? f.front.pfnUnlock(f.handle, &end) : f.front.pfnLock(f.handle, &lock)) == S_OK && !f.held.load());
         all(unlock && sub);
      }
   f.finish();
   CHECK(Travel::arrived == Travel::sent);

   // Whichever of them fails, and whichever comes next.
   static bool fails;
   fails = false;
   const auto fail_once = [] { return std::exchange(fails, false) ? E_OUTOFMEMORY : S_OK; };
   static const auto result = fail_once;
   f.queue->direct.pfnClear = [](HANDLE, const D3DDDIARG_CLEAR *, UINT, const RECT *) APIENTRY -> HRESULT { return result(); };
   f.queue->direct.pfnColorFill = [](HANDLE, const D3DDDIARG_COLORFILL *) APIENTRY -> HRESULT { return result(); };
   f.queue->direct.pfnBlt = [](HANDLE, const D3DDDIARG_BLT *) APIENTRY -> HRESULT { return result(); };
   f.queue->direct.pfnSetRenderTarget = [](HANDLE, const D3DDDIARG_SETRENDERTARGET *) APIENTRY -> HRESULT { return result(); };
   f.queue->direct.pfnSetDepthStencil = [](HANDLE, const D3DDDIARG_SETDEPTHSTENCIL *) APIENTRY -> HRESULT { return result(); };
   D3DDDIARG_CLEAR clear{};
   D3DDDIARG_COLORFILL color{};
   color.hResource = first;
   color.DstRect = whole;
   D3DDDIARG_BLT blt{};
   blt.hSrcResource = first;
   blt.hDstResource = second;
   blt.SrcRect = blt.DstRect = whole;
   const D3DDDIARG_SETRENDERTARGET target{1, second, 0};
   const D3DDDIARG_SETDEPTHSTENCIL depth{nullptr};
   f.expect(1);
   constexpr UINT silent = 2; // So many of them do not tell what has failed before.
   const std::function<HRESULT()> calls[]{
      [&] { return f.front.pfnSetRenderTarget(f.handle, &target); },
      [&] { return f.front.pfnSetDepthStencil(f.handle, &depth); },
      [&] { return f.front.pfnClear(f.handle, &clear, 0, nullptr); },
      [&] { return f.front.pfnColorFill(f.handle, &color); },
      [&] { return f.front.pfnBlt(f.handle, &blt); },
      [&] { return f.draw(0); }, // This one does not.
   };
   for (UINT i = 0; i < silent + 3; ++i)
      for (UINT k = 0; k < std::size(calls); ++k) {
         const auto &next = calls[k];
         f.hold();
         f.then([] { fails = true; });
         if (i < silent) {
            // A failed bind has to reach the runtime before it can draw or
            // clear what it thinks is the new surface. Do not report it twice.
            CHECK(calls[i]() == E_OUTOFMEMORY && !f.held.load() && !fails);
            CHECK(f.queue->calls.idle() && next() == S_OK);
            f.finish();
            CHECK(calls[silent]() == S_OK);
            f.finish();
            continue;
         }
         CHECK(calls[i]() == S_OK && next() == S_OK && f.held.load() == (k >= silent));
         f.finish();
         CHECK(!fails && next() == (k < silent ? S_OK : E_OUTOFMEMORY) && next() == S_OK);
         CHECK(calls[silent]() == (k < silent ? E_OUTOFMEMORY : S_OK) && calls[silent]() == S_OK);
      }
   f.finish();
   f.queue->direct = driver;
}

// A runtime need not agree to be called back by another thread. The driver
// asks when there is enough to do for one, and goes on without it.
void queued_without_worker(bool granted)
{
   QueueFixture f(granted, E_FAIL);
   constexpr UINT triangles = 40, triangle = QueueFixture::triangle;
   auto *buffer = f.buffer(triangles * triangle);
   CHECK(f.set_stream(buffer) == S_OK);
   for (UINT i = 0; i < 20 * triangles; ++i) {
      const UINT at = i % triangles;
      f.put(f.lock(buffer, at * triangle, triangle, at ? QueueFixture::Promise : QueueFixture::Renew), i);
      f.unlock(buffer);
      f.show(at, i);
      if (i == 5 * triangles) CHECK(!f.queue->calls.open());
      CHECK(f.queue->calls.open() || (f.queue->calls.idle() && f.draws == i + 1));
   }
   CHECK(!f.queue->calls.push() || f.queue->calls.idle());
   f.finish();
   CHECK(!f.byWorker && f.draws == 20 * triangles && !f.queue->calls.counters().offers);
}

// A buffer is not locked while draws from it wait just because it is dynamic:
// that takes a queue, and that it can be locked at all.
void queued_creation(bool granted)
{
   QueueFixture f(granted);
   const auto create = [](const D3DDDI_DEVICEFUNCS &functions, HANDLE device, bool lockable) {
      D3DDDI_SURFACEINFO info{};
      info.Width = 2 * QueueFixture::triangle;
      info.Height = info.Depth = 1;
      D3DDDIARG_CREATERESOURCE2 desc{};
      desc.Format = D3DDDIFMT_VERTEXDATA;
      desc.Pool = D3DDDIPOOL_VIDEOMEMORY;
      desc.pSurfList = &info;
      desc.SurfCount = desc.MipLevels = 1;
      desc.Flags.VertexBuffer = desc.Flags.Dynamic = 1;
      desc.Flags.NotLockable = !lockable;
      CHECK(functions.pfnCreateResource2(device, &desc) == S_OK);
      return static_cast<Surface *>(desc.hResource);
   };
   f.finish();
   f.legacy.queued = false;
   auto *const direct = create(f.table, &f.legacy, true);
   f.legacy.queued = true;
   auto *const closed = create(f.front, f.handle, false);
   CHECK(!direct->concurrent && !closed->concurrent);
   for (const bool renew : {false, true}) {
      D3DDDIARG_LOCK lock{};
      lock.hResource = closed;
      lock.Flags.NoOverwrite = !renew;
      lock.Flags.Discard = renew;
      f.hold();
      CHECK(FAILED(f.front.pfnLock(f.handle, &lock)) && !f.held.load());
      f.hold();
      f.put(f.lock(direct, 0, QueueFixture::triangle, renew ? QueueFixture::Renew : QueueFixture::Promise), renew);
      CHECK(!f.held.load());
      f.unlock(direct);
      CHECK(f.set_stream(direct) == S_OK);
      f.show(0, renew);
   }
   f.destroy(direct);
   f.destroy(closed);
}

// A draw from memory of the application takes along what it reads, unless that
// is much. The application may change all of it as soon as the draw returns.
void queued_memory_draws(bool granted)
{
   QueueFixture f(granted);
   constexpr UINT most = 64 * 1024, many = 6000;
   std::vector<BYTE> memory(many * 3 * 24);
   std::vector<uint32_t> order(many * 3);
   UINT number = 1;
   for (const UINT stride : {12u, 14u, 24u})
      for (const UINT size : {2u, 4u})
         for (const UINT triangles : {1u, 3u, 40u, most / 3 / stride, most / 3 / stride + 1})
            for (UINT form = 0; form < 4; ++form) {
               constexpr UINT skipped = 5; // Triangles before the first one.
               const bool indexed = form > 1;
               const auto vertex = [&](UINT i) { return &memory[i * stride]; };
               const auto index = [&](UINT i, UINT value) {
                  auto *const at = reinterpret_cast<BYTE *>(order.data()) + i * size;
                  if (size == 2) { const auto low = uint16_t(value); std::memcpy(at, &low, 2); }
                  else std::memcpy(at, &value, 4);
               };
               for (UINT i = 0; i < triangles; ++i) {
                  const auto c = QueueFixture::corners(number + i);
                  for (UINT k = 0; k < 3; ++k) {
                     // Indices have the vertices of the triangles in another order.
                     const UINT at = indexed ? 3 * triangles - 1 - (3 * i + k) : 3 * i + k;
                     std::memcpy(vertex(3 * skipped + at), &c[3 * k], 12);
                     if (indexed) index(skipped + 3 * i + k, at + 7); // The base takes that back.
                  }
               }
               CHECK(f.set_memory(memory.data(), stride) == S_OK);
               if (form == 2) CHECK(f.front.pfnSetIndicesUm(f.handle, size, order.data()) == S_OK);
               const UINT range = 3 * triangles, draws = f.draws;
               const INT base = INT(3 * skipped) - 7;
               f.hold();
               f.expect(number, triangles);
               const D3DDDIARG_DRAWPRIMITIVE plain{D3DPT_TRIANGLELIST, 3 * skipped, triangles};
               const D3DDDIARG_DRAWPRIMITIVE2 bytes{D3DPT_TRIANGLELIST, 3 * skipped * stride, triangles};
               const D3DDDIARG_DRAWINDEXEDPRIMITIVE bound{D3DPT_TRIANGLELIST, base, 7, range, skipped, triangles};
               const D3DDDIARG_DRAWINDEXEDPRIMITIVE2 given{D3DPT_TRIANGLELIST, base * INT(stride), 7, range, skipped * size, triangles};
               CHECK((form == 0 ? f.front.pfnDrawPrimitive(f.handle, &plain, nullptr) :
                      form == 1 ? f.front.pfnDrawPrimitive2(f.handle, &bytes) :
                      form == 2 ? f.front.pfnDrawIndexedPrimitive(f.handle, &bound) :
                      f.front.pfnDrawIndexedPrimitive2(f.handle, &given, size, order.data(), nullptr)) == S_OK);
               std::fill(memory.begin(), memory.end(), BYTE(0xee));
               std::fill(order.begin(), order.end(), 0xeeeeeeeeu);
               const bool waits = triangles <= most / 3 / stride;
               CHECK(f.held.load() == waits);
               number += triangles;
               // The worker has yet to look at it, or has seen all of it.
               if (number & 1) f.finish();
               else if (waits) f.let_go();
               f.then([&, draws] { CHECK(f.draws == draws + 1); });
               f.finish();
               if (form == 2) CHECK(f.front.pfnSetIndicesUm(f.handle, size, nullptr) == S_OK);
            }

   // What the driver refuses it does at once, and reads nothing for that.
   const uint16_t indices[]{0, 1, 2};
   const D3DDDIARG_DRAWINDEXEDPRIMITIVE2 below{D3DPT_TRIANGLELIST, 0, 1, 2, 0, 1}, above{D3DPT_TRIANGLELIST, 0, 0, 2, 0, 1};
   const D3DDDIARG_DRAWINDEXEDPRIMITIVE2 before{D3DPT_TRIANGLELIST, -12, 0, 3, 0, 1}, whole{D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1};
   const D3DDDIARG_DRAWINDEXEDPRIMITIVE2 strip{D3DPT_TRIANGLESTRIP, 0, 0, 3, 0, max_primitives + 1};
   CHECK(f.set_memory(memory.data()) == S_OK);
   for (const auto *args : {&below, &above, &before, &strip}) {
      f.hold();
      CHECK(FAILED(f.front.pfnDrawIndexedPrimitive2(f.handle, args, 2, indices, nullptr)) && !f.held.load());
   }
   const uint64_t same[3]{}; // Which are in the range, however large each of them is.
   for (const UINT size : {0u, 1u, 3u, 8u}) {
      f.hold();
      CHECK(f.front.pfnDrawIndexedPrimitive2(f.handle, &whole, size, same, nullptr) == E_INVALIDARG && !f.held.load());
   }
   // Neither does it begin before the first address.
   const D3DDDIARG_DRAWINDEXEDPRIMITIVE2 wrapped{D3DPT_TRIANGLELIST, -0x3000, 0, 3, 0, 1};
   CHECK(f.set_memory(reinterpret_cast<const void *>(uintptr_t(0x2000))) == S_OK);
   f.hold();
   CHECK(f.front.pfnDrawIndexedPrimitive2(f.handle, &wrapped, 2, indices, nullptr) == E_INVALIDARG && !f.held.load());
   CHECK(f.set_memory(memory.data()) == S_OK);
   const std::pair<D3DPRIMITIVETYPE, UINT> kinds[]{
      {D3DPRIMITIVETYPE(0), 1}, {D3DPRIMITIVETYPE(D3DPT_TRIANGLEFAN + 1), 1}, {D3DPT_TRIANGLELIST, max_primitives + 1},
      {D3DPT_TRIANGLELIST, UINT_MAX / 3 + 2}, {D3DPT_LINELIST, 0x80000001}, {D3DPT_TRIANGLESTRIP, UINT_MAX},
   };
   for (const auto &kind : kinds) { // Some of them seem to have few vertices.
      const D3DDDIARG_DRAWPRIMITIVE args{kind.first, 0, kind.second};
      f.hold();
      CHECK(FAILED(f.front.pfnDrawPrimitive(f.handle, &args, nullptr)) && !f.held.load());
   }
   CHECK(f.set_memory(reinterpret_cast<const void *>(UINTPTR_MAX - 20)) == S_OK);
   f.hold();
   CHECK(f.draw(0) == E_INVALIDARG && !f.held.load());
   const std::vector<BYTE> little(3 * 8);
   CHECK(f.set_memory(little.data(), 8) == S_OK); // Less than a vertex has.
   f.hold();
   CHECK(f.draw(0) == S_OK && f.held.load() && f.failure() == D3DERR_INVALIDCALL && f.failure() == S_OK);

   // Many indices are not taken along, even if they are the same all the time.
   for (const bool waits : {true, false}) {
      const UINT triangles = most / 12 + !waits;
      f.put(memory.data(), 7);
      for (UINT i = 0; i < 3 * triangles; ++i) order[i] = i % 3;
      f.then([&f, triangles] {
         const Corners c = QueueFixture::corners(7);
         f.expected.clear();
         for (UINT i = 0; i < triangles; ++i) f.expected.insert(f.expected.end(), c.begin(), c.end());
      });
      const D3DDDIARG_DRAWINDEXEDPRIMITIVE2 args{D3DPT_TRIANGLELIST, 0, 0, 3, 0, triangles};
      CHECK(f.set_memory(memory.data()) == S_OK);
      f.hold();
      CHECK(f.front.pfnDrawIndexedPrimitive2(f.handle, &args, 4, order.data(), nullptr) == S_OK && f.held.load() == waits);
      f.finish();
   }
   // An application which declares far more vertices than there are gets the
   // same draw as with the right number.
   for (const UINT declared : {4u, 100000u}) {
      const uint16_t corner[]{0, 1, 2, 1};
      f.put(memory.data(), 9);
      f.then([&f] {
         const Corners c = QueueFixture::corners(9);
         f.expected.assign(c.begin(), c.end());
         f.expected.insert(f.expected.end(), &c[3], &c[6]);
      });
      const D3DDDIARG_DRAWINDEXEDPRIMITIVE2 args{D3DPT_TRIANGLESTRIP, 0, 0, declared, 0, 2};
      f.hold();
      CHECK(f.front.pfnDrawIndexedPrimitive2(f.handle, &args, 2, corner, nullptr) == S_OK && f.held.load());
      f.then([&f] { CHECK(f.withIndices); });
      f.finish();
   }
   // Vertices which are farther from the beginning than the record can tell.
   constexpr UINT wide = 0x7ff0;
   std::vector<BYTE> distant(2 * wide + 12);
   for (const UINT first : {100u, 0x10100u, 0x20100u}) {
      const uint64_t bytes = uint64_t(first) * wide;
      if (uintptr_t(distant.data()) <= bytes) continue; // There is no such place in this program.
      const Corners c = QueueFixture::corners(first % 5000);
      for (UINT i = 0; i < 3; ++i) std::memcpy(&distant[i * wide], &c[3 * i], 12);
      const uint32_t far_off[]{first, first + 1, first + 2};
      f.expect(first % 5000);
      const D3DDDIARG_DRAWINDEXEDPRIMITIVE2 args{D3DPT_TRIANGLELIST, 0, first, 3, 0, 1};
      CHECK(f.set_memory(reinterpret_cast<const void *>(uintptr_t(distant.data()) - uintptr_t(bytes)), wide) == S_OK);
      f.hold();
      CHECK(f.front.pfnDrawIndexedPrimitive2(f.handle, &args, 4, far_off, nullptr) == S_OK && f.held.load() == (bytes <= UINT_MAX));
      f.expect(first % 5000);
      const D3DDDIARG_DRAWPRIMITIVE plain{D3DPT_TRIANGLELIST, first, 1};
      f.hold();
      CHECK(f.front.pfnDrawPrimitive(f.handle, &plain, nullptr) == S_OK && f.held.load());
      f.finish();
   }

   // Some draws are made at once and others wait, all from the same memory.
   auto *buffer = f.buffer(QueueFixture::triangle);
   CHECK(f.set_memory(memory.data()) == S_OK);
   for (UINT i = 0; i < 6; ++i) {
      const bool waits = i & 1;
      if (!waits) f.lock(buffer, 0, QueueFixture::triangle, QueueFixture::Promise);
      f.put(memory.data(), 20 + i);
      f.hold();
      f.show(0, 20 + i);
      CHECK(f.held.load() == waits);
      std::fill(memory.begin(), memory.end(), BYTE(0xee));
      if (!waits) f.unlock(buffer);
   }

   // Memory which no draw reads is in nobody's way.
   f.put(f.lock(buffer, 0, QueueFixture::triangle, QueueFixture::Renew), 1);
   f.unlock(buffer);
   CHECK(f.set_memory(memory.data(), 12, 1) == S_OK && f.set_stream(buffer) == S_OK && f.front.pfnSetIndicesUm(f.handle, 2, indices) == S_OK);
   f.finish();
   f.hold();
   f.show(0, 1);
   CHECK(f.held.load());
   f.expect(1);
   CHECK(f.draw_indexed(0) == S_OK && !f.held.load());
   f.hold();
   CHECK(f.front.pfnSetVertexShaderDecl(f.handle, f.declaration) == S_OK && f.held.load());
   f.show(0, 1);
   CHECK(f.held.load());
   f.finish();
}

// Whoever draws from a locked buffer sees what is there at that time.
void queued_locked_draws(bool granted)
{
   constexpr UINT triangle = QueueFixture::triangle;
   for (const bool drawn : {false, true}) {
      QueueFixture f(granted);
      auto *buffer = f.buffer(3 * triangle, true, 0, drawn), *other = f.buffer(triangle), *order = f.buffer(6, true, 2, drawn);
      const uint16_t indices[]{0, 1, 2};
      f.put(f.lock(buffer, 0, triangle, QueueFixture::Renew), 1);
      f.unlock(buffer);
      f.put(f.lock(other, 0, triangle, QueueFixture::Renew), 7);
      f.unlock(other);
      std::memcpy(f.lock(order, 0, 6, QueueFixture::Renew), indices, 6);
      f.unlock(order);
      CHECK(f.set_stream(buffer) == S_OK && f.set_indices(order) == S_OK);
      for (const auto kind : {QueueFixture::Promise, QueueFixture::Renew}) {
         f.finish();
         f.hold();
         f.show(0, 1);
         BYTE *const at = f.lock(buffer, 0, 3 * triangle, kind, drawn);
         CHECK(f.held.load() && buffer->queued.locks == 1);
         if (kind == QueueFixture::Renew) f.put(at, 1);
         for (UINT i = 1; i < 3; ++i) {
            f.put(at + i * triangle, 10 + i);
            if (!drawn) {
               CHECK(f.draw(i) == D3DERR_INVALIDCALL && !f.held.load() && buffer->queued.locks == 1);
               f.hold();
               continue;
            }
            f.hold();
            f.show(i, 10 + i);
            CHECK(!f.held.load() && f.queue->calls.idle());
            f.hold();
            f.expect(1);
            CHECK(f.draw_indexed(0) == S_OK && !f.held.load());
         }
         // Others wait.
         CHECK(f.set_stream(other) == S_OK);
         f.hold();
         f.show(0, 7);
         f.expect(7);
         CHECK(f.draw_indexed(0) == S_OK && f.held.load());
         // Unless they take their indices from a locked one.
         CHECK(f.lock(order, 0, 6, QueueFixture::Promise, drawn) && f.held.load());
         f.show(0, 7);
         CHECK(f.held.load());
         f.expect(7);
         CHECK(f.draw_indexed(0) == (drawn ? S_OK : D3DERR_INVALIDCALL) && !f.held.load());
         f.unlock(order);
         f.unlock(buffer);
         CHECK(f.set_stream(buffer) == S_OK && !buffer->queued.locks);
         f.hold();
         f.show(1, 11);
         f.show(2, 12);
         CHECK(f.held.load());
         f.finish();
      }
      // Further locks of the same buffer, those which want to read, and those
      // of a buffer which was not made for that: all calls are made before.
      BYTE *const store = buffer->bufferData();
      for (UINT i = 0; i < 4; ++i) {
         auto *const fixed = i == 3 ? f.buffer(triangle, false) : buffer;
         f.hold();
         if (i < 2) CHECK(f.lock(buffer, 0, triangle, QueueFixture::Promise) == store && f.held.load());
         BYTE *const at = f.lock(fixed, 0, triangle, i == 0 ? QueueFixture::Renew : i == 1 ? QueueFixture::Promise : i == 2 ? QueueFixture::ReadOnly : QueueFixture::Promise);
         CHECK(!f.held.load() && f.queue->calls.idle() && at == fixed->bufferData() && fixed->queued.locks == (i < 2 ? 2u : 1u));
         for (UINT n = fixed->queued.locks; n; --n) {
            f.hold();
            // Behind another call there would be room for this one, too.
            const D3DDDIARG_RENDERSTATE state{D3DDDIRS_VERTEXBLEND, 0};
            CHECK(n > 1 || (f.front.pfnSetRenderState(f.handle, &state) == S_OK && f.held.load()));
            f.unlock(fixed);
            CHECK(!f.held.load() && fixed->queued.locks == n - 1);
         }
         CHECK(f.try_unlock(fixed) == E_INVALIDARG);
      }
      // A buffer in memory of the application: the draw is made before it returns.
      Corners outside = QueueFixture::corners(3);
      uint16_t outsideOrder[]{2, 1, 0};
      auto *external = f.buffer(triangle, false, 0, false, outside.data()), *externalOrder = f.buffer(6, false, 2, false, outsideOrder);
      CHECK(f.set_stream(external) == S_OK);
      f.hold();
      f.show(0, 3);
      CHECK(!f.held.load());
      f.hold();
      CHECK(f.lock(external, 0, triangle, QueueFixture::Promise) == reinterpret_cast<BYTE *>(outside.data()) && !f.held.load());
      f.unlock(external);
      CHECK(f.set_stream(other) == S_OK && f.set_indices(externalOrder) == S_OK);
      f.hold();
      f.show(0, 7);
      CHECK(f.held.load());
      f.then([&] {
         const auto c = QueueFixture::corners(7);
         f.expected.assign(c.begin(), c.end());
         for (UINT i = 0; i < 3; ++i) std::swap(f.expected[i], f.expected[6 + i]);
      });
      CHECK(f.draw_indexed(0) == S_OK && !f.held.load());
      CHECK(f.set_indices(order) == S_OK);
      f.hold();
      f.expect(7);
      CHECK(f.draw_indexed(0) == S_OK && f.held.load());
   }
}

// Whether the result of a query is there can be asked without waiting for the
// calls before it.
void queued_queries(bool granted)
{
   QueueFixture f(granted);
   static UINT asked;
   asked = 0;
   auto &graphics = f.legacy.graphics;
   stand_in_queries(graphics);
   graphics.pfnQueryGetData = [](D3D10DDI_HDEVICE, D3D10DDI_HQUERY, void *data, UINT bytes, UINT) APIENTRY {
      const UINT64 count = 77;
      CHECK(bytes == sizeof(count) && !QueueFixture::current->announced);
      std::memcpy(data, &count, sizeof(count));
      ++asked;
   };
   HANDLE queries[2];
   for (HANDLE &query : queries) {
      D3DDDIARG_CREATEQUERY args{D3DDDIQUERYTYPE_OCCLUSION, nullptr};
      f.hold();
      CHECK(f.front.pfnCreateQuery(f.handle, &args) == S_OK && args.hQuery && !f.held.load());
      query = args.hQuery;
   }
   const auto issue = [&](HANDLE query, bool begin) {
      D3DDDIARG_ISSUEQUERY args{query, {}};
      args.Flags.Begin = begin;
      args.Flags.End = !begin;
      return f.front.pfnIssueQuery(f.handle, &args);
   };
   DWORD pixels = 0;
   const auto ask = [&](HANDLE query) {
      const D3DDDIARG_GETQUERYDATA args{query, &pixels};
      return f.front.pfnGetQueryData(f.handle, &args);
   };
   for (UINT i = 0; i < 20; ++i) {
      f.hold();
      const UINT before = asked;
      CHECK(issue(queries[0], true) == S_OK && issue(queries[0], false) == S_OK && issue(queries[1], true) == S_OK);
      for (UINT n = 0; n < 100; ++n) CHECK(ask(queries[0]) == S_FALSE && ask(queries[1]) == S_FALSE);
      CHECK(f.held.load() && asked == before);
      if (i & 1) {
         // The worker comes to it although nothing more is written down.
         f.released = true;
         CallQueueTest::wait_until([&] { return ask(queries[0]) == S_OK; });
         CHECK(!f.held.load());
      } else {
         f.finish();
         CHECK(ask(queries[0]) == S_OK);
      }
      CHECK(pixels == 77 && asked == before + 1);
      pixels = 0;
      CHECK(ask(queries[1]) == S_FALSE && asked == before + 1); // It has not ended.
      f.hold();
      CHECK(issue(queries[1], false) == S_OK && ask(queries[1]) == S_FALSE);
      // Others are asked for at once: they are older.
      CHECK(f.held.load() && ask(queries[0]) == S_OK && !f.held.load() && ask(queries[1]) == S_OK);
   }
   // All calls are made while the runtime hears that the worker begins. Then
   // there is a result.
   f.finish();
   pixels = 0;
   f.beginning = [&] { CHECK(f.front.pfnFlush1(f.handle, 0) == S_OK); };
   CHECK(issue(queries[0], true) == S_OK && issue(queries[0], false) == S_OK && !f.queue->calls.idle());
   CHECK(ask(queries[0]) == S_OK && pixels == 77);
   f.beginning = nullptr;
   UINT unknown = 0;
   f.hold();
   CHECK(FAILED(issue(&unknown, true)) && !f.held.load());
   f.hold();
   CHECK(FAILED(ask(&unknown)) && !f.held.load());
   for (HANDLE query : queries) {
      f.hold();
      CHECK(issue(query, true) == S_OK && f.front.pfnDestroyQuery(f.handle, query) == S_OK && !f.held.load());
   }
   f.finish();
}

// Several threads of the application take turns, or do not care. Each has its
// calls made in its own order.
void queued_threads(bool granted)
{
   QueueFixture f(granted, S_OK, {64, 256, 5});
   constexpr UINT threads = 3, each = 3000, triangle = QueueFixture::triangle;
   const auto together = [&](auto &&work) {
      std::vector<std::thread> all;
      for (UINT i = 0; i < threads; ++i) all.emplace_back([&work, i] { work(i); });
      for (auto &thread : all) thread.join();
   };
   auto *buffer = f.buffer(8 * triangle);
   std::mutex turn;
   UINT number = 0;
   together([&](UINT) {
      for (UINT i = 0; i < each; ++i) {
         const std::lock_guard<std::mutex> guard(turn);
         const UINT now = number++, at = now % 8;
         f.put(f.lock(buffer, at * triangle, triangle, at ? QueueFixture::Promise : QueueFixture::Renew), now);
         f.unlock(buffer);
         CHECK(f.set_stream(buffer) == S_OK);
         f.show(at, now);
         if (!(now % 1000)) f.finish();
      }
   });
   f.finish();
   CHECK(f.draws == threads * each && !buffer->queued.locks);

   static std::vector<UINT> seen[threads];
   for (auto &one : seen) one.clear();
   const D3DDDI_DEVICEFUNCS driver = f.queue->direct;
   f.queue->direct.pfnSetTextureStageState = [](HANDLE, const D3DDDIARG_TEXTURESTAGESTATE *args) APIENTRY {
      seen[args->Stage].push_back(args->Value);
      return S_OK;
   };
   f.queue->direct.pfnSetMarker = [](HANDLE) APIENTRY { CHECK(!QueueFixture::current->announced); return S_OK; };
   together([&](UINT thread) {
      for (UINT i = 0; i < 4 * each; ++i) {
         const D3DDDIARG_TEXTURESTAGESTATE args{thread, {}, i};
         CHECK(f.front.pfnSetTextureStageState(f.handle, &args) == S_OK);
         if (i % 500 == 100 * thread) CHECK(f.front.pfnSetMarker(f.handle) == S_OK);
      }
   });
   f.finish();
   f.queue->direct = driver;
   for (const auto &one : seen) {
      CHECK(one.size() == 4 * each);
      for (UINT i = 0; i < one.size(); ++i) CHECK(one[i] == i);
   }
}

// What a trace tells about the calls which are made before a Present.
void queued_timing(bool granted)
{
   QueueFixture f(granted);
   CallQueue &calls = f.queue->calls;
   uint64_t at[2]{};
   // Later than all times before, and earlier than all which follow.
   const auto now = [] {
      uint64_t times[2]{}, last = qpc_now();
      for (uint64_t &time : times) {
         CallQueueTest::wait_until([&] { return (time = qpc_now()) != last; });
         last = time;
      }
      return times[0];
   };
   const auto empty = [&] {
      auto *const by = f.queue->mutex.enter();
      const auto result = f.queue->timed_finish();
      f.queue->mutex.leave(by);
      CHECK(calls.idle() && !f.announced && f.made == f.recorded && result.qpc[0] && result.qpc[0] <= result.qpc[3]);
      return result;
   };
   const auto pair = [](uint32_t high, uint32_t low) { return uint64_t(high) << 32 | low; };
   const auto nothing = [&] {
      const auto t = empty();
      CHECK(!t.qpc[1] && !t.qpc[2]);
      for (const uint64_t value : t.value) CHECK(!value);
   };
   empty(); // Of what the fixture has done.
   nothing();

   // Nobody else has heard of these calls.
   f.then([&] { at[0] = now(); });
   f.then([] {});
   auto t = empty();
   const uint64_t one = t.value[0] / 2;
   CHECK(t.qpc[0] < at[0] && !t.qpc[1] && !t.qpc[2] && at[0] < t.qpc[3]);
   CHECK(one && t.value[1] == 2 * one && t.value[2] == 2 * one && !t.value[3] && !t.value[4] && !t.value[5]);

   // The worker is through with them, and asleep.
   auto before = calls.counters();
   f.hold();
   f.then([&] { at[0] = now(); });
   f.let_go();
   CallQueueTest::wait_until([&] { return CallQueueTest::asleep(calls); });
   f.returning = [&] { at[1] = now(); };
   t = empty();
   CHECK(at[0] < t.qpc[0] && t.qpc[0] <= t.qpc[1] && t.qpc[1] < at[1] && at[1] < t.qpc[2] && t.qpc[2] <= t.qpc[3]);
   CHECK(!t.value[0] && t.value[1] == 2 * one && !t.value[2] && t.value[3] == pair(1, calls.counters().wakes - before.wakes));
   CHECK(!t.value[4] && !t.value[5]);

   // It is in the middle of a call until this thread sleeps. The next one is
   // left for that, and is made as soon as the runtime comes back.
   std::atomic<bool> inside{false};
   bool nested = true;
   f.returning = [&] {
      if (nested) CHECK(f.front.pfnSetMarker(f.handle) == S_OK && at[1]);
      at[0] = now();
   };
   for (const bool last : {false, true}) {
      nested = !last;
      at[1] = 0;
      uint64_t stopped = 0;
      inside = false;
      f.then([&] {
         CHECK(calls.on_worker());
         inside = true;
         CallQueueTest::wait_until([&] { return CallQueueTest::waiting(calls); });
         stopped = now();
      });
      CHECK(calls.push());
      CallQueueTest::wait_until([&] { return inside.load(); });
      f.then([&] { at[1] = now(); });
      t = empty();
      CHECK(t.qpc[0] < stopped && stopped < t.qpc[1] && t.qpc[1] < at[0] && at[0] < t.qpc[2]);
      CHECK(last ? t.qpc[2] < at[1] && at[1] < t.qpc[3] : t.qpc[1] < at[1] && at[1] < at[0]);
      CHECK(t.value[0] == one && t.value[1] == 2 * one && t.value[2] == one && t.value[3] >> 32 == 1);
      CHECK(t.value[4] == pair(1, 1) && t.value[5] == 3);
   }

   // What has happened since the last time belongs to it once.
   before = calls.counters();
   for (UINT i = 0; i < 3; ++i) {
      f.hold();
      f.then([] {});
      f.finish();
   }
   t = empty();
   const auto &sum = calls.counters();
   CHECK(!t.qpc[1] && !t.qpc[2] && !t.value[0] && t.value[1] == 6 * one && t.value[2] == sum.made - before.made && !t.value[5]);
   CHECK(t.value[3] == pair(3, sum.wakes - before.wakes) && t.value[4] == pair(sum.waits - before.waits, sum.sleeps - before.sleeps));
   nothing();
}

// It may also get the turn before it has to sleep for that.
void queued_short_wait(bool granted)
{
   QueueSizes patient;
   patient.spin = 1000000000;
   QueueFixture f(granted, S_OK, patient);
   CallQueue &calls = f.queue->calls;
   const auto empty = [&] {
      auto *const by = f.queue->mutex.enter();
      const auto result = f.queue->timed_finish();
      f.queue->mutex.leave(by);
      return result;
   };
   empty();
   // The turn may even be back before anybody looks for it.
   bool waited = false;
   for (UINT i = 0; i < 1000 && !waited; ++i) {
      std::atomic<bool> inside{false};
      f.then([&] {
         inside = true;
         CallQueueTest::wait_until([&] { return CallQueueTest::wanted(calls); });
         std::this_thread::sleep_for(std::chrono::milliseconds(1));
      });
      CHECK(calls.push());
      CallQueueTest::wait_until([&] { return inside.load(); });
      const auto t = empty();
      waited = t.value[4] != 0;
      CHECK(t.qpc[1] && t.value[4] == uint64_t(waited) << 32 && t.value[5] == uint64_t(waited));
   }
   CHECK(waited && !calls.counters().sleeps);
}

void queued_device_contracts()
{
   queued_surface_stores();
   for (const bool granted : {true, false}) {
      queued_appends(granted);
      queued_discards(granted);
      queued_store_limits(granted);
      queued_late_chores(granted);
      queued_failures(granted);
      queued_nested(granted);
      queued_between(granted);
      queued_late_changes(granted);
      queued_decl_at_return(granted);
      queued_decl_in_between(granted);
      queued_vanishing(granted);
      queued_orphans(granted);
      queued_successors(granted);
      queued_strangers(granted);
      queued_addresses(granted);
      queued_question(granted);
      queued_last_address(granted);
      queued_unbound(granted);
      queued_gone(granted);
      queued_foreign(granted);
      queued_released(granted);
      queued_overtaken(granted);
      queued_alone(granted);
      for (uint32_t seed = 1; seed <= 3; ++seed) queued_visits(granted, seed);
      queued_refusals(granted);
      queued_without_worker(granted);
      queued_creation(granted);
      queued_memory_draws(granted);
      queued_surfaces(granted);
      queued_locked_draws(granted);
      queued_queries(granted);
      queued_threads(granted);
      queued_timing(granted);
      queued_short_wait(granted);
      for (uint32_t seed = 1; seed <= 4; ++seed) queued_arguments(granted, seed);
      queued_many(granted, granted ? 1 : 2);
      for (const bool closed : {false, true}) queued_bindings(granted, closed, granted ? 3 : 4);
   }
   // Each has its own worker, or none; the last one may be about to leave.
   for (UINT i = 0; i < 50; ++i) {
      QueueFixture f(i & 1);
      auto *buffer = f.buffer(QueueFixture::triangle);
      f.put(f.lock(buffer, 0, QueueFixture::triangle, QueueFixture::Renew), i);
      f.unlock(buffer);
      CHECK(f.set_stream(buffer) == S_OK);
      if (i % 5) f.hold();
      f.show(0, i);
   }
}
