/* SPDX-License-Identifier: MIT
 * Included in the DDI counting fixture: LockAsync, UnlockAsync and Rename, by
 * which the Direct3D 9 runtime locks buffers while earlier calls still wait in
 * its queue. native_buffer_streams() draws from such buffers with a CallQueue.
 */
// Flags as D3DDDI_LOCKASYNCFLAGS has them.
enum : UINT { asyncPromise = 1, asyncDiscard = 2, asyncRange = 4, asyncUnqueued = 0x20, asyncNotice = 0x40 };
struct AsyncLock { HRESULT result; BYTE *data; HANDLE cookie; };

AsyncLock lock_async(NativeFixture &f, HANDLE resource, UINT flags, UINT offset = 0, UINT bytes = 0, UINT subresource = 0)
{
   D3DDDIARG_LOCKASYNC args{};
   args.hResource = resource;
   args.SubResourceIndex = subresource;
   args.Flags.Value = flags;
   args.Range.Offset = offset;
   args.Range.Size = bytes;
   args.hCookie = args.pSurfData = &args; // Neither may stay.
   const HRESULT hr = f.table.pfnLockAsync(&f.legacy, &args);
   CHECK(hr == S_OK || (!args.hCookie && !args.pSurfData));
   return {hr, static_cast<BYTE *>(args.pSurfData), args.hCookie};
}

HRESULT unlock_async(NativeFixture &f, HANDLE resource, UINT flags = 0, UINT subresource = 0)
{
   D3DDDIARG_UNLOCKASYNC args{};
   args.hResource = resource;
   args.SubResourceIndex = subresource;
   args.Flags.Value = flags;
   return f.table.pfnUnlockAsync(&f.legacy, &args);
}

HRESULT rename_async(NativeFixture &f, HANDLE resource, HANDLE cookie, UINT subresource = 0)
{
   D3DDDIARG_RENAME args{};
   args.hResource = resource;
   args.SubResourceIndex = subresource;
   args.hCookie = cookie;
   return f.table.pfnRename(&f.legacy, &args);
}

size_t stores(const BufferStore *list)
{
   size_t count = 0;
   for (; list; list = list->next) ++count;
   return count;
}

void drop_spares(NativeFixture &f, Surface *buffer)
{
   f.legacy.async.spare -= stores(buffer->async.spare) * buffer->width;
   BufferStore::discard(std::exchange(buffer->async.spare, nullptr));
}

// What the lists have to look like whatever happened to them.
void check_async(const NativeFixture &f)
{
   const AsyncLocks &locks = f.legacy.async;
   size_t waiting = 0, spare = 0, noted = 0, linked = 0;
   for (const Surface *res = f.legacy.surfaces; res; res = res->next) {
      const AsyncBuffer &buffer = res->async;
      waiting += stores(buffer.waiting) * res->width;
      spare += stores(buffer.spare) * res->width;
      noted += buffer.noted;
      CHECK(!buffer.waiting == !buffer.newest && (!buffer.newest || !buffer.newest->next));
      CHECK(res->isBuffer() || (!buffer.locks && !buffer.noted && !buffer.waiting && !buffer.spare));
      CHECK(buffer.noted || buffer.written.empty());
      for (const auto *list : {buffer.waiting, buffer.spare})
         for (; list; list = list->next) CHECK(list->bytes && list->bytes != res->ownedBytes);
   }
   for (const Surface *res = locks.noted; res; res = res->async.nextNoted) {
      CHECK(res->async.noted && ++linked <= noted);
   }
   CHECK(linked == noted && locks.waiting == waiting && locks.spare == spare);
   CHECK(waiting <= AsyncLocks::most_waiting && spare <= AsyncLocks::most_spare);
}

