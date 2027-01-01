/* SPDX-License-Identifier: MIT
 *
 * A functional model of the GM20B front end, sufficient to answer "what would
 * this draw have seen?" for streams produced by the real driver:
 *
 *  - method state of the 3D and compute classes, including MME macros, which
 *    run from the instruction RAM the stream itself uploaded;
 *  - constant-buffer bindings, inline constant updates (applied to the real
 *    backing memory), index/vertex/target/program addresses;
 *  - cache invalidations and waits as an ordered event list.
 *
 * A command buffer may only rely on what the queue has set up and on what it
 * sets itself. When a primary one starts, everything earlier command buffers
 * wrote becomes a leftover: registers and constants get a nonsense value.
 *
 * It does not execute shaders or produce pixels.  Before a stream reaches the
 * model it can be passed through the unmodified KMD validator.
 */
#ifndef NVK_STREAM_MODEL_H
#define NVK_STREAM_MODEL_H

#include "stream_shim.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

struct StreamCbuf {
   bool valid = false;
   bool leftover = false; /* bound by an earlier command buffer */
   uint64_t address = 0;
   uint32_t size = 0;
};

struct StreamDraw {
   bool indexed = false;
   uint32_t first = 0, count = 0;
   uint32_t instances = 0; /* BEGIN/END pairs folded into one record */
   uint32_t topology = 0;
};

/* One launch of the copy engine. A side which is not linear is a block-linear
 * surface, given by its first byte; its contents are not modelled. */
struct StreamCopy {
   /* A side which is no plain memory but a level of an image, in elements */
   struct Blocks {
      uint32_t size = 0, width = 0, height = 0, depth = 0;
      uint32_t layer = 0, x = 0, y = 0; /* where the copy begins */
   };
   uint64_t src = 0, dst = 0;
   bool src_linear = false, dst_linear = false;
   uint32_t src_pitch = 0, dst_pitch = 0;
   uint32_t src_line_bytes = 0, dst_line_bytes = 0, lines = 0;
   uint32_t element_bytes = 1;
   Blocks src_blocks, dst_blocks;
   bool fills = false; /* with one word, and reads nothing */
   bool whole = true;  /* no part of an element is left out or goes to another place */
   bool waits = false; /* until those before it are done */
};

struct StreamCounters {
   uint64_t submissions = 0, pushes = 0, words = 0;
   uint64_t packets = 0, macros = 0, command_buffers = 0;
   uint64_t alone = 0; /* of these, the ones of which NVK has written nothing */
   uint64_t draws = 0, dispatches = 0, clears = 0, copies = 0;
   /* Draws of one word each and their packets, and those which begin and end
    * without a macro */
   uint64_t packed_draws = 0, packed_packets = 0, plain_draws = 0;
   uint64_t cbuf_binds = 0, inline_constant_words = 0;
   uint64_t validated_bytes = 0;
};

/* Makes the model lose one write which changes something, to test the checks
 * built on top of it. */
struct StreamFault {
   enum Kind {
      NONE,
      BIND,       /* constant-buffer binding */
      CONSTANT,   /* inline constant */
      STATE,      /* 3D-class method */
      KINDS,
   } kind = NONE;
   uint64_t index = 0;

   /* "bind:N", "constant:N" or "state:N" */
   bool parse(const char *text);
};

class StreamModel {
public:
   StreamModel();
   ~StreamModel();

   /* Feeds one EXEC. Returns false with `error` set on the first problem. */
   /* Windows sends the command buffers of a submission in several parts;
    * 'continues' tells that this is not the first one. */
   bool exec(const nvk_stream_push *pushes, uint32_t count, bool continues = false);

   /* Method state; `method` is a byte address as in the class headers. */
   uint32_t reg3d(uint32_t method) const { return state_[0][method / 4]; }
   uint32_t regcs(uint32_t method) const { return state_[1][method / 4]; }
   const StreamCbuf &cbuf(unsigned group, unsigned slot) const { return cbufs_[group][slot]; }
   /* Not written since the command buffer started, only by an earlier one. */
   bool leftover3d(uint32_t method) const { return owner_[method / 4] == LEFTOVER; }
   static uint32_t leftover_value(uint32_t method) { return 0xbad00000 | method; }
   /* Whether a draw can depend on a method, going by the methods which switch
    * its part of the hardware on or off. */
   bool matters(uint32_t method, bool indexed) const;
   /* The same for a clear; `surfaces` is what NVB197_CLEAR_SURFACE gets. */
   bool matters_to_clear(uint32_t method, uint32_t surfaces) const;
   uint64_t address3d(uint32_t method_hi) const
   {
      return (uint64_t)reg3d(method_hi) << 32 | reg3d(method_hi + 4);
   }

