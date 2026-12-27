/* SPDX-License-Identifier: MIT */
#ifndef WSI_WIN32_PRESENT_OVERLAP_H
#define WSI_WIN32_PRESENT_OVERLAP_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* CPU presentation waits until the GPU has finished a frame, copies it to the
 * window and waits for the compositor.  As long as frames make it from one
 * present to the next in one display period, vkQueuePresentKHR() does all of
 * that itself.  Nothing has less latency than returning when the frame is on
 * the screen.
 *
 * If they don't, that leaves the GPU and the calling thread without work until
 * the composition after next: a frame which takes 17 ms is shown for 33 ms.
 * Such frames overlap.  Another thread does the same work in the same order,
 * and vkQueuePresentKHR() only waits for the frame before.  So no more than
 * one frame is on its way when it returns.
 *
 * While frames overlap, nobody can tell how long they would take otherwise.
 * If several in a row were ready in time and only had to wait for the one
 * before, the display is what limits them, and it is worth a try without.
 * When that fails, the next try takes twice as many of them.
 */
#define WSI_WIN32_OVERLAP_MIN_PATIENCE 8
#define WSI_WIN32_OVERLAP_MAX_PATIENCE 512

struct wsi_win32_present_overlap {
   /** Display period in ticks of the clock which the caller uses, 0 to never
    * overlap
    */
   int64_t period;

   /** Whether the next frame is handed over to the other thread */
   bool active;

   /** When the last present returned.  0 if that says nothing about how long
    * the next frame takes.
    */
   int64_t returned;

   /** Frames in a row which were ready but had to wait for the one before */
   uint32_t held;
   /** How many of them it takes for a try without overlap */
   uint32_t patience;
   /** Frames in a row which made it without overlap */
   uint32_t on_time;
};

static inline void
wsi_win32_present_overlap_init(struct wsi_win32_present_overlap *overlap,
                               int64_t period)
{
   memset(overlap, 0, sizeof(*overlap));
   overlap->period = period;
   overlap->patience = WSI_WIN32_OVERLAP_MIN_PATIENCE / 2;
}

/** vkQueuePresentKHR() has presented a frame itself and is about to return */
static inline void
wsi_win32_present_overlap_shown(struct wsi_win32_present_overlap *overlap,
                                int64_t now)
{
   const int64_t returned = overlap->returned;
   overlap->returned = now;
   if (overlap->period == 0 || returned == 0)
      return;

   if (now - returned <= overlap->period + overlap->period / 2) {
      overlap->on_time++;
      return;
   }

   /* This one has missed a composition, and so will the next. */
   overlap->active = true;
   overlap->held = 0;
   if (overlap->on_time >= overlap->patience) {
      overlap->patience = WSI_WIN32_OVERLAP_MIN_PATIENCE;
   } else if (overlap->patience < WSI_WIN32_OVERLAP_MAX_PATIENCE) {
      overlap->patience *= 2;
   }
}

/** A frame has been handed over
 *
 * \param held    It was ready when the frame before had been shown, and has
 *                waited for that
 */
static inline void
wsi_win32_present_overlap_queued(struct wsi_win32_present_overlap *overlap,
                                 bool held)
{
   overlap->held = held ? overlap->held + 1 : 0;
   if (overlap->held < overlap->patience)
      return;

   overlap->active = false;
   overlap->on_time = 0;
   /* The next present waits for two frames, this one and its own. */
   overlap->returned = 0;
}

#endif
