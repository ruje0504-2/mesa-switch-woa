/* SPDX-License-Identifier: MIT */
#include "host_stream.h"

#include "nouveau/vulkan/tests/host/stream_shim.h"

#include <algorithm>
#include <charconv>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <new>
#include <optional>
#include <tuple>
#include <utility>

/* See memory_fail(). With std::nothrow only the driver allocates something.
 * Of the others those are its which it makes itself: not in what it calls, nor
 * in a library, like NVK with what stands for its kernel. */
extern "C" const char __executable_start, etext;
static void *allocate(size_t bytes, const void *caller)
{
   const auto at = static_cast<const char *>(caller);
   if (at >= &__executable_start && at < &etext && host::in_driver() && host::memory_moment()) throw std::bad_alloc();
   if (void *const memory = malloc(bytes ? bytes : 1)) return memory;
   throw std::bad_alloc();
}
void *operator new(size_t bytes) { return allocate(bytes, __builtin_return_address(0)); }
void *operator new[](size_t bytes) { return allocate(bytes, __builtin_return_address(0)); }
void *operator new(size_t bytes, const std::nothrow_t &) noexcept
{
   return host::memory_moment() ? nullptr : malloc(bytes ? bytes : 1);
}
void *operator new[](size_t bytes, const std::nothrow_t &none) noexcept { return ::operator new(bytes, none); }
void operator delete(void *memory) noexcept { free(memory); }
void operator delete(void *memory, size_t) noexcept { free(memory); }
void operator delete[](void *memory) noexcept { free(memory); }
void operator delete[](void *memory, size_t) noexcept { free(memory); }