void native_async_locks()
{
   constexpr UINT size = 1024;
   NativeFixture f;
   auto &t = f.table;
   HANDLE device = &f.legacy;
   AsyncLocks &locks = f.legacy.async;
   CHECK(!t.pfnLockAsync && !t.pfnUnlockAsync && !t.pfnRename); // The runtime takes that for a no.
   install_async_functions(&t);
   std::vector<BYTE> bytes(size, 0x11), memory(size, 0x22);
   auto *own = native_buffer(f, bytes.data(), size), *indices = native_buffer(f, bytes.data(), size, false, 2);
   auto *external = native_buffer(f, memory.data(), size, true);
   own->bufferUpload.created(size); // As if draws had read all of them.
   indices->bufferUpload.created(size);
   const auto surface = [&](D3DDDI_POOL pool, bool texture, void *data, bool target = false) {
      D3DDDI_SURFACEINFO info{8, 8, 1, data, data ? 32u : 0u, data ? 256u : 0u};
      D3DDDIARG_CREATERESOURCE2 desc{};
      desc.Format = D3DDDIFMT_A8R8G8B8;
      desc.Pool = pool;
      desc.pSurfList = &info;
      desc.SurfCount = desc.MipLevels = 1;
      desc.Flags.Texture = texture;
      desc.Flags.RenderTarget = target;
      CHECK(t.pfnCreateResource2(device, &desc) == S_OK);
      return static_cast<Surface *>(desc.hResource);
   };
   Surface *image = surface(D3DDDIPOOL_VIDEOMEMORY, true, nullptr), *staging = surface(D3DDDIPOOL_SYSTEMMEM, true, memory.data());
   Surface *plain = surface(D3DDDIPOOL_SYSTEMMEM, false, memory.data()), *kept = surface(D3DDDIPOOL_SYSTEMMEM, true, nullptr);
   Surface *target = surface(D3DDDIPOOL_VIDEOMEMORY, true, nullptr, true);
   const auto untouched = [&](const Surface *buffer) {
      check_async(f);
      return !buffer->async.locks && !buffer->async.noted && !buffer->async.waiting;
   };

   // Nothing to look at.
   D3DDDIARG_LOCKASYNC noLock{};
   const D3DDDIARG_UNLOCKASYNC noUnlock{};
   const D3DDDIARG_RENAME noRename{};
   CHECK(t.pfnLockAsync(nullptr, &noLock) == E_INVALIDARG && t.pfnLockAsync(device, nullptr) == E_INVALIDARG);
   CHECK(t.pfnUnlockAsync(nullptr, &noUnlock) == E_INVALIDARG && t.pfnUnlockAsync(device, nullptr) == E_INVALIDARG);
   CHECK(t.pfnRename(nullptr, &noRename) == E_INVALIDARG && t.pfnRename(device, nullptr) == E_INVALIDARG);
   CHECK(t.pfnLockAsync(device, &noLock) == E_INVALIDARG && t.pfnUnlockAsync(device, &noUnlock) == E_INVALIDARG);
   CHECK(t.pfnRename(device, &noRename) == E_INVALIDARG && untouched(own));

   // What has to wait for the queue is left to Lock(), as is anything odd.
   const auto refuses = [&](Surface *resource, UINT flags, UINT offset = 0, UINT count = 0, UINT subresource = 0) {
      return lock_async(f, resource, flags, offset, count, subresource).result == E_NOTIMPL && unlock_async(f, resource, 0, subresource) == E_INVALIDARG;
   };
   for (Surface *buffer : {own, indices, external}) {
      for (UINT flags : {0u, UINT(asyncRange), UINT(asyncPromise | asyncDiscard), UINT(asyncUnqueued), 0x80000000u}) CHECK(refuses(buffer, flags));
      for (UINT kind : {asyncPromise, asyncDiscard}) {
         for (UINT also : {8u, 0x10u, 0x80u, UINT(asyncNotice)}) CHECK(refuses(buffer, kind | also));
         CHECK(refuses(buffer, kind, 0, 0, 1) && refuses(buffer, kind | asyncRange, size) && refuses(buffer, kind | asyncRange, 0, size + 1));
         CHECK(refuses(buffer, kind | asyncRange, 1, size) && refuses(buffer, kind | asyncRange, UINT_MAX, 1));
         buffer->lockable = false;
         CHECK(refuses(buffer, kind));
         buffer->lockable = true;
      }
      CHECK(untouched(buffer) && !buffer->async.spare);
   }
   for (UINT kind : {asyncPromise, asyncDiscard}) {
      CHECK(refuses(external, kind) && refuses(own, kind | asyncNotice | asyncUnqueued));
      for (Surface *other : {image, target, staging, plain, kept}) CHECK(refuses(other, kind) && refuses(other, kind | asyncUnqueued));
      CHECK(lock_async(f, &f, kind).result == E_NOTIMPL && unlock_async(f, &f) == E_INVALIDARG);
      // Lock() has it already.
      D3DDDIARG_LOCK lock{own};
      const D3DDDIARG_UNLOCK unlock{own};
      CHECK(t.pfnLock(device, &lock) == S_OK && refuses(own, kind) && t.pfnUnlock(device, &unlock) == S_OK);
   }
   own->bufferUpload.uploaded(own->bufferUpload.lacks(0, size));

   // Locks of the runtime's own memory, unless calls in the queue refer to it.
   for (Surface *resource : {external, staging, plain}) {
      CHECK(lock_async(f, resource, asyncNotice).result == E_NOTIMPL && lock_async(f, resource, asyncNotice | asyncUnqueued, 0, 0, 1).result == E_NOTIMPL);
      CHECK(lock_async(f, resource, asyncNotice | asyncUnqueued).result == S_OK && unlock_async(f, resource, 1, 1) == E_INVALIDARG);
      // Another lock of a buffer may not fail then, with whatever flags.
      if (resource == external) CHECK(lock_async(f, resource, asyncNotice).result == S_OK && unlock_async(f, resource, 1) == S_OK);
      CHECK(unlock_async(f, resource, 1) == S_OK && !resource->locked && !resource->async.noted && !resource->lockedLevels);
   }
   for (Surface *other : {image, target, kept}) CHECK(refuses(other, asyncNotice | asyncUnqueued));
   own->system = true; // In the pool for system memory, but with a store of the driver.
   CHECK(refuses(own, asyncNotice | asyncUnqueued) && untouched(external));
   own->system = false;

   // Appending: the store which draws use, and every draw looks for what came
   // since the one before, as long as the lock is held.
   const auto look = [&](uint32_t stale) {
      f.legacy.stale = 0;
      see_async_writes(&f.legacy);
      check_async(f);
      return f.legacy.stale == stale;
   };
   for (Surface *buffer : {own, indices}) {
      const uint32_t stale = buffer == own ? STALE_STREAMS : STALE_INDICES;
      const auto &upload = buffer->bufferUpload;
      const uint64_t version = upload.contentVersion;
      const AsyncLock first = lock_async(f, buffer, asyncPromise | asyncRange, 256, 64);
      CHECK(first.result == S_OK && !first.cookie && first.data == buffer->ownedBytes.get() + 256 && !buffer->locked);
      CHECK(missing(buffer).empty() && upload.contentVersion == version && locks.noted == buffer);
      CHECK(look(stale) && lacks_only(buffer, 256, 320) && upload.contentVersion == version + 1 && locks.noted == buffer);
      buffer->bufferUpload.uploaded(upload.lacks(0, size));
      CHECK(look(stale) && lacks_only(buffer, 256, 320) && locks.noted == buffer);
      buffer->bufferUpload.uploaded(upload.lacks(0, size));
      CHECK(unlock_async(f, buffer) == S_OK && unlock_async(f, buffer) == E_INVALIDARG && look(stale) && lacks_only(buffer, 256, 320));
      CHECK(!locks.noted && look(0) && upload.contentVersion == version + 3);
      buffer->bufferUpload.uploaded(upload.lacks(0, size));
      // Several short ones before a draw, one of them to the end of the buffer.
      CHECK(lock_async(f, buffer, asyncPromise | asyncRange, 0, 8).result == S_OK && unlock_async(f, buffer) == S_OK);
      CHECK(lock_async(f, buffer, asyncPromise | asyncRange, 1000, 0).result == S_OK && unlock_async(f, buffer) == S_OK);
      CHECK(lock_async(f, buffer, asyncPromise | asyncRange, 8, 8).result == S_OK && unlock_async(f, buffer) == S_OK);
      CHECK(look(stale) && missing(buffer) == (Ranges{{0, 16}, {1000, 1024}}) && !locks.noted);
      buffer->bufferUpload.uploaded(upload.lacks(0, size));
      CHECK(lock_async(f, buffer, asyncPromise).data == buffer->ownedBytes.get() && unlock_async(f, buffer) == S_OK);
      CHECK(look(stale) && lacks_only(buffer, 0, size));
      buffer->bufferUpload.uploaded(upload.lacks(0, size));
   }

   // Discarding: another store at once. Draws keep the one before until the
   // runtime says that those which still want it are through.
   for (Surface *buffer : {own, indices}) {
      const uint32_t stale = buffer == own ? STALE_STREAMS : STALE_INDICES;
      const auto &upload = buffer->bufferUpload;
      AsyncBuffer &async = buffer->async;
      BYTE *const before = buffer->ownedBytes.get();
      std::memset(before, 0x33, size);
      const AsyncLock first = lock_async(f, buffer, asyncDiscard | asyncRange, 16, 32);
      CHECK(first.result == S_OK && first.cookie == async.waiting && first.data == async.waiting->bytes.get() + 16 && first.data - 16 != before);
      for (UINT i = 0; i < size; ++i) CHECK(!first.data[int(i) - 16] && before[i] == 0x33); // Nothing of earlier use of the memory.
      std::memset(first.data, 0x44, 32);
      CHECK(unlock_async(f, buffer) == S_OK && unlock_async(f, buffer) == E_INVALIDARG && look(0) && missing(buffer).empty());
      CHECK(buffer->ownedBytes.get() == before && locks.waiting == size && !locks.noted);
      // What comes behind it goes to the new store, too.
      const AsyncLock second = lock_async(f, buffer, asyncPromise | asyncRange, 48, 16);
      CHECK(second.result == S_OK && !second.cookie && second.data == first.data + 32 && !locks.noted && look(0) && missing(buffer).empty());
      CHECK(rename_async(f, buffer, before) == E_INVALIDARG && rename_async(f, external, first.cookie) == E_INVALIDARG);
      CHECK(rename_async(f, buffer, first.cookie, 1) == E_INVALIDARG && rename_async(f, &f, first.cookie) == E_INVALIDARG);
      CHECK(rename_async(f, image, first.cookie) == E_INVALIDARG && rename_async(f, image, nullptr) == E_INVALIDARG);
      CHECK(rename_async(f, buffer, nullptr) == S_OK); // Of a lock inside another one.
      CHECK(!f.legacy.stale && buffer->ownedBytes.get() == before && async.waiting && upload.contentVersion);
      const uint64_t version = upload.contentVersion;
      CHECK(rename_async(f, buffer, first.cookie) == S_OK && f.legacy.stale == stale && upload.contentVersion == version + 1);
      CHECK(buffer->ownedBytes.get() == first.data - 16 && !async.waiting && !async.newest && lacks_only(buffer, 0, size));
      CHECK(buffer->ownedBytes[16] == 0x44 && rename_async(f, buffer, first.cookie) == E_INVALIDARG);
      // The second lock is still held, and now it changes what draws use.
      CHECK(locks.noted == buffer);
      buffer->bufferUpload.uploaded(upload.lacks(0, size));
      CHECK(look(stale) && lacks_only(buffer, 48, 64) && unlock_async(f, buffer) == S_OK && look(stale) && !locks.noted);
      // The store before serves the next time.
      CHECK(stores(async.spare) == 1 && locks.spare == size && !locks.waiting);
      const AsyncLock third = lock_async(f, buffer, asyncDiscard);
      CHECK(third.data == before && !async.spare && unlock_async(f, buffer) == S_OK && rename_async(f, buffer, third.cookie) == S_OK);
      CHECK(buffer->ownedBytes.get() == before);
      buffer->bufferUpload.uploaded(upload.lacks(0, size));
      drop_spares(f, buffer);
      check_async(f);
   }

   // Several at once. Their order is that of the locks, and one which the
   // runtime has left out is not wanted any more.
   {
      AsyncLock given[5];
      for (auto &lock : given) {
         lock = lock_async(f, own, asyncDiscard);
         std::memset(lock.data, int(0x51 + (&lock - given)), size);
         CHECK(lock.result == S_OK && lock.cookie == own->async.newest && unlock_async(f, own) == S_OK);
         CHECK(lock_async(f, own, asyncPromise).data == lock.data && unlock_async(f, own) == S_OK);
      }
      CHECK(stores(own->async.waiting) == 5 && locks.waiting == 5 * size && !locks.noted);
      // One is held all the time. It writes into the last store.
      CHECK(lock_async(f, own, asyncPromise | asyncRange, 4, 8).data == given[4].data + 4);
      BYTE *const before = own->ownedBytes.get();
      CHECK(rename_async(f, own, given[0].cookie) == S_OK && own->ownedBytes[0] == 0x51 && own->async.spare->bytes.get() == before);
      CHECK(!locks.noted);
      check_async(f);
      CHECK(rename_async(f, own, given[3].cookie) == S_OK && own->ownedBytes[size - 1] == 0x54 && stores(own->async.spare) == 4);
      CHECK(!locks.noted);
      check_async(f);
      CHECK(rename_async(f, own, given[1].cookie) == E_INVALIDARG && rename_async(f, own, given[4].cookie) == S_OK && own->ownedBytes[0] == 0x55);
      CHECK(!own->async.waiting && !own->async.newest && stores(own->async.spare) == 5 && lacks_only(own, 0, size));
      own->bufferUpload.uploaded(own->bufferUpload.lacks(0, size));
      CHECK(locks.noted == own && look(STALE_STREAMS) && lacks_only(own, 4, 12) && unlock_async(f, own) == S_OK && look(STALE_STREAMS));
      own->bufferUpload.uploaded(own->bufferUpload.lacks(0, size));
   }

   // After the first lock none may fail, whatever it asks for, and there is no
   // second store. A draw or Rename may come at any time between them.
   std::minstd_rand random(9);
   const auto pick = [&](UINT n) { return UINT(random() % n); };
   const auto any = [&] { return UINT(random() << 16 ^ random()); };
   for (UINT round = 0; round < 4000; ++round) {
      const bool discard = pick(2);
      const UINT count = 1 + pick(4), renamed = discard ? pick(2 * count) : 0, looks = pick(2 * count);
      std::vector<bool> written(size); // Of the store in use, as far as one can tell from the locks.
      const auto writes = [&](UINT from, UINT to) { std::fill(written.begin() + from, written.begin() + to, true); };
      const auto taken = [&] { // The storage lacks exactly that. It gets it.
         Ranges ranges;
         for (UINT i = 0; i < size; ++i) {
            if (!written[i]) continue;
            if (!i || !written[i - 1]) ranges.emplace_back(i, i);
            ranges.back().second = i + 1;
         }
         CHECK(missing(own) == ranges);
         own->bufferUpload.uploaded(own->bufferUpload.lacks(0, size));
         written.assign(size, false);
         return !ranges.empty();
      };
      BYTE *const before = own->ownedBytes.get(), *data = before;
      HANDLE cookie = nullptr;
      UINT first = size, end = 0;
      const auto rename = [&] {
         CHECK(own->ownedBytes.get() == before && rename_async(f, own, cookie) == S_OK && own->ownedBytes.get() == data);
         CHECK(lacks_only(own, 0, size) && !own->async.waiting);
         own->bufferUpload.uploaded(own->bufferUpload.lacks(0, size));
      };
      for (UINT i = 0; i < count; ++i) {
         const UINT flags = i ? any() : UINT(discard ? asyncDiscard : asyncPromise) | pick(2) * asyncUnqueued | pick(2) * asyncRange;
         UINT offset = pick(size), bytes = pick(size - offset + 1);
         if (i && !pick(3)) offset = any();
         if (i && !pick(3)) bytes = pick(2) ? any() : UINT_MAX - pick(size);
         const AsyncLock lock = lock_async(f, own, flags, offset, bytes);
         const UINT start = flags & asyncRange ? std::min(offset, size) : 0;
         const UINT stop = flags & asyncRange && bytes && bytes < size - start ? start + bytes : size;
         CHECK(lock.result == S_OK && !lock.cookie == (i || !discard) && own->async.locks == i + 1);
         if (lock.cookie) {
            cookie = lock.cookie;
            data = lock.data - start;
            CHECK(data != before);
         }
         CHECK(lock.data == data + start && missing(own).empty());
         first = std::min(first, start);
         end = std::max(end, stop);
         if (own->ownedBytes.get() == data) writes(start, stop);
         if (discard && i == renamed) {
            rename();
            writes(first, end);
         }
         if (i == looks) {
            const bool changes = locks.noted;
            CHECK(look(changes ? STALE_STREAMS : 0) && taken() == changes && changes == (!discard || i >= renamed));
            if (changes) writes(first, end); // Whoever looks before the end has to look again.
         }
      }
      for (UINT i = 0; i < count; ++i) CHECK(missing(own).empty() && unlock_async(f, own, pick(2)) == S_OK);
      CHECK(unlock_async(f, own) == E_INVALIDARG);
      if (discard && renamed >= count) {
         CHECK(!locks.noted);
         rename();
      }
      CHECK(look(locks.noted ? STALE_STREAMS : 0) && taken() == (!discard || renamed < count) && !locks.noted);
   }

   // The loss of the device does not concern the store.
   f.device.lost = D3DDDIERR_DEVICEREMOVED;
   const AsyncLock lost = lock_async(f, own, asyncDiscard);
   CHECK(lost.result == S_OK && unlock_async(f, own) == S_OK && rename_async(f, own, lost.cookie) == S_OK);
   CHECK(lock_async(f, own, asyncPromise).result == S_OK && unlock_async(f, own) == S_OK);
   f.device.lost = S_OK;
   see_async_writes(&f.legacy);

   // Without memory for another store Lock() has to do, which needs none.
   drop_spares(f, own);
   shader_cache_fail_next_new();
   CHECK(lock_async(f, own, asyncDiscard).result == D3DDDIERR_WASSTILLDRAWING && untouched(own));
   CHECK(lock_async(f, own, asyncDiscard).result == S_OK && unlock_async(f, own) == S_OK);

   // The application may not get ahead without end, and with a buffer larger
   // than that not at all.
   std::vector<BYTE> many(AsyncLocks::most_waiting / 4);
   auto *large = native_buffer(f, many.data(), UINT(many.size())), *larger = native_buffer(f, nullptr, UINT(AsyncLocks::most_waiting + 4));
   HANDLE cookies[4];
   for (UINT i = 0; i < 3; ++i) {
      cookies[i] = lock_async(f, large, asyncDiscard).cookie;
      CHECK(cookies[i] && unlock_async(f, large) == S_OK);
   }
   CHECK(locks.waiting == size + 3 * many.size() && lock_async(f, large, asyncDiscard).result == D3DDDIERR_WASSTILLDRAWING);
   CHECK(lock_async(f, larger, asyncDiscard).result == D3DDDIERR_WASSTILLDRAWING && lock_async(f, larger, asyncPromise).result == S_OK);
   CHECK(!large->async.locks && unlock_async(f, larger) == S_OK && lock_async(f, large, asyncPromise).result == S_OK && unlock_async(f, large) == S_OK);
   check_async(f);
   CHECK(rename_async(f, own, own->async.waiting) == S_OK && locks.waiting == 3 * many.size());
   cookies[3] = lock_async(f, large, asyncDiscard).cookie; // Exactly as much as there may be.
   CHECK(cookies[3] && unlock_async(f, large) == S_OK && locks.waiting == AsyncLocks::most_waiting);
   CHECK(lock_async(f, own, asyncDiscard).result == D3DDDIERR_WASSTILLDRAWING);
   for (HANDLE cookie : cookies) CHECK(rename_async(f, large, cookie) == S_OK);
   check_async(f);
   // What is kept has the same limit.
   CHECK(!locks.waiting && stores(large->async.spare) == 3 && locks.spare == size + 3 * many.size());

   // Buffers go with all that belongs to them, and leave the notes of others.
   Surface *noted[4];
   for (auto *&buffer : noted) {
      buffer = native_buffer(f, bytes.data(), size);
      CHECK(lock_async(f, buffer, asyncPromise).result == S_OK);
   }
   for (UINT i : {1u, 3u, 0u}) {
      CHECK(lock_async(f, large, asyncDiscard).result == S_OK && unlock_async(f, large) == S_OK && locks.waiting);
      CHECK(t.pfnDestroyResource(device, noted[i]) == S_OK && locks.noted.load() == (i == 1 ? noted[3] : noted[2]));
      check_async(f);
   }
   CHECK(t.pfnDestroyResource(device, large) == S_OK && !locks.waiting && locks.spare == size);
   CHECK(look(STALE_STREAMS) && locks.noted == noted[2] && unlock_async(f, noted[2]) == S_OK && look(STALE_STREAMS) && !locks.noted);
   own->bufferUpload.ready = indices->bufferUpload.ready = false; // There is no storage which could be destroyed.
}

