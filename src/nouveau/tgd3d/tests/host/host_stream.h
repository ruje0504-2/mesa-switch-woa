/* SPDX-License-Identifier: MIT
 *
 * The GPU's side of a stream check. Whatever a workload submits goes through
 * the KMD's admission code and a model of the GPU front end, either when it is
 * submitted or as late as its fences allow. Transfers, waits and cache
 * invalidations take effect on the real memory, and the state of every draw is
 * written down.
 *
 * A check derives from StreamCheck. It says what each draw should find and
 * compares that with what the model shows in draw_seen().
 */
#ifndef TGD3D_HOST_STREAM_H
#define TGD3D_HOST_STREAM_H

#include "host_support.h"
#include "nouveau/vulkan/tests/host/stream_bindings.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

extern "C" {
#include "drf.h"
#include "clb06f.h"
#include "clb197.h"
#include "clb197tex.h"
#include "clb0b5.h"
#include "clb1c0.h"
#include "clb1c0qmd.h"
}

namespace host {

/* Contents of a buffer. Never modified once made, so a draw can keep what it
 * should read. Every word says which update it came from and where it belongs. */
using Words = std::shared_ptr<const std::vector<uint32_t>>;
constexpr uint32_t pattern(uint32_t serial, uint32_t index) { return serial << 14 | (index & 0x3fff); }

struct Bytes {
   Words data;            /* null: reads zero */
   uint32_t offset = 0, bytes = 0;
   uint32_t total = 0;    /* size of the binding; bytes covers what is defined */
};

/* The texels of one level and layer of an image, four bytes each. */
constexpr uint32_t UNKNOWN = ~0u; /* what no application writes */
struct Level {
   uint32_t width = 0, height = 0;
   std::vector<uint32_t> texels;
};

/* Did the driver record the last draw without NVK? Can it, can it put draws
 * together, and does it have memory for their commands? Older ones cannot. */
template<typename Device> auto native_pass(const Device *dev, int) -> decltype(dev->native.next != nullptr)
{
   return dev->native.next != nullptr;
}
template<typename Device> bool native_pass(const Device *, long) { return false; }
template<typename Device> auto native_able(const Device *dev, int) -> decltype(bool(dev->native.enabled)) { return dev->native.enabled; }
template<typename Device> bool native_able(const Device *, long) { return false; }
template<typename Device> auto native_batch(const Device *dev, int) -> decltype(bool(dev->native.batch)) { return dev->native.batch; }
template<typename Device> bool native_batch(const Device *, long) { return false; }
template<typename Device> auto native_memory(const Device *dev, int) -> decltype(dev->commands.usable()) { return dev->commands.usable(); }
template<typename Device> bool native_memory(const Device *, long) { return false; }
/* The same for copies, which take the copy engine then. */
template<typename Device> auto native_copies(const Device *dev, int) -> decltype(bool(dev->native.copies)) { return dev->native.copies; }
template<typename Device> bool native_copies(const Device *, long) { return false; }
/* And for blits, which it draws in passes of its own. */
template<typename Device> auto native_blits(const Device *dev, int) -> decltype(bool(dev->native.blits)) { return dev->native.blits; }
template<typename Device> bool native_blits(const Device *, long) { return false; }
/* And for memory, which it allocates with the runtime's device and maps by itself. */
template<typename Device> auto native_maps(const Device *dev, int) -> decltype(bool(dev->ownMemory)) { return dev->ownMemory; }
template<typename Device> bool native_maps(const Device *, long) { return false; }
/* Does it submit what NVK has no part in? */
template<typename Device> auto native_submits(const Device *dev, int) -> decltype(dev->nativeQueue.context != nullptr)
{
   return dev->nativeQueue.context != nullptr;
}
template<typename Device> bool native_submits(const Device *, long) { return false; }
/* Does the GPU work for it in the context with which the runtime presents? */
template<typename Device> auto one_context(const Device *dev, int) -> decltype(bool(dev->oneContext)) { return dev->oneContext; }
template<typename Device> bool one_context(const Device *, long) { return false; }
template<typename Device> auto pages(const Device *dev, int) -> decltype(bool(dev->pagingOnGpu)) { return dev->pagingOnGpu; }
template<typename Device> bool pages(const Device *, long) { return false; }

/* A blit gives each texel of a target with dw x dh one of the source with sw x
 * sh, after so many quarter turns counter-clockwise. The GPU looks at its
 * neighbours as well. */
constexpr std::pair<uint32_t, uint32_t>
blit_source(unsigned turns, uint32_t x, uint32_t y, uint32_t dw, uint32_t dh, uint32_t sw, uint32_t sh)
{
   switch (turns) {
   case 1: return {(dh - 1 - y) * sw / dh, x * sh / dw};
   case 2: return {(dw - 1 - x) * sw / dw, (dh - 1 - y) * sh / dh};
   case 3: return {y * sw / dh, (dw - 1 - x) * sh / dw};
   default: return {x * sw / dw, y * sh / dh};
   }
}

/* What clears and draws have done to a surface since all of it was cleared, as
 * a number each for its color or depth and for its stencil. Zero if that has
 * not happened. The application keeps the same for what it asks for, so that
 * nothing can be left out, be cut, or come too early or too late. */
struct SurfaceHistory {
   struct Part { uint32_t left, top, right, bottom; };
   uint64_t value[2] = {};
   /* `part` is null if nothing of the surface is left. */
   void clear(unsigned plane, const uint32_t *words, unsigned count, const Part *part);
   void draw(unsigned number);

private:
   void add(unsigned plane, uint32_t word);
};

class StreamCheck {
public:
   virtual ~StreamCheck();
   StreamCheck(const StreamCheck &) = delete;