namespace host {

namespace {
/* While this is there, it is not about the application. */
class Executing {
public:
   explicit Executing(bool &flag) : flag_(flag), before_(std::exchange(flag, true)) { }
   ~Executing() { flag_ = before_; }
private:
   bool &flag_;
   const bool before_;
};
}

StreamCheck::StreamCheck(const char *log_path, StreamFault fault) : fault_(fault)
{
   for (unsigned f = 0; f < 2; f++) {
      log_[f] = fopen((std::string(log_path) + (f ? ".flushed" : "")).c_str(), "w");
      HOST_CHECK(log_[f]);
   }
   nvk_stream_set_exec(exec, this);
   hooks.begin = [this](VkCommandBuffer cmd) { recorded_[cmd].clear(); };
   hooks.transfer = [this](VkCommandBuffer cmd, const Transfer &t) { record(cmd, t); };
   hooks.submitting = [this](VkCommandBuffer cmd) {
      submitted_.insert(submitted_.end(), recorded_[cmd].begin(), recorded_[cmd].end());
      recorded_[cmd].clear();
   };
   hooks.words = [this](uint64_t address, const uint32_t *words, uint32_t count, bool continues) {
      Exec e;
      e.continues = continues;
      e.words.emplace_back(words, words + count);
      e.pushes.push_back({address, count * 4, false, e.words[0].data()});
      exec(std::move(e));
   };
   hooks.accepted = [this](uint64_t n) {
      const Executing now(executing_);
      /* If the driver gives up the device while the GPU is there, that is as
       * something is missing. Nobody gets anything from it then. */
      if (const tgd3d::Device *dev = driver(); dev && FAILED(dev->lost))
         error("submission %" PRIu64 " by a device which is lost", n);
      /* The GPU may have to, or the CPU has: it makes no difference here. */
      if (const size_t missing = not_paged())
         error("submission %" PRIu64 " does not wait for %zu things which the paging queue has yet to do", n, missing);
      if (late_) {
         gpu_.late++;
      } else {
         page_ahead();
         execute(n);
      }
   };
   hooks.completing = [this](uint64_t n) { execute(n); };
   hooks.mapped = nvk_stream_bind;
}

StreamCheck::~StreamCheck()
{
   nvk_stream_set_exec(nullptr, nullptr);
   hooks = {};
   for (FILE *f : log_) fclose(f);
}

void
StreamCheck::set_latency(unsigned submissions)
{
   vulkan_latency(submissions);
}

void
StreamCheck::found(const char *format, va_list args)
{
   if (failed_.exchange(true))
      return;
   char text[500], shortage[40] = "";
   if (shortage_now_) snprintf(shortage, sizeof(shortage), ", shortage %" PRIu64, shortage_now_);
   const int prefix = snprintf(text, sizeof(text), "seed %u%s%s%s, draw %" PRIu64 " (of %u recorded): ", seed_,
                               flushing_ ? " flushing" : "", kernel_gone() ? " without a GPU" : "", shortage,
                               executed_.load(), draws_.load());
   vsnprintf(text + prefix, sizeof(text) - prefix, format, args);
   error_ = text;
}

void
StreamCheck::error(const char *format, ...)
{
   if (kernel_gone() && (driver_thread || passing_on())) /* the application will be told */
      return;
   if (trouble() && !driver_thread && !passing_on() && !executing_ && (told() || denied()))
      throw Gone{};
   va_list args;
   va_start(args, format);
   found(format, args);
   va_end(args);
}

void
StreamCheck::wrong(const char *format, ...)
{
   va_list args;
   va_start(args, format);
   found(format, args);
   va_end(args);
}

void
StreamCheck::log(const char *format, ...)
{
   if (losing_)
      return;
   va_list args;
   va_start(args, format);
   vfprintf(log_[flushing_], format, args);
   va_end(args);
}

/* ------------------------------------------------------------------ */
/* Execution                                                            */

void
StreamCheck::exec(void *data, uint32_t, const nvk_stream_push *pushes, uint32_t count)
{
   const Outside here;
   auto *self = static_cast<StreamCheck *>(data);
   /* The kernel copies the stream when it is submitted. Only data the driver
    * marks for a late fetch is still read from its memory. */
   Exec e;
   e.pushes.assign(pushes, pushes + count);
   e.words.resize(count);
   for (uint32_t i = 0; i < count; i++) {
      if (!pushes[i].words || pushes[i].no_prefetch)
         continue;
      e.words[i].assign(pushes[i].words, pushes[i].words + pushes[i].bytes / 4);
      e.pushes[i].words = e.words[i].data();
   }
   self->exec(std::move(e));
}

void
StreamCheck::exec(Exec &&e)
{
   const Executing now(executing_);
   e.submission = submissions + 1;
   /* What has been evicted may still be on its way back when the submission
    * is made, as long as that waits for it. */
   for (const Use &u : used_) {
      const Backing b = backing(u.allocation);
      if (b == Backing::Offered || b == Backing::Destroyed)
         error("the submission uses %s allocation of %s", b == Backing::Offered ? "an offered" : "a destroyed", u.what);
   }
   e.used = std::move(used_);
   used_.clear();
   pending_.push_back(std::move(e));
}

void
StreamCheck::execute(uint64_t n)
{
   const Executing now(executing_);
   while (!pending_.empty() && pending_.front().submission <= n) {
      if (!failed()) {
         const Exec &e = pending_.front();
         /* By now it has to be there, and nobody may have taken it away. */
         for (const Use &u : e.used) {
            const Backing b = backing(u.allocation);
            if (b == Backing::Evicted || b == Backing::Destroyed)
               error("the GPU gets to %s allocation of %s", b == Backing::Evicted ? "an evicted" : "a destroyed", u.what);
         }
         model_->exec(e.pushes.data(), e.pushes.size(), e.continues);
         if (!model_->error.empty())
            error("%s", model_->error.c_str());
         /* The fence only tells that nothing else is at work. */
         const auto flies = [](const auto &a) { return a.by.flying; };
         if (std::any_of(writes_.begin(), writes_.end(), flies) || std::any_of(box_writes_.begin(), box_writes_.end(), flies))
            error("a submission ends while the copy engine is at work");
      }
      pending_.pop_front();
   }
}

void
StreamCheck::barrier_seen(uint32_t m, uint32_t v)
{
   /* What the driver waits for on its own while it copies an image is nothing
    * that Direct3D can rely on. */
   if (inside_)
      return;
   const uint64_t now = ++clock_;
   switch (m) {
   case NVB06F_WFI:
   case NVB197_WAIT_FOR_IDLE:
      gpu_.waits++;
      idle_ = now;
      break;
   case NVB197_INVALIDATE_SHADER_CACHES: /* waits as well */
      idle_ = now;
      [[fallthrough]];
   case NVB197_INVALIDATE_SHADER_CACHES_NO_WFI:
   case NVB1C0_INVALIDATE_SHADER_CACHES_NO_WFI:
      if (NVVAL_GET(v, NVB197, INVALIDATE_SHADER_CACHES_NO_WFI, CONSTANT))
         constants_invalidated_ = now;
      break;
   case NVB197_INVALIDATE_TEXTURE_DATA_CACHE:
   case NVB197_INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI:
      texels_invalidated_ = now;
      break;
   case NVB0B5_LAUNCH_DMA: { /* of nothing: when it is over, so are those before it */
      if (NVVAL_GET(v, NVB0B5, LAUNCH_DMA, DATA_TRANSFER_TYPE) != NVB0B5_LAUNCH_DMA_DATA_TRANSFER_TYPE_NON_PIPELINED ||
          !NVVAL_GET(v, NVB0B5, LAUNCH_DMA, FLUSH_ENABLE))
         break;
      copies_ordered_ = now;
      for (const Box &b : box_writes_)
         if (b.by.flying) surface_written_[b.image] = now;
      const auto land = [now](auto &list) {
         for (auto &a : list)
            if (a.by.flying) a.by = {now, true, false};
      };
      land(writes_);
      land(reads_);
      land(box_writes_);
      land(box_reads_);
      break;
   }
   }
   const auto forget = [](auto &list, uint64_t before) {
      list.erase(std::remove_if(list.begin(), list.end(), [before](const auto &a) { return !a.by.flying && a.by.clock < before; }),
                 list.end());
   };
   forget(writes_, idle_);
   forget(reads_, idle_);
   forget(box_reads_, idle_);
   forget(box_writes_, std::min(idle_, texels_invalidated_));
}

void
StreamCheck::record(VkCommandBuffer cmd, const Transfer &t)
{
   Copy c = {t.kind};
   c.value = t.value;
   c.marker = t.marker ? nvk_probe_buffer_address(t.marker) : 0;
   const auto box = [](VkImage image, const VkImageSubresourceLayers &sub, uint32_t layer, const VkOffset3D &at, uint32_t width,
                       uint32_t height) {
      return Box{nvk_probe_image_address(image), sub.mipLevel, sub.baseArrayLayer + layer, uint32_t(at.x), uint32_t(at.y),
                 width, height, {}};
   };
   switch (t.kind) {
   case Transfer::CopyBuffer:
      c.src = nvk_probe_buffer_address(t.src) + t.range.srcOffset;
      [[fallthrough]];
   case Transfer::FillBuffer:
      c.dst = nvk_probe_buffer_address(t.dst) + t.range.dstOffset;
      c.bytes = t.range.size;
      break;
   case Transfer::BufferToImage:
   case Transfer::ImageToBuffer: {
      const VkBufferImageCopy &r = t.region;
      const bool upload = t.kind == Transfer::BufferToImage;
      HOST_CHECK(r.imageExtent.depth == 1 && r.imageSubresource.layerCount == 1);
      (upload ? c.src : c.dst) = nvk_probe_buffer_address(upload ? t.src : t.dst) + r.bufferOffset;
      c.row_bytes = r.imageExtent.width * 4;
      c.row_pitch = r.bufferRowLength ? r.bufferRowLength * 4 : c.row_bytes;
      c.rows = r.imageExtent.height;
      c.bytes = (uint64_t)c.row_pitch * (c.rows - 1) + c.row_bytes;
      const Box image = box(t.image, r.imageSubresource, 0, r.imageOffset, r.imageExtent.width, r.imageExtent.height);
      c.boxes = {upload ? std::make_pair(Box{}, image) : std::make_pair(image, Box{})};
      break;
   }
   case Transfer::ImageToImage: {
      const VkImageCopy &r = t.copy;
      HOST_CHECK(r.extent.depth == 1 && r.srcSubresource.layerCount == 1 && r.dstSubresource.layerCount == 1);
      c.boxes = {{box(t.image, r.srcSubresource, 0, r.srcOffset, r.extent.width, r.extent.height),
                  box(t.target, r.dstSubresource, 0, r.dstOffset, r.extent.width, r.extent.height)}};
      break;
   }
   case Transfer::Blit: {
      const VkImageBlit &r = t.blit;
      HOST_CHECK(r.srcSubresource.layerCount == r.dstSubresource.layerCount);
      for (uint32_t layer = 0; layer < r.srcSubresource.layerCount; layer++)
         c.boxes.push_back({box(t.image, r.srcSubresource, layer, r.srcOffsets[0], r.srcOffsets[1].x - r.srcOffsets[0].x,
                                r.srcOffsets[1].y - r.srcOffsets[0].y),
                            box(t.target, r.dstSubresource, layer, r.dstOffsets[0], r.dstOffsets[1].x - r.dstOffsets[0].x,
                                r.dstOffsets[1].y - r.dstOffsets[0].y)});
      break;
   }
   }
   recorded_[cmd].push_back(std::move(c));
}

/* NVK transfers with compute shaders. Do what the shader would do now. */
void
StreamCheck::dispatch_seen(const uint32_t *qmd)
{
   if (failed())
      return;
   if (submitted_.empty()) {
      error("the GPU dispatches something Direct3D did not ask for");
      return;
   }
   const uint64_t root = (uint64_t)NVVAL_MW_GET(qmd, NVB1C0, QMDV00_06, CONSTANT_BUFFER_ADDR_UPPER(0)) << 32 |
                         NVVAL_MW_GET(qmd, NVB1C0, QMDV00_06, CONSTANT_BUFFER_ADDR_LOWER(0));
   const auto *push = static_cast<const uint32_t *>(nvk_stream_map(root + nvk_probe_root_push(), 32));
   if (!push) {
      error("a dispatch without push constants");
      return;
   }
   const auto address = [push](unsigned i) { return (uint64_t)push[i + 1] << 32 | push[i]; };
   const auto fills = [&](uint64_t dst, uint32_t value, uint64_t bytes) {
      return address(0) == dst && push[2] == value && push[3] == bytes;
   };
   if (inside_) {
      if (fills(submitted_.front().marker, 2 * submitted_.front().value + 1, 4)) {
         submitted_.pop_front();
         inside_ = false;
      }
      return;
   }
   ++clock_;
   gpu_.transfers++;
   const Copy &c = submitted_.front();
   if (c.marker ? !fills(c.marker, 2 * c.value, 4) :
       c.kind == Transfer::FillBuffer ? !fills(c.dst, c.value, c.bytes) :
       address(0) != c.src || (c.kind == Transfer::CopyBuffer && (address(2) != c.dst || push[4] != c.bytes))) {
      error("a transfer starts out of order or with stale constants");
      return;
   }
   perform(c);
   inside_ = c.marker != 0;
   if (!inside_)
      submitted_.pop_front();
}

/* The part of an image at one end of a launch. False if there only is memory. */
bool
StreamCheck::find_box(const StreamCopy &c, bool target, Box *box)
{
   const bool linear = target ? c.dst_linear : c.src_linear;
   const StreamCopy::Blocks &b = target ? c.dst_blocks : c.src_blocks;
   const uint64_t address = target ? c.dst : c.src;
   nvk_probe_level level = {};
   const bool found = any_image([&](VkImage image) {
      if (!nvk_probe_image_level(image, address, &level) || level.linear != linear)
         return false;
      box->image = nvk_probe_image_address(image);
      return linear || (!level.offset && level.blocks == b.size && level.row_stride == b.width * c.element_bytes &&
                        level.height == b.height && level.depth == b.depth && level.element_bytes == c.element_bytes);
   });
   if (!found) {
      if (!linear)
         error("the copy engine %s blocks which are no level of an image", target ? "writes to" : "reads");
      return false;
   }
   if (level.element_bytes != 4 || level.depth != 1) {
      error("a copy of texels with %u bytes in %u slices", level.element_bytes, level.depth);
      return false;
   }
   box->level = level.level;
   box->layer = level.layer;
   box->x = linear ? uint32_t(level.offset % level.row_stride) / 4 : b.x;
   box->y = linear ? uint32_t(level.offset / level.row_stride) : b.y;
   box->width = c.dst_line_bytes / 4;
   box->height = c.lines;
   if (box->x + box->width > level.row_stride / 4 || box->y + box->height > level.height)
      error("the copy engine leaves level %u of an image", level.level);
   return true;
}

/* What the driver has the copy engine do. Memory gets its new contents from
 * the model. */
void
StreamCheck::copy_seen(const StreamCopy &c)
{
   if (failed() || inside_)
      return;
   gpu_.launches++;
   ++clock_;
   if (c.waits)
      copies_ordered_ = clock_;
   if (!c.whole)
      error("the copy engine takes elements apart");
   engine_ = true;
   Box from = {}, to = {};
   const bool image_from = !c.fills && find_box(c, false, &from), image_to = find_box(c, true, &to);
   const auto bytes = [&c](uint32_t pitch, uint32_t line) { return uint64_t(pitch) * (c.lines - 1) + line; };
   if (failed()) {
      /* There is nothing to be learned from the rest. */
   } else if (!image_from && !image_to) {
      if (!c.fills)
         read_linear(c.src, bytes(c.src_pitch, c.src_line_bytes), "a copy");
      write_linear(c.dst, bytes(c.dst_pitch, c.dst_line_bytes), "a copy");
   } else if (c.fills) {
      error("the copy engine fills an image");
   } else {
      Copy copy = {image_from && image_to ? Transfer::ImageToImage : image_to ? Transfer::BufferToImage : Transfer::ImageToBuffer};
      copy.src = image_from ? 0 : c.src;
      copy.dst = image_to ? 0 : c.dst;
      copy.row_bytes = c.dst_line_bytes;
      copy.row_pitch = image_from ? c.dst_pitch : c.src_pitch;
      copy.rows = c.lines;
      copy.bytes = bytes(copy.row_pitch, copy.row_bytes);
      copy.boxes = {{from, to}};
      perform(copy);
   }
   engine_ = false;
}

/* Moves the contents of the real memory and of the texels which stand for
 * those of images. */
void
StreamCheck::perform(const Copy &c)
{
   const uint32_t *src = nullptr;
   uint32_t *dst = nullptr;
   if (c.src) {
      read_linear(c.src, c.bytes, "a transfer");
      src = static_cast<const uint32_t *>(nvk_stream_map(c.src, c.bytes));
   }
   if (c.dst) {
      write_linear(c.dst, c.bytes, "a transfer");
      dst = static_cast<uint32_t *>(nvk_stream_map(c.dst, c.bytes));
   }
   if ((c.src && !src) || (c.dst && !dst)) {
      error("a transfer %s unmapped memory", dst || !c.dst ? "reads" : "writes");
      return;
   }
   if (c.boxes.empty()) {
      if (src)
         memmove(dst, src, c.bytes);
      else
         std::fill_n(dst, c.bytes / 4, c.value);
      return;
   }
   for (const auto &[from, to] : c.boxes) {
      if (from.image)
         read_box(from);
      if (to.image)
         write_box(to);
      if (failed())
         return;
      if (c.kind == Transfer::Blit) {
         blit(from, to);
         gpu_.other_blits++;
         continue;
      }
      /* Both may be the same level, which may have to grow first. */
      if (from.image)
         texels(from, from.y + from.height);
      uint32_t pitch = c.row_pitch / 4, source_pitch = pitch;
      if (to.image) {
         dst = texels(to, to.y + to.height) + to.y * ROW + to.x;
         pitch = ROW;
      }
      if (from.image) {
         src = texels(from, 0) + from.y * ROW + from.x;
         source_pitch = ROW;
      }
      const uint32_t width = to.image ? to.width : from.width, height = to.image ? to.height : from.height;
      for (uint32_t y = 0; y < height; y++)
         memcpy(dst + y * pitch, src + y * source_pitch, width * 4);
   }
   gpu_.uploads += c.kind == Transfer::BufferToImage;
}

/* Where the bytes of a target's texel come from, if not from one of the source */
enum : int { KEPT = -1, ONES = -2 };

void
StreamCheck::blit(const Box &from, const Box &to, unsigned turns, const int *bytes)
{
   /* Both may be the same level, which may have to grow first. */
   texels(from, from.y + from.height);
   uint32_t *const out = texels(to, to.y + to.height);
   const uint32_t *const in = texels(from, 0);
   for (uint32_t y = 0; y < to.height; y++) {
      for (uint32_t x = 0; x < to.width; x++) {
         const auto [sx, sy] = blit_source(turns, x, y, to.width, to.height, from.width, from.height);
         const uint32_t texel = in[(from.y + sy) * ROW + from.x + sx];
         uint32_t &old = out[(to.y + y) * ROW + to.x + x], made = 0;
         for (unsigned i = 0; bytes && i < 4; i++)
            made |= ((bytes[i] == KEPT ? old >> 8 * i : bytes[i] == ONES ? 0xff : texel >> 8 * bytes[i]) & 0xff) << 8 * i;
         old = bytes ? made : texel;
      }
   }
}

bool
StreamCheck::overlap(const Box &a, const Box &b)
{
   return a.image == b.image && a.level == b.level && a.layer == b.layer && a.x < b.x + b.width && b.x < a.x + a.width &&
          a.y < b.y + b.height && b.y < a.y + a.height;
}

uint32_t *
StreamCheck::texels(const Box &box, uint32_t rows)
{
   HOST_CHECK(box.x + box.width <= ROW);
   auto &level = texels_[{box.image, box.level, box.layer}];
   if (level.size() < rows * ROW)
      level.resize(rows * ROW, UNKNOWN);
   return level.data();
}

/* ------------------------------------------------------------------ */
/* What the GPU reads and writes                                        */

void
StreamCheck::read_linear(uint64_t address, uint64_t bytes, const char *what)
{
   for (const Range &w : writes_) {
      if (address < w.end && w.begin < address + bytes && busy(w.by))
         error("%s reads memory which a copy may still be writing", what);
   }
   reads_.push_back({address, address + bytes, access()});
}

void
StreamCheck::write_linear(uint64_t address, uint64_t bytes, const char *what)
{
   for (const auto *list : {&writes_, &reads_}) {
      for (const Range &r : *list) {
         if (address < r.end && r.begin < address + bytes && busy(r.by))
            error("%s writes memory which something before it may still %s", what, list == &reads_ ? "read" : "write");
      }
   }
   writes_.push_back({address, address + bytes, access()});
}

/* One subresource can be read and written in several places at a time. Only
 * shaders have a cache for texels. */
void
StreamCheck::read_box(const Box &box)
{
   const auto drawn = surface_drawn_.find(box.image);
   if (drawn != surface_drawn_.end() && (drawn->second > idle_ || (!engine_ && drawn->second > texels_invalidated_)))
      error("a copy reads an image without waiting for the draw which wrote it");
   for (const Box &w : box_writes_)
      if (overlap(w, box) && (!engine_ || busy(w.by)))
         error("a copy reads texels without waiting for the copy which wrote them");
   box_reads_.push_back(box);
   box_reads_.back().by = access();
}

void
StreamCheck::write_box(Box box)
{
   const auto drawn = surface_drawn_.find(box.image), read = surface_read_.find(box.image);
   if (drawn != surface_drawn_.end() && drawn->second > idle_)
      error("a copy writes to an image which a draw before may still be writing");
   if (read != surface_read_.end() && read->second > idle_)
      error("a copy writes to an image which a draw before may still sample");
   for (const auto *list : {&box_writes_, &box_reads_}) {
      for (const Box &b : *list)
         if (busy(b.by) && overlap(b, box))
            error("a copy writes texels which a copy before may still %s", list == &box_reads_ ? "read" : "write");
   }
   box.by = access();
   surface_written_[box.image] = box.by.clock;
   box_writes_.push_back(box);
}

void
StreamCheck::read_surface(uint64_t address, const char *what)
{
   const auto written = surface_written_.find(address);
   if (written != surface_written_.end() && (written->second > idle_ || written->second > texels_invalidated_))
      error("%s: sampled without waiting for the last write", what);
   for (const Box &b : box_writes_)
      if (b.image == address && b.by.flying)
         error("%s: sampled while the copy engine may still write to it", what);
   sampled_.push_back(address);
}

void
StreamCheck::write_surface(uint64_t address, const char *what, bool known)
{
   const auto read = surface_read_.find(address);
   if (read != surface_read_.end() && read->second > idle_)
      error("%s: written while a draw before may still sample it", what);
   for (const auto *list : {&box_writes_, &box_reads_}) {
      for (const Box &b : *list)
         if (b.image == address && busy(b.by))
            error("%s: written while a copy may still %s it", what, list == &box_reads_ ? "read" : "write");
   }
   surface_written_[address] = surface_drawn_[address] = ++clock_;
   if (!known) texels_.erase({address, 0, 0});
}

void
SurfaceHistory::add(unsigned plane, uint32_t word)
{
   uint64_t &h = value[plane];
   h = (h ^ word) * 1099511628211u;
   h ^= h >> 32;
   h |= !h;
}

void
SurfaceHistory::clear(unsigned plane, const uint32_t *words, unsigned count, const Part *part)
{
   if (!part)
      value[plane] = 14695981039346656037u;
   else if (!value[plane])
      return;
   else
      for (uint32_t edge : {part->left, part->top, part->right, part->bottom}) add(plane, edge);
   for (unsigned i = 0; i < count; i++) add(plane, words[i]);
}

void
SurfaceHistory::draw(unsigned number)
{
   for (unsigned plane = 0; plane < 2; plane++)
      if (value[plane]) add(plane, ~number);
}

bool
StreamCheck::clears_all(uint32_t v)
{
   const uint32_t control = reg(NVB197_SET_CLEAR_SURFACE_CONTROL);
   if (NVVAL_GET(control, NVB197, SET_CLEAR_SURFACE_CONTROL, USE_SCISSOR0) ||
       NVVAL_GET(control, NVB197, SET_CLEAR_SURFACE_CONTROL, USE_VIEWPORT_CLIP0))
      error("a clear is cut to the %s", NVVAL_GET(control, NVB197, SET_CLEAR_SURFACE_CONTROL, USE_SCISSOR0) ? "scissor" : "viewport");
   const bool rectangle = NVVAL_GET(control, NVB197, SET_CLEAR_SURFACE_CONTROL, USE_CLEAR_RECT);
   const bool first = !NVVAL_GET(v, NVB197, CLEAR_SURFACE, RT_ARRAY_INDEX); /* Direct3D clears all layers alike. */
   bool all = true;
   const auto surface = [&](uint64_t address, uint32_t width, uint32_t height, const char *what, unsigned plane,
                            const uint32_t *words, unsigned count) {
      if (const auto size = sizes_.find(address); size != sizes_.end()) {
         if (size->second.first > width || size->second.second > height)
            error("a clear of %s with %ux%u, which has %ux%u", what, width, height, size->second.first, size->second.second);
         std::tie(width, height) = size->second;
      }
      const auto range = [&](uint32_t size, uint32_t clip, uint32_t edges) {
         uint32_t from = clip & 0xffff, to = std::min(size, (clip & 0xffff) + (clip >> 16));
         if (rectangle) {
            from = std::max(from, edges & 0xffff);
            to = std::min(to, edges >> 16);
         }
         return std::make_pair(from, to);
      };
      const auto x = range(width, reg(NVB197_SET_SURFACE_CLIP_HORIZONTAL), reg(NVB197_SET_CLEAR_RECT_HORIZONTAL));
      const auto y = range(height, reg(NVB197_SET_SURFACE_CLIP_VERTICAL), reg(NVB197_SET_CLEAR_RECT_VERTICAL));
      const SurfaceHistory::Part part = {x.first, y.first, x.second, y.second};
      if (x.first >= x.second || y.first >= y.second)
         error("a clear of nothing: %u..%u x %u..%u", x.first, x.second, y.first, y.second);
      const bool whole = !x.first && !y.first && x.second == width && y.second == height;
      if (first)
         histories_[address].clear(plane, words, count, whole ? nullptr : &part);
      if (whole)
         return;
      all = false;
      if (!first)
         return;
      log("partial clear of %s %ux%u in %u..%u x %u..%u to", what, width, height, x.first, x.second, y.first, y.second);
      for (unsigned i = 0; i < count; i++) log(" %x", words[i]);
      log("\n");
   };
   if (NVVAL_GET(v, NVB197, CLEAR_SURFACE, R_ENABLE)) {
      const unsigned i = NVVAL_GET(v, NVB197, CLEAR_SURFACE, MRT_SELECT);
      uint32_t color[4];
      for (unsigned c = 0; c < 4; c++) color[c] = reg(NVB197_SET_COLOR_CLEAR_VALUE(c));
      surface(model_->address3d(NVB197_SET_COLOR_TARGET_A(i)), reg(NVB197_SET_COLOR_TARGET_WIDTH(i)),
              reg(NVB197_SET_COLOR_TARGET_HEIGHT(i)), "a target", 0, color, 4);
   }
   const uint32_t depth = reg(NVB197_SET_Z_CLEAR_VALUE), stencil = reg(NVB197_SET_STENCIL_CLEAR_VALUE);
   const uint32_t width = reg(NVB197_SET_ZT_SIZE_A), height = reg(NVB197_SET_ZT_SIZE_B);
   if (NVVAL_GET(v, NVB197, CLEAR_SURFACE, Z_ENABLE))
      surface(model_->address3d(NVB197_SET_ZT_A), width, height, "depth", 0, &depth, 1);
   if (NVVAL_GET(v, NVB197, CLEAR_SURFACE, STENCIL_ENABLE))
      surface(model_->address3d(NVB197_SET_ZT_A), width, height, "stencil", 1, &stencil, 1);
   return all;
}

void
StreamCheck::same_history(uint64_t address, const SurfaceHistory &want, const char *what, unsigned i)
{
   const SurfaceHistory &have = histories_[address];
   for (unsigned plane = 0; plane < 2; plane++)
      if (want.value[plane] && want.value[plane] != have.value[plane])
         error("%s %u: not all clears and draws which Direct3D asked for have been before, or others%s", what, i,
               plane ? ", of its stencil" : "");
}

bool
StreamCheck::same(uint64_t image, uint32_t level, uint32_t layer, const Level &want, const char *what)
{
   const auto found = texels_.find({image, level, layer});
   for (uint32_t y = 0; y < want.height; y++) {
      const uint32_t *row = &want.texels[y * want.width];
      const bool there = found != texels_.end() && found->second.size() >= (y + 1) * ROW;
      const uint32_t *gpu = there ? &found->second[y * ROW] : nullptr;
      if (there && !memcmp(gpu, row, want.width * 4))
         continue;
      for (uint32_t x = 0; x < want.width; x++) {
         const uint32_t have = there ? gpu[x] : UNKNOWN;
         if (row[x] == UNKNOWN || row[x] == have)
            continue;
         error("%s: level %u layer %u has update %u word %u at %u, %u, Direct3D wrote update %u word %u", what, level, layer,
               have >> 14, have & 0x3fff, x, y, row[x] >> 14, row[x] & 0x3fff);
         return false;
      }
   }
   return true;
}

bool
StreamCheck::same(uint64_t address, const Bytes &want, const char *what, unsigned slot)
{
   const auto *gpu = static_cast<const uint32_t *>(nvk_stream_map(address, want.bytes));
   if (!gpu) {
      error("%s %u: %" PRIx64 " is not mapped", what, slot, address);
      return false;
   }
   const uint32_t *cpu = want.data->data() + want.offset / 4;
   if (!memcmp(gpu, cpu, want.bytes))
      return true;
   uint32_t i = 0;
   while (gpu[i] == cpu[i])
      i++;
   error("%s %u: word %u of %u is update %u word %u, Direct3D wrote update %u word %u", what, slot, i, want.bytes / 4,
         gpu[i] >> 14, gpu[i] & 0x3fff, cpu[i] >> 14, cpu[i] & 0x3fff);
   return false;
}

/* SRV slots of a stage which a shader finds through a handle in the root
 * table. A tree without direct bindings has none. */
template<typename D, typename = void> struct DirectSrvs {
   static uint32_t of(const D *) { return 0; }
};
template<typename D> struct DirectSrvs<D, std::void_t<decltype(D::directSrvs)>> {
   static uint32_t of(const D *dev) { return dev->directSrvs; }
};

static bool
from_uam(const nvk_probe_shader &shader)
{
   return compiled_by_uam(nvk_probe_shader_handle(&shader));
}

void
StreamCheck::root_reads(const nvk_probe_shader &shader, const std::function<void(uint32_t offset, uint32_t bytes)> &read)
{
   if (from_uam(shader) ? !stream_code_root_reads(shader, read) : !stream_root_reads(shader, read))
      error("a shader has no %s", from_uam(shader) ? "code" : "listing");
}

/* The numbering is written out once more instead of using the driver's. */
StreamCheck::SlotWord
StreamCheck::slot_word(const tgd3d::Device *dev, const nvk_probe_shader &shader, unsigned stage, Slot kind, unsigned slot)
{
   const uint32_t direct = DirectSrvs<tgd3d::Device>::of(dev);
   uint32_t word, set = 1, binding;
   bool read = false;
   if (direct && (kind == Slot::Sampler || slot < direct)) {
      const uint32_t handle = stage * (16 + direct) + (kind == Slot::Sampler ? 15 - slot : 16 + slot);
      const uint32_t at = nvk_probe_root_dynamic_buffer(0, 0) + 4 * handle;
      word = bindings_->root_word(shader.group, at);
      root_reads(shader, [&](uint32_t offset, uint32_t bytes) { read |= offset < at + 4 && at < offset + bytes; });
      /* tgd3d keeps all handles current for UAM's shaders. */
      if (read && !from_uam(shader) && !nvk_probe_root_read_known(&shader, at, 4))
         error("a shader reads handle %u behind the driver's back", handle);
      handles_.push_back(at);
      gpu_.handles++;
   } else {
      if (kind == Slot::Sampler)
         binding = stage * 144 + slot;
      else if (direct)
         set = 2, binding = stage * 256 + (kind == Slot::Image ? 128 : 0) + slot;
      else if (kind == Slot::Image)
         binding = stage * 144 + 16 + slot;
      else
         set = 2, binding = stage * 128 + slot;
      /* The compiler may have dropped all reads. The driver then does not say
       * where the set is. */
      read = bindings_->reads_set(shader, set);
      word = read ? bindings_->set_word(shader, set, nvk_probe_binding_offset(dev->setLayouts[set], binding, 0)) : 0;
      gpu_.descriptors++;
   }
   return {kind == Slot::Sampler ? word >> 20 : word & 0xfffff, read};
}

void
StreamCheck::slots_done(const tgd3d::Device *dev, const nvk_probe_shader &shader, const char *name)
{
   /* Without direct bindings the place of the handles is for dynamic buffers. */
   const bool direct = DirectSrvs<tgd3d::Device>::of(dev), uam = from_uam(shader);
   const uint32_t begin = nvk_probe_root_dynamic_buffer(0, 0), end = begin + (direct ? 4 * 256 : 0);
   const std::string wrong = stream_handles_wrong(shader, uam, begin, end, handles_);
   if (!wrong.empty())
      error("%s: %s", name, wrong.c_str());
   shaders_[uam].all += direct;
   shaders_[uam].bare += direct && handles_.empty();
   handles_.clear();
}

const uint32_t *
StreamCheck::texture_header(uint32_t index, const char *what)
{
   const uint64_t address = model_->address3d(NVB197_SET_TEX_HEADER_POOL_A) + index * 32ull;
   const auto *h = static_cast<const uint32_t *>(nvk_stream_map(address, 32));
   if (!h)
      error("%s: texture header %u is not mapped", what, index);
   return h;
}

const uint32_t *
StreamCheck::sampler_header(uint32_t index)
{
   const uint64_t address = model_->address3d(NVB197_SET_TEX_SAMPLER_POOL_A) + index * 32ull;
   const auto *h = static_cast<const uint32_t *>(nvk_stream_map(address, 32));
   if (!h)
      error("sampler header %u is not mapped", index);
   return h;
}

/* Everything a draw or clear depends on by value. Addresses are left out:
 * what they point to has been checked, and where things lie may differ. */
struct StateMethod { uint16_t method; bool compiler, clear; int8_t stream; };
static const std::vector<StateMethod> &
state_methods()
{
   static const std::vector<StateMethod> methods = [] {
      std::vector<StateMethod> v;
      for (uint32_t m = 0x100; m < NVB197_SET_MME_SHADOW_SCRATCH(0); m += 4) {
         if (!stream_is_state(m) || stream_is_address(m) || stream_is_address(m - 4))
            continue;
         bool program = false, registers = false;
         for (unsigned j = 0; j < 6; j++) {
            program |= m == NVB197_SET_PIPELINE_PROGRAM(j);
            registers |= m == NVB197_SET_PIPELINE_REGISTER_COUNT(j);
         }
         /* Checked at each clear. */
         const bool clear = (m >= NVB197_SET_COLOR_CLEAR_VALUE(0) && m <= NVB197_SET_COLOR_CLEAR_VALUE(3)) ||
                            m == NVB197_SET_Z_CLEAR_VALUE || m == NVB197_SET_STENCIL_CLEAR_VALUE ||
                            m == NVB197_SET_CLEAR_RECT_HORIZONTAL || m == NVB197_SET_CLEAR_RECT_VERTICAL;
         int stream = -1;
         for (int j = 0; j < 32; j++) {
            if (m == NVB197_SET_VERTEX_STREAM_A_FORMAT(j) || m == NVB197_SET_VERTEX_STREAM_A_FREQUENCY(j) ||
                m == NVB197_SET_VERTEX_STREAM_INSTANCE_A(j))
               stream = j;
         }
         if (!program)
            v.push_back({uint16_t(m), registers, clear, int8_t(stream)});
      }
      return v;
   }();
   return methods;
}

/* ------------------------------------------------------------------ */
/* Blits which are draws                                                */

/* The programs with which a driver draws them, by the number of quarter turns.
 * In a pass of its own they learn from the numbers of the draw, from the image
 * and from a constant buffer what to read; older ones have none of these. In
 * one of NVK's there are a view of that and push constants. */
struct BlitPrograms { VkShaderEXT vertex[4], pixel; };
template<typename Device> static auto own_programs(const Device *dev, int) -> decltype(void(dev->blitPrograms.pixel.handle), BlitPrograms())
{
   const auto &p = dev->blitPrograms;
   return {{p.vertex[0].handle, p.vertex[1].handle, p.vertex[2].handle, p.vertex[3].handle}, p.pixel.handle};
}
template<typename Device> static BlitPrograms own_programs(const Device *, long) { return {}; }
template<typename Device> static auto blit_layout(const Device *dev, int) -> decltype(VkDescriptorSetLayout(dev->blitSetLayout))
{
   return dev->blitSetLayout ? dev->blitSetLayout : dev->setLayouts[1];
}
template<typename Device> static VkDescriptorSetLayout blit_layout(const Device *dev, long) { return dev->setLayouts[1]; }

/* Is this what one blit has of its own, or what depends on how it is drawn?
 * Its depth is on the near plane, where it makes no difference how that clips,
 * and goes nowhere after that. Nobody asks for the side from which the triangle
 * is seen, for how lines would look, or for the layers of a target which is not
 * there. */
static bool
differs_for_blits(uint32_t m)
{
   const auto within = [m](uint32_t first, uint32_t last) { return m >= first && m <= last; };
   return within(NVB197_SET_COLOR_TARGET_A(0), NVB197_SET_COLOR_TARGET_LAYER(0)) ||
          within(NVB197_SET_VIEWPORT_SCALE_X(0), NVB197_SET_VIEWPORT_SCALE_X(1) - 4) ||
          within(NVB197_SET_VIEWPORT_CLIP_HORIZONTAL(0), NVB197_SET_VIEWPORT_CLIP_HORIZONTAL(1) - 4) ||
          within(NVB197_SET_SCISSOR_HORIZONTAL(0), NVB197_SET_SCISSOR_VERTICAL(0)) ||
          within(NVB197_SET_SURFACE_CLIP_HORIZONTAL, NVB197_SET_SURFACE_CLIP_VERTICAL) ||
          m == NVB197_SET_CT_WRITE(0) || m == NVB197_SET_GLOBAL_BASE_INSTANCE_INDEX || m == NVB197_SET_RT_LAYER ||
          m == NVB197_SET_VIEWPORT_CLIP_CONTROL || within(NVB197_SET_POLY_OFFSET_POINT, NVB197_SET_POLY_OFFSET_FILL) ||
          m == NVB197_SET_DEPTH_BIAS_CONTROL || m == NVB197_SET_DEPTH_BIAS || m == NVB197_SET_SLOPE_SCALE_DEPTH_BIAS ||
          m == NVB197_SET_DEPTH_BIAS_CLAMP || m == NVB197_OGL_SET_FRONT_FACE || m == NVB197_SET_MME_SHADOW_RAM_CONTROL ||
          m == NVB197_SET_LINE_MULTISAMPLE_OVERRIDE || m == NVB197_SET_ANTI_ALIASED_LINE ||
          (within(NVB197_SET_COLOR_TARGET_A(1), NVB197_SET_COLOR_TARGET_LAYER(7)) &&
           (m - NVB197_SET_COLOR_TARGET_A(0)) % 64 == NVB197_SET_COLOR_TARGET_THIRD_DIMENSION(0) - NVB197_SET_COLOR_TARGET_A(0));
}

/* The driver's own blits have the same state, whatever the draws before had. */
void
StreamCheck::blit_state()
{
   for (const StateMethod &m : state_methods()) {
      if (m.stream >= 0 || m.compiler || m.clear || differs_for_blits(m.method) || !model_->matters(m.method, false))
         continue;
      const uint32_t v = reg(m.method);
      const auto [known, first] = blit_state_.emplace(m.method, v);
      if (model_->leftover3d(m.method))
         error("a blit relies on what an earlier command buffer left in %s", stream_method_name(m.method));
      else if (!first && known->second != v)
         error("a blit with %x in %s, where others have %x", v, stream_method_name(m.method), known->second);
   }
}

/* The model only knows bytes: what a sampler makes of them has to be what the
 * target stores, but it may be in another order. */
void
StreamCheck::blit_bytes(const uint32_t *h, int bytes[4])
{
   const uint32_t format = NVVAL_GET(reg(NVB197_SET_COLOR_TARGET_FORMAT(0)), NVB197, SET_COLOR_TARGET_FORMAT, V);
   const bool encodes = format == NVB197_SET_COLOR_TARGET_FORMAT_V_A8BL8GL8RL8 || format == NVB197_SET_COLOR_TARGET_FORMAT_V_A8RL8GL8BL8;
   const bool reversed = format == NVB197_SET_COLOR_TARGET_FORMAT_V_A8R8G8B8 || format == NVB197_SET_COLOR_TARGET_FORMAT_V_A8RL8GL8BL8;
   if (!encodes && !reversed && format != NVB197_SET_COLOR_TARGET_FORMAT_V_A8B8G8R8)
      error("a blit to format %x", format);
   if (NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, COMPONENTS) != NVB197_TEXHEAD_BL_COMPONENTS_SIZES_A8B8G8R8 ||
       NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, R_DATA_TYPE) != NVB197_TEXHEAD_BL_R_DATA_TYPE_NUM_UNORM ||
       NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, S_R_G_B_CONVERSION) != encodes)
      error("a blit from texels like %x to format %x", h[0], format);
   const uint32_t channels[4] = {
      (uint32_t)NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, X_SOURCE), (uint32_t)NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, Y_SOURCE),
      (uint32_t)NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, Z_SOURCE), (uint32_t)NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, W_SOURCE)};
   for (unsigned c = 0; c < 4; c++) {
      const bool written = reg(NVB197_SET_CT_WRITE(0)) >> 4 * c & 1, one = channels[c] >= NVB197_TEXHEAD_BL_X_SOURCE_IN_ONE_INT;
      if (written && channels[c] < NVB197_TEXHEAD_BL_X_SOURCE_IN_R)
         error("a blit leaves channel %u empty", c);
      bytes[reversed && c < 3 ? 2 - c : c] = !written ? int(KEPT) : one ? int(ONES) : int(channels[c] - NVB197_TEXHEAD_BL_X_SOURCE_IN_R);
   }
}