   /* Called after the last instance of each draw, with state still current.
    * One without any vertices is none, however it got here.
    * An occlusion query counts one sample for each of its vertices. */
   std::function<void(const StreamDraw &)> on_draw;
   std::function<void(const uint32_t *qmd)> on_dispatch;
   std::function<void(uint32_t value)> on_clear;
   /* Before the copy takes effect in memory. */
   std::function<void(const StreamCopy &)> on_copy;
   /* Before one of the two classes writes a semaphore, a counter or data from
    * the stream. */
   std::function<void(uint64_t address, uint32_t bytes)> on_store;

   /* Barrier-like methods since the previous draw or dispatch, and as they
    * happen. */
   std::vector<std::string> events;
   std::function<void(uint32_t method, uint32_t value)> on_barrier;

   /* Run every submission through the KMD's own admission code first. */
   bool validate = true;
   StreamCounters counters;
   std::string error;

   /* Written one by one through a single method, by subregion. */
   std::vector<uint32_t> zcull_subregions = std::vector<uint32_t>(256);
   /* Describes them if they changed since the last call, otherwise empty. */
   std::string zcull_changes();

   StreamFault fault;
   uint64_t fault_points[StreamFault::KINDS] = {}; /* writes of each kind so far */
   std::string fault_text;                         /* what was lost */

private:
   struct Mme;
   struct Validator;
   void method(unsigned subc, uint32_t method, uint32_t value);
   void method3d(uint32_t method, uint32_t value);
   bool packed_draw(uint32_t method, uint32_t value);
   void check_topology(uint32_t op);
   void call_macro(uint32_t slot, const uint32_t *params, uint32_t count);
   void copy(uint32_t launch);
   void report(uint32_t operation);
   void semaphore(uint64_t address, uint64_t value, bool one_word);
   void inline_data(unsigned subc, uint32_t method, uint32_t value);
   void store(uint64_t address, const void *data, uint32_t bytes);
   void dispatch();
   bool packets(const uint32_t *words, size_t count, const nvk_stream_push *next, uint32_t left,
                uint32_t *consumed);
   bool lost(StreamFault::Kind kind, uint64_t where, uint64_t old_value, uint64_t value);
   void finish_draw();
   void begin_commands();
   void fail(const std::string &message);
   void fail_at(const char *what, const nvk_stream_push &push, uint32_t index, uint32_t count, size_t at);

   std::vector<uint32_t> state_[8];
   /* Who wrote a 3D-class method last. */
   enum Owner : uint8_t { QUEUE, COMMANDS, KEEPING_MACRO, LEFTOVER };
   std::vector<Owner> owner_;
   Owner writer_ = QUEUE;
   std::vector<uint32_t> shadow_; /* values for a replay, and whose they are */
   std::vector<Owner> shadow_owner_;
   std::set<uint64_t> constants_; /* addresses of the inline constants command buffers wrote */
   StreamCbuf cbufs_[6][18];      /* the last group is what a dispatch gets */
   bool cbuf_owned_[5][18] = {};  /* set by command buffers */
   StreamCbuf selector_;
   uint32_t load_offset_ = 0;
   uint64_t samples_ = 0, vertices_ = 0, time_ = 0; /* see report() */
   std::vector<uint32_t> zcull_shown_ = std::vector<uint32_t>(256);
   std::vector<uint32_t> qmd_;
   std::map<uint64_t, uint32_t> qmd_patches_; /* which a macro makes before it arrives */
   uint64_t inline_at_ = 0;       /* where the next inline data goes */
   uint32_t inline_left_ = 0;
   StreamDraw pending_;
   bool in_draw_ = false;
   bool expanding_ = false; /* methods come from a macro or a packed draw instead of a packet */
   std::unique_ptr<Mme> mme_;
   std::unique_ptr<Validator> validator_;
};

/* Readable name of a 3D-class method for diffs. */
const char *stream_method_name(uint32_t method);
/* Does the method hold state which a draw or clear depends on? Bindings,
 * triggers and inline data do not count. */
bool stream_is_state(uint32_t method);
/* Is it the upper half of an address? The lower half follows it. */
bool stream_is_address(uint32_t method);

#endif