   /* One workload, without and with a flush before each draw. */
   virtual void run(Adapter &adapter, unsigned seed, unsigned operations) = 0;
   /* When all of them are over: what no draw uses has not been checked. */
   virtual void finish() { }
   /* Prints what has been checked. */
   virtual void report() const = 0;
   bool failed() const { return failed_; }

   /* The program around it. Usage:
    * <program> <driver> <log> [seeds] [operations] [without-queries] [with-threads] [with-worker]
    *           [with-removal[:N]] [with-shortage[:N]] [from-shortage:NUMBER] [bind:N|constant:N|state:N]
    * A driver may end a render pass for a query, or only for some. Drivers
    * whose logs shall be compared have to run without queries.
    * With removal the GPU goes away so many times before the other runs of
    * each seed, which must not notice: the log is the same as without. With
    * shortage the CPU runs out of memory for the driver instead, each time for
    * one of its allocations: the first NUMBER - 1 of these can be left out. */
   using Create = std::function<std::unique_ptr<StreamCheck>(const char *log, StreamFault fault)>;
   static int main(int argc, char **argv, const Create &create);

protected:
   StreamCheck(const char *log_path, StreamFault fault);

   /* Around each run of a workload. */
   void begin_pass(unsigned seed, bool flushing);
   void end_pass();
   /* Runs it again and again, and each time the GPU goes away at another
    * moment, or the memory. `pass` has to come back then without a device. */
   void lose_passes(unsigned seed, const std::function<void()> &pass);
   /* Has the driver told the application so? That does not look at anything
    * the driver has done from then on. */
   virtual bool told() const = 0;
   /* Or is it only passing on what the application has asked for before? */
   virtual bool passing_on() const { return false; }
   /* Or has a call failed as there was no memory? The next one may not. */
   virtual bool denied() const = 0;
   /* When the application is about to leave a device which there still is. */
   void ended();
   /* May something which it has asked for never get to the GPU? */
   bool unfinished() const { return kernel_gone() || given_up_ || memory_failed() != failed_in_time_; }
   /* Both runs have to leave the same state at every draw. */
   void compare_passes();

   /* What the check derived from this one does about each. */
   virtual void draw_seen(const StreamDraw &d) = 0;
   virtual void clear_seen(uint32_t value) = 0;
   /* The device, as long as there is one. */
   virtual const tgd3d::Device *driver() const = 0;
   /* Does this state have to be the same whenever Direct3D asks for the same? */
   virtual bool comparable(uint32_t) const { return true; }