/* If the draw is a blit, looks at all it depends on, and does it. */
bool
StreamCheck::blit_seen(const StreamDraw &d)
{
   const tgd3d::Device *dev = driver();
   const auto enabled = [this](unsigned stage) { return NVVAL_GET(reg(NVB197_SET_PIPELINE_SHADER(stage)), NVB197, SET_PIPELINE_SHADER, ENABLE); };
   if (!dev || !enabled(5))
      return false;
   const BlitPrograms programs[2] = {own_programs(dev, 0),
                                     {{dev->blitVertex[0], dev->blitVertex[1], dev->blitVertex[2], dev->blitVertex[3]}, dev->blitFragment}};
   const auto bound = [this](VkShaderEXT shader, unsigned stage) {
      return shader && nvk_probe_shader_object(shader).program == reg(NVB197_SET_PIPELINE_PROGRAM(stage));
   };
   const bool own = bound(programs[0].pixel, 5);
   if (!own && !bound(programs[1].pixel, 5))
      return false;
   const BlitPrograms &used = programs[!own];
   unsigned turns = 0;
   while (turns < 4 && !bound(used.vertex[turns], 1)) turns++;
   if (turns == 4 || !enabled(1) || enabled(0) || enabled(2) || enabled(3) || enabled(4)) {
      error("a blit with other shaders than its own");
      return true;
   }
   const nvk_probe_shader vs = nvk_probe_shader_object(used.vertex[turns]), ps = nvk_probe_shader_object(used.pixel);
   for (const nvk_probe_shader *s : {&vs, &ps}) {
      if (reg(NVB197_SET_PIPELINE_REGISTER_COUNT(s == &vs ? 1 : 5)) != s->registers)
         error("a shader of a blit does not have %u registers", s->registers);
      bindings_->check_data(*s);
   }

   /* Nothing may come between what the draw covers and what it writes. */
   static const struct { uint32_t method, value; } plain[] = {
      {NVB197_SET_RASTER_ENABLE, 1}, {NVB197_SET_STREAM_OUTPUT, 0}, {NVB197_SET_ZT_SELECT, 0}, {NVB197_SET_BLEND(0), 0},
      {NVB197_SET_LOGIC_OP, 0}, {NVB197_SET_ALPHA_TEST, 0}, {NVB197_SET_ANTI_ALIAS_ALPHA_CONTROL, 0},
      {NVB197_OGL_SET_CULL, 0}, {NVB197_SET_FRONT_POLYGON_MODE, NVB197_SET_FRONT_POLYGON_MODE_V_FILL},
      {NVB197_SET_BACK_POLYGON_MODE, NVB197_SET_FRONT_POLYGON_MODE_V_FILL}, {NVB197_SET_SAMPLE_MASK_X0_Y0, 0xffff},
      {NVB197_SET_SCISSOR_ENABLE(0), 1}, {NVB197_SET_GLOBAL_BASE_VERTEX_INDEX, 0}, {NVB197_SET_COLOR_TARGET_LAYER(0), 0},
   };
   for (const auto &p : plain)
      if (reg(p.method) != p.value)
         error("a blit with %x in %s", reg(p.method), stream_method_name(p.method));
   if ((reg(NVB197_SET_CT_SELECT) & 0x7f) != 1) /* one, which is the first */
      error("a blit to targets %x", reg(NVB197_SET_CT_SELECT));
   if (model_->matters(NVB197_SET_VERTEX_ID_BASE, false) && reg(NVB197_SET_VERTEX_ID_BASE))
      error("a blit numbers its vertices from %x", reg(NVB197_SET_VERTEX_ID_BASE));
   if (d.indexed || d.count != 3 || d.topology != NVB197_BEGIN_OP_TRIANGLES || (own ? d.first & 3 : d.first || d.instances != 1))
      error("a blit with %u vertices from %u, %u instances, topology %x", d.count, d.first, d.instances, d.topology);

   /* To where: the triangle covers the viewport, if nothing else cuts it. */
   const auto real = [](uint32_t word) { float f; memcpy(&f, &word, 4); return f; };
   uint32_t to[2], size[2];
   for (unsigned y = 0; y < 2; y++) {
      const float half = real(reg(NVB197_SET_VIEWPORT_SCALE_X(0) + 4 * y)), middle = real(reg(NVB197_SET_VIEWPORT_OFFSET_X(0) + 4 * y));
      const uint32_t scissor = reg(NVB197_SET_SCISSOR_HORIZONTAL(0) + 4 * y), clip = reg(NVB197_SET_SURFACE_CLIP_HORIZONTAL + 4 * y),
                     window = reg(NVB197_SET_VIEWPORT_CLIP_HORIZONTAL(0) + 4 * y), surface = reg(NVB197_SET_COLOR_TARGET_WIDTH(0) + 4 * y);
      to[y] = uint32_t(middle - half);
      size[y] = uint32_t(2 * half);
      const uint32_t end = to[y] + size[y];
      if (to[y] != middle - half || !size[y] || size[y] != 2 * half)
         error("a blit to %f around %f", 2 * half, middle);
      if (to[y] < (scissor & 0xffff) || end > scissor >> 16 || to[y] < (clip & 0xffff) || end > (clip & 0xffff) + (clip >> 16) ||
          to[y] < (window & 0xffff) || end > (window & 0xffff) + (window >> 16) || end > surface)
         error("a blit to %u..%u is cut by %x, %x, %x or %u", to[y], end, scissor, clip, window, surface);
   }
   const uint64_t target = model_->address3d(NVB197_SET_COLOR_TARGET_A(0)), pitch = uint64_t(reg(NVB197_SET_COLOR_TARGET_ARRAY_PITCH(0))) << 2;
   nvk_probe_level out = {};
   uint64_t image = 0;
   const auto find = [&](uint64_t address, nvk_probe_level *level) {
      return any_image([&](VkImage i) {
         image = nvk_probe_image_address(i);
         return nvk_probe_image_level(i, address, level) && !level->offset && !level->linear && level->depth == 1;
      });
   };
   if (!find(target, &out) || ((reg(NVB197_SET_COLOR_TARGET_MEMORY(0)) ^ out.blocks) & 0xff0) || out.element_bytes != 4 ||
       reg(NVB197_SET_COLOR_TARGET_WIDTH(0)) * 4 > out.row_stride || to[1] + size[1] > out.height)
      error("a blit to what is no level of an image");
   const uint64_t written = image;
   for (uint32_t n = 1; n < d.instances && !failed(); n++) {
      nvk_probe_level next = {};
      if (!find(target + n * pitch, &next) || image != written || next.level != out.level || next.layer != out.layer + n)
         error("instance %u of a blit is for another layer", n);
   }
   if (d.instances > 1 && (reg(NVB197_SET_COLOR_TARGET_THIRD_DIMENSION(0)) < d.instances ||
                           !NVVAL_GET(reg(NVB197_SET_RT_LAYER), NVB197, SET_RT_LAYER, CONTROL)))
      error("a blit to %u layers of %u", d.instances, reg(NVB197_SET_COLOR_TARGET_THIRD_DIMENSION(0)));

   /* From where */
   uint32_t texture, sampler;
   if (own) {
      const SlotWord image_slot = slot_word(dev, ps, 2, Slot::Image, 0), sampler_slot = slot_word(dev, ps, 2, Slot::Sampler, 0);
      texture = image_slot.index;
      sampler = sampler_slot.index;
      slots_done(dev, ps, "a blit");
   } else {
      const auto word = [&](uint32_t binding) { return bindings_->set_word(ps, 1, nvk_probe_binding_offset(blit_layout(dev, 0), binding, 0)); };
      texture = word(2 * 144 + 16) & 0xfffff;
      sampler = word(2 * 144) >> 20;
   }
   const uint32_t *const h = texture_header(texture, "a blit"), *const s = sampler_header(sampler);
   float region[4] = {};
   if (own) {
      const StreamUbo u = bindings_->ubo(vs, dev->setLayouts[0], 0, 0);
      const void *data = u.read && u.size >= sizeof(region) ? nvk_stream_map(u.address, sizeof(region)) : nullptr;
      if (data) {
         memcpy(region, data, sizeof(region));
         read_linear(u.address, sizeof(region), "a blit");
         auto &cached = cached_constants_[u.address];
         uint32_t first;
         memcpy(&first, region, 4);
         if (cached.first > constants_invalidated_ && cached.second != first)
            error("the constant cache may still hold something else than what a blit has there");
         cached = {clock_, first};
      } else {
         error("a blit without its constant buffer");
      }
   } else {
      for (unsigned i = 0; i < 4; i++) region[i] = real(bindings_->root_word(vs.group, nvk_probe_root_push() + 4 * i));
   }
   if (!bindings_->error.empty())
      error("%s", bindings_->error.c_str());
   if (failed())
      return true;
   const uint64_t source = (uint64_t)NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, ADDRESS_BITS47TO32) << 32 |
                           (uint64_t)NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, ADDRESS_BITS31TO9) << 9;
   const uint32_t lod = own ? d.first >> 2 : 0, level = NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, RES_VIEW_MIN_MIP_LEVEL) + lod;
   const uint32_t layers = NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, DEPTH_MINUS_ONE) + 1, start = reg(NVB197_SET_GLOBAL_BASE_INSTANCE_INDEX);
   nvk_probe_level in = {};
   if (!find(source, &in) || in.level || level > NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, RES_VIEW_MAX_MIP_LEVEL) ||
       (own ? (start & 2047) || (start >> 11) + d.instances > layers || bindings_->base_instance(vs.group) != start : start != 0) ||
       NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, TEXTURE_TYPE) != (own ? NVB197_TEXHEAD_BL_TEXTURE_TYPE_TWO_D_ARRAY : NVB197_TEXHEAD_BL_TEXTURE_TYPE_TWO_D))
      error("a blit from level %u and layer %u of an image with %u at %" PRIx64, level, start >> 11, layers, source);
   const uint32_t layer = in.layer + (start >> 11), extent[2] = {
      std::max<uint32_t>((NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, WIDTH_MINUS_ONE) + 1) >> level, 1),
      std::max<uint32_t>((NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, HEIGHT_MINUS_ONE) + 1) >> level, 1)};
   uint32_t from[2], part[2];
   for (unsigned y = 0; y < 2; y++) {
      const float first = region[y] * extent[y], count = region[y + 2] * extent[y];
      from[y] = uint32_t(lroundf(first));
      part[y] = uint32_t(lroundf(count));
      if (fabsf(first - lroundf(first)) > 0.01f || fabsf(count - lroundf(count)) > 0.01f || !part[y] || from[y] + part[y] > extent[y])
         error("a blit from %f..%f of %u", first, first + count, extent[y]);
   }
   const bool scaled = part[turns & 1] != size[0] || part[!(turns & 1)] != size[1];
   if (NVVAL_GET(s[0], NVB197, TEXSAMP0, ADDRESS_U) != NVB197_TEXSAMP0_ADDRESS_U_CLAMP_TO_EDGE ||
       NVVAL_GET(s[0], NVB197, TEXSAMP0, ADDRESS_V) != NVB197_TEXSAMP0_ADDRESS_U_CLAMP_TO_EDGE ||
       NVVAL_GET(s[2], NVB197, TEXSAMP2, MIN_LOD_CLAMP) > lod * 256 || NVVAL_GET(s[2], NVB197, TEXSAMP2, MAX_LOD_CLAMP) < lod * 256 ||
       (scaled && (NVVAL_GET(s[1], NVB197, TEXSAMP1, MAG_FILTER) != NVB197_TEXSAMP1_MAG_FILTER_MAG_LINEAR ||
                   NVVAL_GET(s[1], NVB197, TEXSAMP1, MIN_FILTER) != NVB197_TEXSAMP1_MIN_FILTER_MIN_LINEAR)))
      error("a blit with sampler %x %x %x", s[0], s[1], s[2]);
   int bytes[4];
   blit_bytes(h, bytes);
   if (failed())
      return true;

   read_surface(image, "a blit");
   write_surface(written, "a blit", true);
   for (uint32_t n = 0; n < d.instances && !failed(); n++) {
      const Box a = {image, level, layer + n, from[0], from[1], part[0], part[1], {}}, b = {written, out.level, out.layer + n, to[0], to[1], size[0], size[1], {}};
      if (a.image == b.image && a.level == b.level && a.layer == b.layer)
         error("a blit from and to level %u of the same image", a.level);
      blit(a, b, turns, bytes);
   }
   if (own)
      blit_state();
   (own ? gpu_.blits : gpu_.other_blits)++;
   /* Without turns NVK has a command for it, which is no draw here. */
   if (turns) {
      log("blit with %u turns from %ux%u at %u %u in level %u layer %u to %ux%u at %u %u in level %u layer %u\n", turns, part[0], part[1],
          from[0], from[1], level, layer, size[0], size[1], to[0], to[1], out.level, out.layer);
      state_seen(&d, 0, true);
   } else {
      surface_read_[image] = ++clock_;
      sampled_.clear();
   }
   executed_++;
   return true;
}

