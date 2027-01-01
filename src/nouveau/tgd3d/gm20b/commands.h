/* SPDX-License-Identifier: MIT
 *
 * Memory for the commands which tgd3d records itself.
 *
 * The kernel takes a copy of the commands along with a submission, so this is
 * ordinary memory which no GPU has to reach, and the next recording can use it
 * as soon as the last one is submitted. It comes in pieces. One of them is as
 * long as the commands of a submission may be, and in front of these there is
 * room for the header. The last words of each are for what a submission has to
 * end with, see native_grow().
 *
 * NVK still records what tgd3d does not. Then its command buffer takes over
 * the words from here one after the other, see hand_over().
 */
#pragma once

#include <new>
#include <stdint.h>

namespace tgd3d {

class CommandMemory {
public:
   static constexpr uint32_t PIECE_WORDS = 16384, HEADER_WORDS = 8, LAST_WORDS = 4;
   /* So many of them are in use. Tests take less, and so see the end of more. */
#ifdef TGD3D_NATIVE_CHECKS
   static inline uint32_t length = PIECE_WORDS;
   friend struct CommandMemoryCheck;
#else
   static constexpr uint32_t length = PIECE_WORDS;
#endif

   /* Where the next words go, and where they have to end, except for the last
    * ones of a piece. Null unless there is a recording. While a render pass is
    * open its words are behind these, see NativeState. */
   uint32_t *next = nullptr, *end = nullptr;

   CommandMemory() = default;
   ~CommandMemory() { destroy(); }
   CommandMemory(const CommandMemory &) = delete;
   CommandMemory &operator=(const CommandMemory &) = delete;

   /* The memory for all recordings which are not especially long. False if there is none. */
   bool create()
   {
      if (!first)
         first = add();
      return first;
   }
   bool usable() const { return first; }
   void destroy()
   {
      free_from(first);
      first = piece = handed = nullptr;
      next = end = nullptr;
   }

   void begin()
   {
      handed = first;
      enter(first);
   }

   /* Goes on in another piece. Without memory for that it is this one again,
    * from its start: the commands are lost, and the caller has to see to it
    * that nothing of them is ever executed. */
   bool grow()
   {
      piece->to = count();
      if (!piece->following)
         piece->following = add();
      const bool found = piece->following;
      enter(found ? piece->following : piece);
      return found;
   }

   /* Are there words which hand_over() has not seen? */
   bool pending() const { return next && (handed != piece || count() != piece->from); }

   /* Calls hand(words, count, header) for those, in order. With `header` there
    * is room for one in front of them. */
   template<typename Hand> void hand_over(Hand &&hand)
   {
      piece->to = count();
      for (;; handed = handed->following) {
         if (handed->from != handed->to)
            hand(handed->words + handed->from, handed->to - handed->from, handed->from == 0);
         handed->from = handed->to;
         if (handed == piece)
            break;
      }
   }

   /* Nobody needs the words any more. */
   void finish()
   {
      next = end = nullptr;
      if (pieces > KEPT)
         trim();
   }

private:
   struct Piece {
      Piece *following;
      uint32_t from, to; /* the words for hand_over(); `to` is that of a full piece */
      alignas(8) uint32_t header[HEADER_WORDS];
      uint32_t words[PIECE_WORDS];
   };
   /* What stays for the next recording even if none was that long lately. */
   static constexpr uint32_t KEPT = 16;

   Piece *add()
   {
      Piece *p = new (std::nothrow) Piece;
      if (p) {
         p->following = nullptr;
         ++pieces;
      }
      return p;
   }
   void enter(Piece *p)
   {
      piece = p;
      p->from = 0;
      next = p->words;
      end = p->words + length - LAST_WORDS;
   }
   uint32_t count() const { return uint32_t(next - piece->words); }
   void free_from(Piece *p)
   {
      while (p) {
         Piece *following = p->following;
         delete p;
         --pieces;
         p = following;
      }
   }
   /* All the last recording had stay as well: the next one may be the same. */
   void trim()
   {
      Piece *last = first;
      bool used = last == piece;
      for (uint32_t n = 1; last && (n < KEPT || !used); ++n) {
         last = last->following;
         used |= last == piece;
      }
      if (last) {
         free_from(last->following);
         last->following = nullptr;
      }
   }

   Piece *first = nullptr, *piece = nullptr, *handed = nullptr;
   uint32_t pieces = 0;
};

} // namespace tgd3d