   /* How many submissions the GPU is behind. */
   static void set_latency(unsigned submissions);
   /* The memory for commands comes in pieces, if the driver has any of its own.
    * For one seed in three they are short: most recordings reach the end of
    * some then. */
   template<typename Device> static auto set_pieces(unsigned seed, int) -> decltype(void(decltype(Device::commands)::length))
   {
      using Memory = decltype(Device::commands);
      Memory::length = seed % 3 == 2 ? 512 + seed * 37 % 512 : Memory::PIECE_WORDS;
   }
   template<typename Device> static void set_pieces(unsigned, long) { }
   /* When the application is about to ask for a flush: for one in four the piece
    * is over by then, and what a submission ends with does not fit or just so. */
   template<typename Device> auto fill_piece(Device *dev, int) -> decltype(void(dev->commands.end), void(dev->native.next))
   {
      auto &m = dev->commands;
      if (!m.next || (seed_ + flushes_++) % 4) return;
      m.end = std::min(m.end, (dev->native.next ? dev->native.next : m.next) + seed_ % 3);
   }
   template<typename Device> void fill_piece(Device *, long) { }
   /* Throws Gone instead if the application knows that the GPU is gone, or that
    * there was no memory, unless this is about what the GPU has got. */
   void error(const char *format, ...) __attribute__((format(printf, 2, 3)));
   void wrong(const char *format, ...) __attribute__((format(printf, 2, 3))); /* in any case */
   void log(const char *format, ...) __attribute__((format(printf, 2, 3)));
   bool same(uint64_t address, const Bytes &want, const char *what, unsigned slot);
   /* Does a level of an image have the texels which are known? */
   bool same(uint64_t image, uint32_t level, uint32_t layer, const Level &want, const char *what);
   /* May the GPU read this now? */
   void read_linear(uint64_t address, uint64_t bytes, const char *what);
   /* Has the last write to a surface been waited for before sampling it? */
   void read_surface(uint64_t address, const char *what);
   /* Before a draw or a clear writes to a surface, have the draws which sample
    * it and all copies been waited for? Its texels are unknown afterwards,
    * unless the caller knows better. */
   void write_surface(uint64_t address, const char *what, bool known = false);
   /* How large it is. The hardware only knows that in whole blocks. */
   void surface_size(uint64_t address, uint32_t width, uint32_t height) { sizes_[address] = {width, height}; }
   /* Notes a clear. One which leaves something of a surface is written down
    * here, the same way in whatever pass it is, and false is returned. */
   bool clears_all(uint32_t surfaces);
   /* The GPU has done to this surface what was asked for before, if that is known. */
   void same_history(uint64_t address, const SurfaceHistory &want, const char *what, unsigned i);
   void drawn_to(uint64_t address, unsigned number) { histories_[address].draw(number); }
   /* All reads of the root table: NAK lists them, of UAM's shaders there only
    * is the code. */
   void root_reads(const nvk_probe_shader &shader, const std::function<void(uint32_t offset, uint32_t bytes)> &read);
   /* What a shader loads to address a texture, a texel buffer or a sampler. */
   enum class Slot { Sampler, Image, Buffer };
   struct SlotWord {
      uint32_t index; /* of the header */
      bool read;      /* does the compiled shader look at it? */
   };
   SlotWord slot_word(const tgd3d::Device *dev, const nvk_probe_shader &shader, unsigned stage, Slot kind, unsigned slot);
   /* After slot_word() for all slots, of which there may be none: does the
    * shader read any other handle, and is that known at all? */
   void slots_done(const tgd3d::Device *dev, const nvk_probe_shader &shader, const char *name);
   const uint32_t *texture_header(uint32_t index, const char *what);
   const uint32_t *sampler_header(uint32_t index);
   /* Writes down changed state which a draw or clear looks at. `what` has the
    * vertex streams which the draw read, or the surfaces of the clear. What
    * is different for every way to draw a blit is left out of that. */
   void state_seen(const StreamDraw *draw, uint32_t what, bool blit = false);
   uint32_t reg(uint32_t m) const { return model_->reg3d(m); }