/* A pass which starts with a clear of depth sets these up, others have ZCULL off. */
static bool
is_zcull_state(uint16_t method)
{
   const char *name = stream_method_name(method);
   return strstr(name, "ZCULL_REGION") || strstr(name, "ZCULL_SUBREGION") || strstr(name, "ZCULL_CRITERION") ||
          strstr(name, "ZCULL_DIR_FORMAT");
}

void
StreamCheck::state_seen(const StreamDraw *draw, uint32_t what, bool blit)
{
   std::vector<Change> changed;
   if (draw) {
      streams_ = what;
      const uint64_t now = ++clock_;
      for (uint64_t address : sampled_)
         surface_read_[address] = now;
      sampled_.clear();
   }
   /* Direct3D clips at z = 0. */
   if (draw && reg(NVB197_SET_VIEWPORT_Z_CLIP) != NVB197_SET_VIEWPORT_Z_CLIP_RANGE_ZERO_TO_POSITIVE_W)
      error("the near plane is at -w");
   /* It cuts strips at the largest index there is. */
   if (draw && model_->matters(NVB197_SET_DA_PRIMITIVE_RESTART_INDEX, draw->indexed)) {
      const bool wide = reg(NVB197_SET_INDEX_BUFFER_E) == NVB197_SET_INDEX_BUFFER_E_INDEX_SIZE_FOUR_BYTES;
      const uint32_t cut = reg(NVB197_SET_DA_PRIMITIVE_RESTART_INDEX);
      if (cut != (wide ? UINT32_MAX : UINT16_MAX))
         error("strips of indices with %u bytes are cut at %x", wide ? 4 : 2, cut);
   }
   /* What is left over depends on where a command buffer begins. */
   if (std::exchange(begun_, model_->counters.command_buffers) != model_->counters.command_buffers)
      log("event begin\n");
   for (const StateMethod &m : state_methods()) {
      /* How to step through a stream without data makes no difference. */
      if ((m.stream >= 0 && !(streams_ & 1u << m.stream)) || (blit && differs_for_blits(m.method)))
         continue;
      const bool leftover = model_->leftover3d(m.method);
      if (draw && leftover && model_->matters(m.method, draw->indexed))
         error("the draw relies on what an earlier command buffer left in %s", stream_method_name(m.method));
      if (!comparable(m.method))
         continue;
      /* A driver need not write what makes no difference. Whether an index
       * cuts strips is written down below, even if there are none. */
      if (draw ? !model_->matters(m.method, draw->indexed) && m.method != NVB197_SET_DA_PRIMITIVE_RESTART_INDEX :
                 !model_->matters_to_clear(m.method, what))
         continue;
      const uint32_t v = reg(m.method);
      Shown &last = shown_[m.method / 4];
      /* One driver can draw with indices where another one lays the vertices
       * out in their order. */
      const bool unused = m.method == NVB197_SET_DA_PRIMITIVE_RESTART_INDEX &&
                          !(draw && model_->matters(m.method, draw->indexed));
      if (last.unused != unused || (!unused && last.logged != v)) {
         last.unused = unused;
         last.logged = v;
         char text[16];
         snprintf(text, sizeof(text), "%x", v);
         log("%s%04x %s = %s\n", m.compiler ? "~" : "  ", m.method, stream_method_name(m.method),
             unused ? "unused" : leftover ? "leftover" : text);
      }
      if (draw && !m.compiler && !m.clear && last.drawn != v) {
         last.drawn = v;
         changed.push_back({m.method, v});
      }
   }
   const std::string zcull = model_->zcull_changes();
   if (!zcull.empty())
      log("  ZCULL subregions %s\n", zcull.c_str());
   if (draw)
      changes_[flushing_].push_back(std::move(changed));
}

