/* SPDX-License-Identifier: MIT */
/* When presents overlap, in virtual time.  No thread, no GPU and no window:
 * nvk-present-check has them.
 */
#include "../wsi_win32_present_overlap.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %u: %s\n", __LINE__, #x); exit(1); } } while (0)
#define PERIOD INT64_C(100000)

static int64_t
max64(int64_t a, int64_t b)
{
   return a > b ? a : b;
}

/* An application, a GPU and a display, see wsi_win32_queue_present() */
struct sim {
   struct wsi_win32_present_overlap overlap;
   int64_t now;      /* The application is here. */
   int64_t gpu_free; /* when the GPU is done with the last frame */
   int64_t shown;    /* when that is on the screen */
   uint32_t frames, overlapped;
};

struct load {
   int64_t record, gpu, copy;
};

static void
start(struct sim *s, int64_t period)
{
   *s = (struct sim) {.now = PERIOD / 3};
   wsi_win32_present_overlap_init(&s->overlap, period);
}

/* Returns whether vkQueuePresentKHR() came back before the frame was shown. */
static bool
draw(struct sim *s, struct load load)
{
   s->now += load.record;
   const int64_t done = max64(s->now, s->gpu_free) + load.gpu;
   const int64_t before = s->shown;
   s->gpu_free = done;
   s->shown = ((max64(done, before) + load.copy) / PERIOD + 1) * PERIOD;
   s->frames++;

   const bool waited = before > s->now;
   s->now = max64(s->now, before);
   if (s->overlap.active) {
      wsi_win32_present_overlap_queued(&s->overlap, waited && done <= s->now);
      s->overlapped++;
      return true;
   }
   s->now = s->shown;
   wsi_win32_present_overlap_shown(&s->overlap, s->now);
   return false;
}

static double
periods_per_frame(struct sim *s, struct load load, uint32_t frames)
{
   const int64_t begin = s->shown;
   for (uint32_t i = 0; i < frames; i++)
      draw(s, load);
   return (double)(s->shown - begin) / PERIOD / frames;
}

static void
check_load(struct load load)
{
   struct sim s;
   const int64_t all = load.record + load.gpu + load.copy;

   /* The way without overlap: a frame starts right after a composition. */
   start(&s, 0);
   draw(&s, load);
   const double one_by_one = periods_per_frame(&s, load, 100);
   CHECK(s.overlapped == 0);
   CHECK(one_by_one == (double)(all / PERIOD + 1));

   start(&s, PERIOD);
   draw(&s, load);
   draw(&s, load);
   CHECK(s.overlapped == 0); /* One frame says nothing yet. */
   if (all < PERIOD) {
      /* on time: the frame is shown when the present returns, every time */
      periods_per_frame(&s, load, 1000);
      CHECK(s.overlapped == 0);
      return;
   }

   /* too late: the very next frame overlaps */
   CHECK(draw(&s, load));
   periods_per_frame(&s, load, 5000);
   const double periods = periods_per_frame(&s, load, 5000);
   CHECK(periods <= one_by_one + 0.001);

   /* One of them can be busy all the time, copies end with a composition, and
    * a present only returns after the frame before has been shown: two frames
    * take as long as one takes from its start to the screen. */
   double bound = (double)max64(max64(load.record, load.gpu), (load.copy / PERIOD + 1) * PERIOD) / PERIOD;
   if (bound < one_by_one / 2)
      bound = one_by_one / 2;
   CHECK(periods >= bound - 0.001);
   CHECK(periods <= bound + 0.34);
   CHECK(one_by_one - periods >= (one_by_one - bound) * 2 / 3 - 0.02);
   /* nothing is lost where the GPU or the application has enough to do to
    * wait for nobody */
   if (load.record + load.copy + PERIOD < load.gpu || load.gpu + load.copy + PERIOD < load.record)
      CHECK(periods <= bound + 0.001);
}