// A lock without the promise can only be one inside of another one: the first
// would have been refused. It gets the same store all the same, and then the
// application may change what the GPU still reads.
void native_async_overwrites()
{
   constexpr UINT triangle = 36;
   NativeFixture f;
   auto &t = f.table;
   auto &io = f.io;
   HANDLE device = &f.legacy;
   install_async_functions(&t);
   const UINT vs[]{0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000, 0x02000001, 0xc00f0000, 0x90e40000, 0xffff};
   const UINT ps[]{0xffff0200, 0x02000001, 0x800f0800, 0xa0e40000, 0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK && t.pfnCreatePixelShader(device, &p, ps) == S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device, v.ShaderHandle) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   const D3DDDIVERTEXELEMENT element{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
   decl.NumVertexElements = 1;
   CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK && t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
   std::array<FLOAT, 18> model{1, 2, 3, 4, 5, 6, 7, 8, 9};
   auto *buffer = native_buffer(f, model.data(), sizeof(model));
   const D3DDDIARG_SETSTREAMSOURCE stream{0, buffer, 0, 12};
   D3DDDIARG_DRAWPRIMITIVE args{};
   args.PrimitiveType = D3DPT_TRIANGLELIST;
   args.PrimitiveCount = 1;
   CHECK(t.pfnSetStreamSource(device, &stream) == S_OK);
   const auto draw = [&] {
      std::copy_n(model.begin(), 9, io.expected.begin());
      return t.pfnDrawPrimitive(device, &args, nullptr) == S_OK;
   };
   io.drawsInFlight = true;
   CHECK(draw());
   UINT busy = 0;
   for (UINT flags = 0; flags < 8; ++flags) {
      for (UINT drawn = 0; drawn < 3; ++drawn) { // Not at all while it is locked, between the locks, with both held.
         CHECK(lock_async(f, buffer, asyncPromise | asyncRange, triangle, triangle).result == S_OK);
         if (drawn == 1) CHECK(draw());
         const AsyncLock inner = lock_async(f, buffer, flags);
         CHECK(inner.result == S_OK && inner.data == buffer->ownedBytes.get() && !inner.cookie);
         if (drawn == 2) CHECK(draw());
         const bool promise = (flags & asyncPromise) && !(flags & asyncDiscard);
         const UINT seen = io.vertexMaps, changed = io.bufferRenames, updates = io.bufferUpdates;
         if (!promise) { // Otherwise only the same bytes once more.
            for (UINT i = 0; i < 9; ++i) model[i] += 1;
            std::memcpy(inner.data, model.data(), triangle);
         }
         CHECK(unlock_async(f, buffer) == S_OK && unlock_async(f, buffer) == S_OK && draw());
         const UINT replaced = io.vertexMaps - seen + io.bufferRenames - changed;
         CHECK(replaced == !promise && io.bufferUpdates - updates == (promise || io.bufferRenames != changed));
         busy += replaced;
         while (f.device.vb[0].buffer != R(buffer->resource())) CHECK(draw()); // Until copies have cost enough.
      }
   }
   CHECK(busy == 18);
   // The same in a store which has only just taken the place of the one before.
   for (const bool promise : {false, true}) {
      const AsyncLock whole = lock_async(f, buffer, asyncDiscard), inner = lock_async(f, buffer, promise ? asyncPromise : 0u);
      CHECK(whole.cookie && inner.result == S_OK && inner.data == whole.data && !inner.cookie);
      std::memcpy(whole.data, model.data(), sizeof(model));
      CHECK(rename_async(f, buffer, whole.cookie) == S_OK);
      do CHECK(draw());
      while (f.device.vb[0].buffer != R(buffer->resource()));
      const UINT seen = io.vertexMaps + io.bufferRenames;
      if (!promise) {
         for (UINT i = 0; i < 9; ++i) model[i] += 1;
         std::memcpy(inner.data, model.data(), triangle);
      }
      CHECK(unlock_async(f, buffer) == S_OK && unlock_async(f, buffer) == S_OK && draw());
      CHECK(io.vertexMaps + io.bufferRenames - seen == !promise);
   }

   // Whichever function draws has to look for what has been written.
   std::array<FLOAT, 45> several{}; // Five triangles, one after the other.
   const UINT16 numbers[]{0, 1, 2};
   auto *triangles = native_buffer(f, several.data(), sizeof(several)), *indices = native_buffer(f, numbers, sizeof(numbers), false, 2);
   const D3DDDIARG_SETINDICES bound{indices, 2};
   CHECK(t.pfnSetIndices(device, &bound) == S_OK);
   f.legacy.graphics.pfnDrawIndexed = [](D3D10DDI_HDEVICE h, UINT count, UINT start, INT base) APIENTRY {
      nativeIo->expectedIndexOffset = D(h)->indexOffset + 2 * start; // Wherever the indices of the application are.
      cpu_draw(h, count, start, base, true);
   };
   const D3DDDIARG_DRAWPRIMITIVE2 args2{D3DPT_TRIANGLELIST, 0, 1};
   const D3DDDIARG_DRAWINDEXEDPRIMITIVE indexed{D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1};
   D3DDDIARG_DRAWINDEXEDPRIMITIVE2 indexed2{};
   indexed2.PrimitiveType = D3DPT_TRIANGLELIST;
   indexed2.NumVertices = 3;
   indexed2.PrimitiveCount = 1;
   for (UINT i = 0; i < 5; ++i) { // The first one makes the buffer resident.
      const D3DDDIARG_SETSTREAMSOURCE at{0, triangles, i * triangle, 12};
      CHECK(t.pfnSetStreamSource(device, &at) == S_OK);
      const AsyncLock lock = lock_async(f, triangles, asyncPromise | asyncRange, i * triangle, triangle);
      for (UINT k = 0; k < 9; ++k) io.expected[k] = FLOAT(100 + 9 * i + k);
      std::memcpy(lock.data, io.expected.data(), triangle);
      CHECK(unlock_async(f, triangles) == S_OK && f.legacy.async.noted == triangles);
      io.expectedOffset = i * triangle;
      const UINT draws = io.draws;
      CHECK((i < 2 ? t.pfnDrawPrimitive(device, &args, nullptr) : i == 2 ? t.pfnDrawPrimitive2(device, &args2) :
             i == 3 ? t.pfnDrawIndexedPrimitive(device, &indexed) : t.pfnDrawIndexedPrimitive2(device, &indexed2, 2, numbers, nullptr)) == S_OK);
      CHECK(io.draws == draws + 1 && !f.legacy.async.noted && missing(triangles).empty() && f.device.vb[0].buffer == R(triangles->resource()));
   }
   CHECK(t.pfnDestroyResource(device, buffer) == S_OK && t.pfnDeleteVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
}