/* ------------------------------------------------------------------ */
/* Runs                                                                 */

void
StreamCheck::begin_pass(unsigned seed, bool flushing)
{
   seed_ = seed;
   flushing_ = flushing;
   log("== seed %u\n", seed);
   rng_.seed(seed);
   begun_ = 0;
   model_ = std::make_unique<StreamModel>();
   bindings_ = std::make_unique<StreamBindings>(*model_);
   /* Only the first run loses something, so that the second can show it. */
   model_->fault = flushing || losing_ ? StreamFault{} : fault_;
   for (unsigned k = 0; k < StreamFault::KINDS; k++)
      model_->fault_points[k] = flushing || losing_ ? 0 : fault_points_[k];
   model_->on_draw = [this](const StreamDraw &d) {
      if (failed() || inside_) return;
      // A draw reading constants after an invalidation is newer than it.
      ++clock_;
      if (!blit_seen(d)) draw_seen(d);
   };
   model_->on_clear = [this](uint32_t v) { if (!failed() && !inside_) clear_seen(v); };
   model_->on_dispatch = [this](const uint32_t *qmd) { dispatch_seen(qmd); };
   model_->on_copy = [this](const StreamCopy &c) { copy_seen(c); };
   model_->on_barrier = [this](uint32_t m, uint32_t v) { barrier_seen(m, v); };
   shown_.assign(0x1000, {});
   changes_[flushing].clear();
   writes_.clear();
   reads_.clear();
   box_writes_.clear();
   box_reads_.clear();
   surface_written_.clear();
   surface_drawn_.clear();
   surface_read_.clear();
   histories_.clear();
   sizes_.clear();
   texels_.clear();
   sampled_.clear();
   inside_ = engine_ = false;
   cached_constants_.clear();
   executed_ = draws_ = 0;
   flushes_ = 0;
   given_up_ = failed_in_time_ = false;
   streams_ = 0;
   late_ = false;
   set_latency(0);
   kernel_config.reuse = seed % 2;
   /* Memory is there at once, now and then, or not before somebody waits. */
   constexpr unsigned PROMPT[] = {4, 1, 0};
   kernel_config.prompt = PROMPT[seed / 2 % 3];
   references_ = module_references;
   does_ = {};
   before_ = kernel_counters;
   submissions_before_ = submissions;
   by_threads_ = compiled[1];
   /* Now and then the runtime forbids threads, or the system has none or one. */
   threads_allowed_ = seed % 8 != 5;
   thread_budget = seed % 4 ? INT_MAX : int(seed / 4 % 2);
}