   unsigned pick(unsigned n) { return std::uniform_int_distribution<unsigned>(0, n - 1)(rng_); }
   bool chance(unsigned percent) { return pick(100) < percent; }
   template<typename T> T *any(std::vector<std::unique_ptr<T>> &v) { return v[pick(v.size())].get(); }
   /* When there is a device, before it is used for anything. */
   template<typename Device> void made(const Device *dev)
   {
      does_ = {native_batch(dev, 0), native_memory(dev, 0), native_copies(dev, 0), native_blits(dev, 0), native_maps(dev, 0),
               native_submits(dev, 0), one_context(dev, 0), pages(dev, 0)};
      native_.add(does_);
   }
   /* Whenever the driver has just made a draw. As total_ this is about the
    * first run, without the additional flushes. */
   template<typename Device> void recorded_by(const Device *dev)
   {
      if (flushing_ || losing_)
         return;
      native_.draws += native_pass(dev, 0);
      native_.able += native_able(dev, 0);
      native_.alone += native_pass(dev, 0) && native_memory(dev, 0) && !needs_nvk_;
   }
   /* Memory the commands being recorded now depend on. */
   void use(const tgd3d::RuntimeResource *runtime, const char *what) { used_.push_back({tgd3d::runtime_allocation(runtime), what}); }
   void dropped() { used_.clear(); }

   std::unique_ptr<StreamModel> model_;
   std::unique_ptr<StreamBindings> bindings_;
   bool with_queries_ = true;
   bool needs_nvk_ = false;          /* is there something in every command buffer which only NVK records? */
   bool threads_allowed_ = true;     /* to the driver, for this device */
   static inline bool with_worker_ = false; /* a thread which draws may also compile */
   int references_ = 0;              /* to the module before there is the device */
   uint64_t by_threads_ = 0;         /* shaders compiled by then */
   bool losing_ = false;             /* does the GPU go away? Nothing is logged or counted then */
   uint64_t refused_ = 0;            /* submissions after that in earlier runs */
   bool late_ = false;               /* run submissions as late as possible */
   bool flushing_ = false;
   uint64_t clock_ = 1, idle_ = 1, constants_invalidated_ = 1, texels_invalidated_ = 1;
   /* Address -> clock: the last write, the last one of a draw, and the last draw which samples it */
   std::map<uint64_t, uint64_t> surface_written_, surface_drawn_, surface_read_;
   std::vector<uint64_t> sampled_;   /* by the draw being looked at */
   std::map<uint64_t, std::pair<uint64_t, uint32_t>> cached_constants_; /* address -> clock, first word */
   std::mt19937 rng_;
   std::atomic<uint64_t> executed_{0}; /* draws the GPU has run */
   std::atomic<unsigned> draws_{0};  /* draws the application has issued */
   /* Transfers which NVK has recorded, and launches of the copy engine by the
    * driver. */
   struct { uint64_t late, transfers, launches, uploads, handles, descriptors, waits, blits, other_blits; } gpu_ = {};
   /* Shaders of draws with direct bindings, and those which have no handle: of
    * NAK and of UAM */
   struct Shaders { uint64_t all, bare; };
   std::array<Shaders, 2> shaders_ = {};

private:
   /* When and by whom memory is used. The copy engine runs beside the others.
    * What it does is over for them when it has been told to finish everything
    * and they have waited after that. */
   struct Access { uint64_t clock = 0; bool engine = false, flying = false; };
   Access access() { return {++clock_, engine_, engine_}; }
   /* May this still go on beside whoever is at work now? */
   bool busy(const Access &before) const
   {
      return before.engine && engine_ ? before.clock > copies_ordered_ : before.flying || before.clock > idle_;
   }
   /* A part of one level and layer of an image. */
   struct Box { uint64_t image; uint32_t level, layer, x, y, width, height; Access by; };
   /* A transfer with its addresses, waiting for the dispatch which does it. */
   struct Copy {
      Transfer::Kind kind;
      uint64_t src, dst, bytes; /* in memory */
      uint32_t row_bytes, row_pitch, rows, value;
      uint64_t marker;
      std::vector<std::pair<Box, Box>> boxes; /* from and to, one per layer; memory leaves its box empty */
   };
   using Change = std::pair<uint16_t, uint32_t>; /* method, value */
   struct Use { uint32_t allocation; const char *what; };
   struct Exec {
      uint64_t submission;
      bool continues = false; /* the one before, with the state which that has left */
      std::vector<nvk_stream_push> pushes;
      std::vector<std::vector<uint32_t>> words;
      std::vector<Use> used;
   };
   static void exec(void *data, uint32_t, const nvk_stream_push *pushes, uint32_t count);
   void exec(Exec &&submission);
   void execute(uint64_t submission);
   void record(VkCommandBuffer cmd, const Transfer &t);
   void dispatch_seen(const uint32_t *qmd);
   void copy_seen(const StreamCopy &c);
   bool blit_seen(const StreamDraw &d);
   void blit_state();
   void blit_bytes(const uint32_t *header, int bytes[4]);
   bool find_box(const StreamCopy &c, bool target, Box *box);
   void barrier_seen(uint32_t method, uint32_t value);
   void write_linear(uint64_t address, uint64_t bytes, const char *what);
   void read_box(const Box &box);
   void write_box(Box box);
   void perform(const Copy &c);
   void blit(const Box &from, const Box &to, unsigned turns = 0, const int *bytes = nullptr);
   /* What an image holds there, from one row to before another. */
   uint32_t *texels(const Box &box, uint32_t rows);
   static bool overlap(const Box &a, const Box &b);