int
main(void)
{
   /* all kinds of loads in steps of 4 % of a period */
   uint32_t loads = 0;
   for (int64_t record = 0; record <= 2 * PERIOD; record += PERIOD / 25) {
      for (int64_t gpu = 0; gpu <= 3 * PERIOD; gpu += PERIOD / 25) {
         for (int64_t copy = 0; copy <= PERIOD * 3 / 2; copy += PERIOD / 5) {
            check_load((struct load) {record + 7, gpu + 11, copy + 13});
            loads++;
         }
      }
   }

   /* After a late frame everything is on time again.  It takes a few frames
    * to find out, and never overlaps again. */
   struct sim s;
   const struct load light = {PERIOD / 10, PERIOD / 3, PERIOD / 10}, heavy = {PERIOD / 10, PERIOD, PERIOD / 10};
   start(&s, PERIOD);
   for (uint32_t i = 0; i < 100; i++)
      draw(&s, light);
   CHECK(s.overlapped == 0);
   draw(&s, heavy);
   CHECK(s.overlapped == 0);
   uint32_t frames = 0;
   while (draw(&s, light))
      CHECK(++frames <= WSI_WIN32_OVERLAP_MIN_PATIENCE + 1);
   s.overlapped = 0;
   for (uint32_t i = 0; i < 1000; i++)
      draw(&s, light);
   CHECK(s.overlapped == 0);

   /* Everything but the copy fits into a period.  So frames are always ready
    * when they overlap, and late when they don't.  Every try costs a period
    * and they become rare. */
   start(&s, PERIOD);
   const struct load tight = {PERIOD / 5, PERIOD * 7 / 10, PERIOD / 5};
   uint32_t tries = 0;
   for (uint32_t i = 0; i < 20000; i++)
      tries += !draw(&s, tight);
   CHECK(tries >= 20000 / WSI_WIN32_OVERLAP_MAX_PATIENCE);
   CHECK(tries <= 3 * 20000 / WSI_WIN32_OVERLAP_MAX_PATIENCE + 30);
   CHECK(periods_per_frame(&s, tight, 10000) < 1.01);
   /* A real change is still found. */
   frames = 0;
   while (draw(&s, light))
      CHECK(++frames <= WSI_WIN32_OVERLAP_MAX_PATIENCE + 1);
   for (uint32_t i = 0; i < 1000; i++)
      CHECK(!draw(&s, light));
   /* and that makes it curious again */
   draw(&s, heavy);
   for (frames = 0; draw(&s, light); frames++)
      CHECK(frames <= 2 * WSI_WIN32_OVERLAP_MIN_PATIENCE);

   /* An application which pauses, for however long, is no reason to keep
    * frames from the screen for long. */
   start(&s, PERIOD);
   for (uint32_t i = 0; i < 50; i++) {
      s.now += PERIOD * (1 + i * i);
      s.overlapped = 0;
      for (uint32_t j = 0; j < 100; j++)
         draw(&s, light);
      CHECK(s.overlapped <= 2 * WSI_WIN32_OVERLAP_MIN_PATIENCE);
   }

   /* any mix: no more than one frame is ever on its way, and no frame takes
    * longer than without overlap */
   srand(1);
   for (uint32_t i = 0; i < 2000; i++) {
      struct sim other;
      start(&s, PERIOD);
      start(&other, 0);
      struct load load = heavy;
      for (uint32_t j = 0; j < 300; j++) {
         if (rand() % 20 == 0) {
            load.record = rand() % PERIOD * (rand() % 3);
            load.gpu = rand() % PERIOD * (rand() % 3);
            load.copy = rand() % PERIOD / 2;
         }
         const int64_t before = s.shown;
         draw(&s, load);
         draw(&other, load);
         CHECK(s.now >= before);
         CHECK(s.shown > before);
      }
      CHECK(s.shown <= other.shown + 2 * PERIOD);
   }

   printf("PASS: %u loads\n", loads);
   return 0;
}