void
StreamCheck::ended()
{
   if (!memory_failed()) return;
   failed_in_time_ = true;
   given_up_ = told();
   if (const tgd3d::Device *dev = driver(); !given_up_ && FAILED(dev->lost))
      wrong("the device is lost, but no call has said so");
   shortage_.lost += given_up_;
   shortage_.denied += !given_up_ && denied();
}

void
StreamCheck::end_pass()
{
   used_.clear();
   pending_.clear();
   submitted_.clear();
   recorded_.clear();
   /* Threads may leave later than their device. */
   for (unsigned i = 0; driver_threads && i < 20000; i++) Sleep(1);
   if (!failed() && (driver_threads || thread_handles || module_references != references_))
      error("%d threads of the driver, %d handles of them and %d references to it are left", driver_threads.load(),
            thread_handles.load(), module_references - references_);
   if (!failed() && !threads_allowed_ && !with_worker_ && compiled[1] != by_threads_)
      error("a device which may not have threads has used some");
   const KernelCounters &k = kernel_counters;
   if (!failed() && k.allocations != k.destroyed)
      error("%" PRIu64 " allocations leaked", k.allocations - k.destroyed);
   if (losing_)
      return; /* perhaps before there was a device */
   /* Of this device. What it is able to do but never did is a question for
    * main(): there may have been no occasion. */
   const uint64_t maps = k.maps - before_.maps, submits = k.submits - before_.submits, pages = k.page_gates - before_.page_gates;
   const uint64_t gates = k.gates - before_.gates - pages;
   if (!failed() && !does_.maps && maps)
      error("the driver has mapped memory %" PRIu64 " times", maps);
   if (!failed() && !does_.submits && submits)
      error("%" PRIu64 " submissions without NVK", submits);
   if (!failed() && !does_.pages && pages)
      error("the GPU waits %" PRIu64 " times for memory", pages);
   if (!failed() && submissions != submissions_before_ && does_.one_context != !gates)
      error("the GPU has to wait %" PRIu64 " times with %s", gates, does_.one_context ? "one context" : "two contexts");
   if (flushing_)
      return;
   const StreamCounters &c = model_->counters;
   total_.command_buffers += c.command_buffers;
   total_.alone += c.alone;
   total_.submissions += c.submissions;
   total_.words += c.words;
   total_.packets += c.packets;
   total_.draws += c.draws;
   total_.packed_draws += c.packed_draws;
   total_.packed_packets += c.packed_packets;
   total_.plain_draws += c.plain_draws;
   total_.clears += c.clears;
   total_.dispatches += c.dispatches;
   total_.cbuf_binds += c.cbuf_binds;
   total_.validated_bytes += c.validated_bytes;
   for (unsigned k = 0; k < StreamFault::KINDS; k++)
      fault_points_[k] = model_->fault_points[k];
   lost_ += model_->fault_text;
}