   void found(const char *format, va_list args);

   FILE *log_[2];
   unsigned removals_ = 0, shortages_ = 0; /* for each seed */
   uint64_t shortage_now_ = 0, shortages_made_ = 0, first_shortage_ = 1; /* their numbers, from one on, in the whole run */
   uint64_t removed_ = 0, early_ = 0; /* so many were, and so many before the first draw was made */
   struct { uint64_t all, lost, denied; } shortage_ = {}; /* so many were, and so many of these which the driver has told in each way */
   unsigned flushes_ = 0;            /* in this run */
   bool given_up_ = false;           /* is the device lost while there is a GPU? */
   bool failed_in_time_ = false;     /* had the memory been missing when the application left? */
   static inline thread_local bool executing_ = false; /* is this about what the GPU has got? */
   std::atomic<bool> failed_{false};
   std::string error_, lost_;                    /* the first error, which any thread may have found */
   std::vector<uint32_t> handles_;               /* offsets in the root table, since slots_done() */
   StreamFault fault_;
   uint64_t fault_points_[StreamFault::KINDS] = {};
   StreamCounters total_; /* of the first run of each seed */
   /* What the driver does by itself. */
   struct Does { bool batch, memory, copies, blits, maps, submits, one_context, pages; };
   Does does_ = {};        /* for the device there is now */
   KernelCounters before_; /* as they were without it */
   uint64_t submissions_before_ = 0;
   /* For any of them. Also draws without NVK, all which could be, and those
    * where the whole command buffer could be. */
   struct Native : Does {
      uint64_t draws, able, alone;
      void add(const Does &d)
      {
         for (const auto what : {&Does::batch, &Does::memory, &Does::copies, &Does::blits, &Does::maps, &Does::submits,
                                 &Does::one_context, &Does::pages})
            this->*what |= d.*what;
      }
   } native_ = {};
   std::deque<Exec> pending_;
   std::map<VkCommandBuffer, std::vector<Copy>> recorded_;
   std::deque<Copy> submitted_;
   bool inside_ = false;                         /* between the markers of a copy */
   bool engine_ = false;                         /* the copy engine is what is at work */
   uint64_t copies_ordered_ = 1;                 /* it has done everything from before this time */
   std::vector<Use> used_; /* by the recording */
   unsigned seed_ = 0;
   uint32_t streams_ = 0;                        /* read by the last draw */
   struct Range { uint64_t begin, end; Access by; };
   std::vector<Range> writes_, reads_;           /* of memory, not waited for: by copies, by anything */
   std::vector<Box> box_writes_, box_reads_;     /* of images, by copies; writes stay until texels are read anew */
   enum : uint32_t { ROW = 256 };
   std::map<std::array<uint64_t, 3>, std::vector<uint32_t>> texels_; /* image, level, layer -> rows of ROW */
   std::map<uint64_t, SurfaceHistory> histories_; /* by address */
   std::map<uint64_t, std::pair<uint32_t, uint32_t>> sizes_;
   std::map<uint32_t, uint32_t> blit_state_;     /* which all blits of the driver's own have */
   struct Shown { uint32_t logged = 0, drawn = 0; bool unused = false; };
   uint64_t begun_ = 0;                          /* command buffers when the log was last written */
   std::vector<Shown> shown_;                    /* by method: last logged, at the last draw */
   std::vector<std::vector<Change>> changes_[2]; /* between draws, without and with flushes */
};

}

#endif