void
StreamCheck::lose_passes(unsigned seed, const std::function<void()> &pass)
{
   const auto native = native_;
   const auto gpu = gpu_;
   const auto shaders = shaders_;
   KernelCounters kernel = kernel_counters;
   losing_ = true;
   for (const bool flushing : {false, true}) {
      uint64_t moments = 0;
      std::vector<uint32_t> places;
      const auto run = [&] {
         begin_pass(seed, flushing);
         refused_ = kernel_counters.refused;
         pass();
         if (kernel_gone()) {
            removed_++;
            early_ += !draws_;
         }
         shortage_.all += memory_failed();
         moments = kernel_moments();
         kernel_return();
         end_pass();
      };
      const uint64_t removals = (uint64_t(removals_) + !flushing) / 2, shortages = (uint64_t(shortages_) + !flushing) / 2;
      if (!(removals + shortages) || failed())
         continue;
      memory_places = &places;
      run(); /* there are as many as in this one, if nothing happens */
      memory_places = nullptr;
      const uint64_t wanted = std::min(removals, moments), step = wanted ? moments / wanted : 1, all = moments;
      for (uint64_t i = 0; i < wanted && !failed(); i++) {
         kernel_remove(i * all / wanted + seed * 7919 % step);
         run();
      }
      /* Each time it is another function which gets no memory: most allocations
       * are the compiler's, and they would hide those which are made rarely. */
      std::map<uint32_t, std::vector<uint32_t>> from;
      for (uint32_t i = 0; i < places.size(); i++) from[places[i]].push_back(i);
      std::vector<const std::vector<uint32_t> *> asking;
      for (const auto &f : from) asking.push_back(&f.second);
      for (uint64_t i = 0; i < std::min<uint64_t>(shortages, places.size()) && !failed(); i++) {
         if (++shortages_made_ < first_shortage_) continue;
         const auto &asked = *asking[(seed * shortages + i) % asking.size()];
         shortage_now_ = shortages_made_;
         memory_fail(asked[(seed * 7919 + i * 104729) % asked.size()]);
         run();
      }
      shortage_now_ = 0;
   }
   losing_ = false;
   /* What main() demands at the end is meant for the other passes. */
   kernel.refused = kernel_counters.refused;
   kernel_counters = kernel;
   native_ = native;
   gpu_ = gpu;
   shaders_ = shaders;
}

void
StreamCheck::compare_passes()
{
   if (failed())
      return;
   if (changes_[0].size() != changes_[1].size())
      error("%zu draws, but %zu when flushing", changes_[0].size(), changes_[1].size());
   std::map<uint16_t, uint32_t> value[2];
   for (size_t i = 0; i < changes_[0].size() && !failed(); i++) {
      for (unsigned f = 0; f < 2; f++)
         for (const Change &c : changes_[f][i]) value[f][c.first] = c.second;
      constexpr uint32_t NO_REGION = 0x3f;
      const bool zcull = value[0][NVB197_SET_ACTIVE_ZCULL_REGION] != NO_REGION &&
                         value[1][NVB197_SET_ACTIVE_ZCULL_REGION] != NO_REGION;
      for (unsigned f = 0; f < 2; f++) {
         for (const Change &c : changes_[f][i]) {
            if (!zcull && is_zcull_state(c.first))
               continue;
            const uint32_t plain = value[0][c.first], flushed = value[1][c.first];
            /* Then it does not matter for the draw, see state_seen(). */
            const uint32_t leftover = StreamModel::leftover_value(c.first);
            if (plain != flushed && plain != leftover && flushed != leftover)
               error("%s at draw %zu is %x, but %x if commands are flushed before", stream_method_name(c.first), i, plain,
                     flushed);
         }
      }
   }
}

int
StreamCheck::main(int argc, char **argv, const Create &create)
{
   const auto positive = [](const char *s, unsigned &value) {
      const char *end = s + strlen(s);
      const auto result = std::from_chars(s, end, value);
      return result.ec == std::errc{} && result.ptr == end && value != 0;
   };
   unsigned first = 1, last = 10, operations = 1000;
   if (argc < 3 || (argc > 3 && !positive(argv[3], last)) || (argc > 4 && !positive(argv[4], operations))) {
      fprintf(stderr, "usage: %s <driver> <log> [last-seed] [operations] [from:SEED] [without-queries] [with-threads] "
              "[with-worker] [with-removal[:N]] [with-shortage[:N]] [from-shortage:NUMBER] [bind:N|constant:N|state:N]\n",
              argv[0]);
      return 2;
   }
   StreamFault fault;
   bool queries = true, have_first = false;
   unsigned removals = 0, shortages = 0, first_shortage = 1;
   for (int i = 5; i < argc; i++) {
      if (!strcmp(argv[i], "without-queries")) {
         queries = false;
      } else if (!strcmp(argv[i], "with-threads")) {
         processors = 4;
      } else if (!strcmp(argv[i], "with-worker")) {
         processors = 4;
         with_worker_ = true;
         setenv("TGD3D_D3D9_WORKER", "1", 1); /* only Direct3D 9 has one */
      } else if (!strcmp(argv[i], "with-removal")) {
         removals = 20;
      } else if (!strncmp(argv[i], "with-removal:", 13) && positive(argv[i] + 13, removals)) {
      } else if (!strcmp(argv[i], "with-shortage")) {
         shortages = 20;
      } else if (!strncmp(argv[i], "with-shortage:", 14) && positive(argv[i] + 14, shortages)) {
      } else if (!strncmp(argv[i], "from-shortage:", 14) && positive(argv[i] + 14, first_shortage)) {
      } else if (!strncmp(argv[i], "from:", 5)) {
         if (have_first || !positive(argv[i] + 5, first) || first > last) {
            fprintf(stderr, "expected one starting seed in [1, %u], got %s\n", last, argv[i]);
            return 2;
         }
         have_first = true;
      } else if (!fault.parse(argv[i])) {
         fprintf(stderr, "unknown fault %s\n", argv[i]);
         return 2;
      }
   }
   setenv("MESA_SHADER_CACHE_DISABLE", "1", 0);
   VulkanConfig config;
   config.library = argv[1];
   config.listings = config.objects = true;
   vulkan_configure(config);
   std::optional<Adapter> adapter;
   const auto check = create(argv[2], fault);
   check->with_queries_ = queries;
   check->removals_ = removals;
   check->shortages_ = shortages;
   check->first_shortage_ = first_shortage;
   /* What calls the driver has no C++ exceptions. */
   static StreamCheck *at_work;
   at_work = check.get();
   std::set_terminate([] {
      const char *what = "an exception which nobody expects";
      try {
         if (const auto thrown = std::current_exception()) std::rethrow_exception(thrown);
      } catch (const std::bad_alloc &) {
         what = "std::bad_alloc leaves the driver";
      } catch (...) {
      }
      at_work->wrong("%s", what);
      fprintf(stderr, "FAIL: %s\n", at_work->error_.c_str());
      abort();
   });
   const unsigned openings = shortages ? Adapter::without_memory() : 0;
   adapter.emplace();
   for (uint64_t seed = first; seed <= last && !check->failed(); seed++)
      check->run(*adapter, unsigned(seed), operations);

   if (!check->failed())
      check->finish();
   const StreamCounters &t = check->total_;
   for (const auto &s : check->shaders_)
      if (!check->failed() && s.all >= 1000 && !s.bare)
         check->error("all of %" PRIu64 " shaders have a texture or a sampler", s.all);
   const auto &native = check->native_;
   if (!check->failed() && native.able >= 1000 && !native.draws)
      check->error("NVK has recorded all of %" PRIu64 " draws", native.able);
   if (!check->failed() && native.batch && native.draws >= 1000 && !t.packed_draws)
      check->error("no draw is a packed one, of %" PRIu64 " which are recorded without NVK", native.draws);
   if (!check->failed() && (native.memory ? native.alone >= 1000 && t.command_buffers >= 200 && !t.alone : t.alone != 0))
      check->error("%" PRIu64 " of %" PRIu64 " command buffers have nothing from NVK", t.alone, t.command_buffers);
   const auto &gpu = check->gpu_;
   if (!check->failed() && (native.copies ? gpu.transfers >= 1000 && !gpu.launches : gpu.launches != 0))
      check->error("%" PRIu64 " launches of the copy engine, and %" PRIu64 " transfers by NVK", gpu.launches, gpu.transfers);
   if (!check->failed() && (native.blits ? gpu.other_blits : gpu.blits) != 0)
      check->error("%" PRIu64 " blits by the driver itself, and %" PRIu64 " by NVK", gpu.blits, gpu.other_blits);
   if (!check->failed() && native.maps && !kernel_counters.maps)
      check->error("the driver has not mapped any memory");
   if (!check->failed() && native.submits && t.alone && !kernel_counters.submits)
      check->error("NVK has submitted everything");

   printf("draws %" PRIu64 ", clears %" PRIu64 ", dispatches %" PRIu64 ", submissions %" PRIu64 ", words %" PRIu64
          ", constant-buffer binds %" PRIu64 ", validated %" PRIu64 " bytes\n", t.draws, t.clears, t.dispatches, t.submissions,
          t.words, t.cbuf_binds, t.validated_bytes);
   printf("draws recorded without NVK %" PRIu64 "; draws of one word %" PRIu64 " in %" PRIu64 " packets, others without a macro %" PRIu64
          "\n", native.draws, t.packed_draws, t.packed_packets, t.plain_draws);
   printf("command buffers %" PRIu64 ", without anything from NVK %" PRIu64 "\n", t.command_buffers, t.alone);
   printf("submissions of the driver's own %" PRIu64 "; contexts %" PRIu64 ", signals in them %" PRIu64 ", waits %" PRIu64
          ", and for memory %" PRIu64 "; waits of the CPU %" PRIu64 "\n", kernel_counters.submits, kernel_counters.contexts,
          kernel_counters.signals, kernel_counters.gates - kernel_counters.page_gates, kernel_counters.page_gates,
          kernel_counters.cpu_waits);
   printf("transfers by NVK %" PRIu64 ", launches of the copy engine without it %" PRIu64 "\n", gpu.transfers, gpu.launches);
   printf("blits drawn without NVK %" PRIu64 ", by NVK %" PRIu64 "\n", gpu.blits, gpu.other_blits);
   printf("allocations %" PRIu64 ", mapped without NVK %" PRIu64 "; allocated by NVK %" PRIu64 "\n", kernel_counters.allocations,
          kernel_counters.maps, driver_allocations);
   printf("shaders %" PRIu64 ", of these %" PRIu64 " compiled by threads of the driver\n", compiled[0] + compiled[1],
          compiled[1].load());
   check->report();
   if (removals)
      printf("the GPU went away %" PRIu64 " times, before the first draw %" PRIu64 "; submissions to it after that %" PRIu64 "\n",
             check->removed_, check->early_, kernel_counters.refused);
   if (shortages)
      printf("there was no memory for the driver %" PRIu64 " times: it gave up the device %" PRIu64 " times, and had a call fail %" PRIu64
             " times; an adapter needs some %u times\n", check->shortage_.all, check->shortage_.lost, check->shortage_.denied, openings);
   printf("shaders of draws with direct bindings %" PRIu64 ", without a handle %" PRIu64 "; of UAM %" PRIu64 ", without a handle %" PRIu64
          "\n", check->shaders_[0].all, check->shaders_[0].bare, check->shaders_[1].all, check->shaders_[1].bare);
   printf("fault points: bind %" PRIu64 ", constant %" PRIu64 ", state %" PRIu64 "\n",
          check->fault_points_[StreamFault::BIND], check->fault_points_[StreamFault::CONSTANT],
          check->fault_points_[StreamFault::STATE]);
   if (!check->lost_.empty())
      printf("lost: %s\n", check->lost_.c_str());
   if (check->failed()) {
      printf("FAIL: %s\n", check->error_.c_str());
      return 1;
   }
   if (nvk_stream_failures()) {
      printf("FAIL: %u shim failures\n", nvk_stream_failures());
      return 1;
   }
   printf("PASS\n");
   return 0;
}

}
