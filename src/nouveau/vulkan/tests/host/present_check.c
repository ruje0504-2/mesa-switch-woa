/* SPDX-License-Identifier: MIT
 *
 * Checks how frames get from vkQueuePresentKHR() to a window on Windows.
 *
 * Driver, WSI and GDI are the real ones.  The kernel is kmt_model.c, with a
 * GPU that takes as long as a case says.  The compositor is a thread in here
 * which looks at the windows once per period.
 *
 * A submission that renders notes down which frame its image holds when it is
 * done, and the copy for the CPU paints the colour of that frame.  Whoever
 * reads pixels too early, reuses an image too early, leaves out a frame or
 * shows it in the wrong order shows a wrong colour in the window.  So does
 * whoever reads old lines of the cache, or lets them get back to the memory.
 *
 * nvk-present-check [sync] [uncached] [d3d11] [case]
 *
 * With "sync", presents must not overlap.  With "uncached", the driver may not
 * use memory which the CPU maps through its cache.  With "d3d11", it is asked to
 * present with D3D11 (MESA_WSI_WIN32_D3D11).  There is no such device for the
 * adapter of the model, so that every swapchain has to go back to GDI.  Times are
 * only compared if the compositor itself has been on time, and with plenty of
 * room.
 */
#include <windows.h>
#undef CreateSemaphore /* it is a function of Vulkan as well */
#include <dwmapi.h>
#include <process.h>
#include <timeapi.h>

#include "nvk_host.h"
#include "kmt_model.h"
#include "stream_shim.h"

#include <math.h>
#include <stdarg.h>
#include <string.h>

#include <vulkan/vulkan_win32.h>

#include "cl90b5.h"
#include "nv_push.h"
#include "nvk_device.h"
#include "nvk_physical_device.h"
#include "command_stream.h"
#include "vulkan/wsi/wsi_common_private.h"

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vk_icdGetInstanceProcAddr(VkInstance instance, const char *name);

#define PRESENT_INSTANCE_FUNCS(X)                                             \
   X(CreateWin32SurfaceKHR)                                                   \
   X(DestroySurfaceKHR)                                                       \
   X(GetPhysicalDeviceSurfaceCapabilitiesKHR)
#define PRESENT_DEVICE_FUNCS(X)                                               \
   X(CreateSwapchainKHR)                                                      \
   X(DestroySwapchainKHR)                                                     \
   X(GetSwapchainImagesKHR)                                                   \
   X(AcquireNextImageKHR)                                                     \
   X(QueuePresentKHR)

enum {
   PERIOD_MS = 40, /* long enough for whatever delays a thread now and then */
   MAX_IMAGES = 4,
   MAX_FRAMES = 1000,
   MAX_LOOKS = 4000,
   WINDOWS = 2,
};

static struct nvk_host host;
static struct {
#define X(name) PFN_vk##name name;
   PRESENT_INSTANCE_FUNCS(X)
   PRESENT_DEVICE_FUNCS(X)
#undef X
} vk;

static bool never_overlaps, never_cached, with_d3d11;
static const char *case_name = "";
static volatile LONG failures;

static void __attribute__((format(printf, 1, 2)))
fail(const char *format, ...)
{
   if (InterlockedIncrement(&failures) > 20)
      return;
   va_list args;
   va_start(args, format);
   printf("FAIL: %s: ", case_name);
   vprintf(format, args);
   printf("\n");
   fflush(stdout);
   va_end(args);
}

#define CHECK(expr, ...)                                                      \
   do {                                                                       \
      if (!(expr))                                                            \
         fail(__VA_ARGS__);                                                   \
   } while (0)

static LONGLONG
ticks(void)
{
   LARGE_INTEGER now;
   QueryPerformanceCounter(&now);
   return now.QuadPart;
}

static LONGLONG frequency;

static double
to_ms(LONGLONG t)
{
   return t * 1000.0 / frequency;
}

/* What is shown where */

struct target {
   HWND window;
   HDC own_dc; /* if the class of the window has them */
   VkSurfaceKHR surface;
   VkSwapchainKHR chain;
   VkFormat format;
   uint32_t width, height;
   VkCommandBuffer commands[MAX_IMAGES];
   VkSemaphore rendered[MAX_IMAGES];
   VkSemaphore acquired[MAX_IMAGES]; /* one after another */
   uint32_t presented; /* number of the last frame, over all swapchains */

   /* On the GPU */
   uint32_t image_frame[MAX_IMAGES];
};

static struct target targets[WINDOWS];

/* Bits which tell the channels apart, so that swapped ones are noticed */
static COLORREF
frame_color(uint32_t frame)
{
   const uint32_t check = (frame * 37 + 11) & 63;
   return RGB(0x40 | (frame & 63), 0x80 | (frame >> 6 & 63), 0xc0 | check);
}

/* 0 if that is not the color of any frame */
static uint32_t
color_frame(COLORREF color)
{
   const uint32_t frame = (GetRValue(color) & 63) | (GetGValue(color) & 63) << 6;
   return frame && frame_color(frame) == color ? frame : 0;
}

/* The compositor */

static struct {
   CRITICAL_SECTION lock;
   CONDITION_VARIABLE composed;
   LONGLONG period, start;
   uint32_t generation;
   uint32_t late; /* compositions which came too late */
   HRESULT result; /* of DwmFlush() */
   bool stop;
   bool idle;      /* nothing to compose: DwmFlush() returns at once */
   bool gaps;      /* The swapchain breaks, and frames may be left out. */
   struct {
      uint32_t generation, frame;
      bool gap;
   } looks[WINDOWS][MAX_LOOKS];
   uint32_t look_count[WINDOWS];
   uint32_t shown[WINDOWS]; /* number of the last frame which it has seen */

   /* Where a copy to the window comes from while it is going on */
   const void *reading[WINDOWS];
   uint32_t copy_ms;

   /* The thread which presents */
   DWORD application;
   int priority;
   DPI_AWARENESS_CONTEXT dpi;

   uint32_t threads; /* which have been started */
   bool no_threads;  /* None can be. */
} display;

static void
lock_display(void)
{
   EnterCriticalSection(&display.lock);
}

static void
unlock_display(void)
{
   LeaveCriticalSection(&display.lock);
}

static uint32_t
late_compositions(void)
{
   lock_display();
   const uint32_t count = display.late;
   unlock_display();
   return count;
}

static void
look_at(uint32_t w)
{
   struct target *t = &targets[w];
   /* The observer also runs outside the application thread. Never borrow
    * a window's private DC while the application may still be using it.
    */
   HDC dc = t->window ? GetDCEx(t->window, NULL, DCX_CACHE) : NULL;
   if (!dc)
      return;
   const uint32_t frame = color_frame(GetPixel(dc, t->width / 2, t->height / 2));
   ReleaseDC(t->window, dc);
   if (!frame)
      return;
   const bool gap = display.gaps && frame > display.shown[w] + 1;
   CHECK(frame == display.shown[w] || frame == display.shown[w] + 1 || gap, "window %u shows frame %u after %u", w,
         frame, display.shown[w]);
   display.shown[w] = frame;
   if (display.look_count[w] < MAX_LOOKS) {
      display.looks[w][display.look_count[w]].gap = gap;
      display.looks[w][display.look_count[w]].generation = display.generation;
      display.looks[w][display.look_count[w]++].frame = frame;
   }
}

static unsigned __stdcall
display_main(void *unused)
{
   (void)unused;
   SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
   LONGLONG next = display.start;
   for (;;) {
      next += display.period;
      for (LONGLONG left; (left = next - ticks()) > 0;)
         Sleep(to_ms(left) > 2 ? (DWORD)to_ms(left) - 1 : to_ms(left) > 1);
      lock_display();
      if (display.stop) {
         unlock_display();
         break;
      }
      const LONGLONG late = ticks() - next;
      display.late += late > display.period / 8;
      if (late > display.period)
         next += late;
      display.generation++;
      for (uint32_t w = 0; w < WINDOWS; w++)
         look_at(w);
      WakeAllConditionVariable(&display.composed);
      unlock_display();
   }
   return 0;
}

/* What the WSI gets instead of the system's functions, whether it calls them
 * directly or through the import table.
 */
#define REPLACE(name)                                                         \
   __asm__(".globl " #name "\n.set " #name ", check_" #name "\n");            \
   extern void *const __imp_##name;                                           \
   void *const __imp_##name = (void *)check_##name;

static FARPROC
real(const char *module, const char *name)
{
   FARPROC proc = GetProcAddress(GetModuleHandleA(module), name);
   NVK_HOST_CHECK(proc);
   return proc;
}

static HRESULT WINAPI
check_DwmFlush(void)
{
   lock_display();
   const HRESULT result = display.result;
   if (SUCCEEDED(result) && !display.idle) {
      const uint32_t generation = display.generation;
      while (display.generation == generation)
         SleepConditionVariableCS(&display.composed, &display.lock, INFINITE);
   }
   unlock_display();
   return result;
}
REPLACE(DwmFlush)

static HRESULT WINAPI
check_DwmGetCompositionTimingInfo(HWND window, DWM_TIMING_INFO *info)
{
   if (window || info->cbSize != sizeof(*info))
      return E_INVALIDARG;
   memset(info, 0, sizeof(*info));
   info->cbSize = sizeof(*info);
   info->qpcRefreshPeriod = display.period;
   return S_OK;
}
REPLACE(DwmGetCompositionTimingInfo)

static uint32_t
hash_pixels(const uint32_t *pixels, uint32_t count)
{
   uint32_t hash = 0;
   for (uint32_t i = 0; i < count; i++)
      hash = hash * 31 + pixels[i];
   return hash;
}

static uint32_t
begin_copy(HDC dc, const void *pixels)
{
   const HWND window = WindowFromDC(dc);
   lock_display();
   uint32_t w = 0;
   while (w < WINDOWS - 1 && targets[w].window != window)
      w++;
   CHECK(!display.reading[w], "two copies to window %u at a time", w);
   display.reading[w] = pixels ? pixels : (const void *)&display;
   CHECK(dc != targets[w].own_dc || GetCurrentThreadId() == display.application,
         "another thread uses the DC of the application");
   const uint32_t ms = display.copy_ms;
   CHECK(GetThreadPriority(GetCurrentThread()) == display.priority, "presented with priority %d instead of %d",
         GetThreadPriority(GetCurrentThread()), display.priority);
   CHECK(AreDpiAwarenessContextsEqual(GetThreadDpiAwarenessContext(), display.dpi),
         "presented with another DPI awareness than the caller's");
   unlock_display();
   if (ms)
      Sleep(ms);
   return w;
}

static void
end_copy(uint32_t w)
{
   lock_display();
   display.reading[w] = NULL;
   unlock_display();
}

static int WINAPI
check_StretchDIBits(HDC dc, int x, int y, int width, int height, int from_x, int from_y, int from_width,
                    int from_height, const void *bits, const BITMAPINFO *info, UINT usage, DWORD rop)
{
   static int(WINAPI * proc)(HDC, int, int, int, int, int, int, int, int, const void *, const BITMAPINFO *, UINT,
                             DWORD);
   if (!proc)
      proc = (void *)real("gdi32", "StretchDIBits");
   const uint32_t hash = hash_pixels(bits, width * height);
   const uint32_t w = begin_copy(dc, bits);
   const int result = proc(dc, x, y, width, height, from_x, from_y, from_width, from_height, bits, info, usage, rop);
   CHECK(hash == hash_pixels(bits, width * height), "pixels changed while they were copied to the window");
   end_copy(w);
   return result;
}
REPLACE(StretchDIBits)

static BOOL WINAPI
check_StretchBlt(HDC dc, int x, int y, int width, int height, HDC from, int from_x, int from_y, int from_width,
                 int from_height, DWORD rop)
{
   static BOOL(WINAPI * proc)(HDC, int, int, int, int, HDC, int, int, int, int, DWORD);
   if (!proc)
      proc = (void *)real("gdi32", "StretchBlt");
   const uint32_t w = begin_copy(dc, NULL);
   const BOOL result = proc(dc, x, y, width, height, from, from_x, from_y, from_width, from_height, rop);
   end_copy(w);
   return result;
}
REPLACE(StretchBlt)

static uintptr_t __cdecl
check__beginthreadex(void *security, unsigned stack, _beginthreadex_proc_type start, void *data, unsigned flags,
                    unsigned *id)
{
   static uintptr_t(__cdecl * proc)(void *, unsigned, _beginthreadex_proc_type, void *, unsigned, unsigned *);
   if (!proc)
      proc = (void *)real("ucrtbase", "_beginthreadex");
   lock_display();
   const bool refused = display.no_threads;
   display.threads++;
   unlock_display();
   if (refused) {
      errno = EAGAIN;
      return 0;
   }
   return proc(security, stack, start, data, flags, id);
}
REPLACE(_beginthreadex)

/* The GPU */

enum submission { RENDER, COPY };
struct expected {
   enum submission kind;
   uint32_t count; /* of the targets */
   struct {
      struct target *target;
      VkSwapchainKHR chain;
      uint32_t image, frame;
   } images[WINDOWS];
};
static struct expected expected[64];
static uint32_t expected_first, expected_count;

static struct expected *
expect(enum submission kind)
{
   NVK_HOST_CHECK(expected_count < ARRAYSIZE(expected));
   struct expected *e = &expected[(expected_first + expected_count++) % ARRAYSIZE(expected)];
   *e = (struct expected) {.kind = kind};
   return e;
}

static void
paint(const struct target *t, VkSwapchainKHR handle, uint32_t image)
{
   VK_FROM_HANDLE(wsi_swapchain, chain, handle);
   const struct wsi_image *wsi = chain->get_wsi_image(chain, image);
   CHECK(display.reading[t - targets] != wsi->cpu_map, "frame %u goes where pixels are still read",
         t->image_frame[image]);

   const COLORREF color = frame_color(t->image_frame[image]);
   const bool rgba = t->format == VK_FORMAT_R8G8B8A8_UNORM;
   const uint32_t pixel = 0xff000000u | GetGValue(color) << 8 |
                          (rgba ? GetBValue(color) << 16 | GetRValue(color) :
                                  GetRValue(color) << 16 | GetBValue(color));
   uint8_t *const memory = nvk_kmt_gpu_view(wsi->cpu_map);
   for (uint32_t y = 0; y < t->height; y++) {
      uint32_t *row = (uint32_t *)(memory + (size_t)y * wsi->row_pitches[0]);
      for (uint32_t x = 0; x < t->width; x++)
         row[x] = pixel;
   }
}

/* The driver tries out memory by filling it with the copy engine.  That is the
 * only thing here which does what the commands say.
 */
static uint32_t fills; /* submissions with such commands */
static bool making_chain; /* It only tries out memory then, and waits for it. */
static struct nvk_host_buffer other; /* what the check itself fills that way */

static void
fill(const uint32_t *methods)
{
   const uint64_t to = (uint64_t)methods[NV90B5_OFFSET_OUT_UPPER / 4] << 32 | methods[NV90B5_OFFSET_OUT_LOWER / 4];
   const bool several = methods[NV90B5_LAUNCH_DMA / 4] >> (0 ? NV90B5_LAUNCH_DMA_MULTI_LINE_ENABLE) & 1;
   const uint32_t lines = several ? methods[NV90B5_LINE_COUNT / 4] : 1, words = methods[NV90B5_LINE_LENGTH_IN / 4];
   CHECK(making_chain || to == other.address, "memory is filled when nobody waits for it any more");
   for (uint32_t y = 0; y < lines; y++) {
      uint32_t *line = nvk_stream_map(to + (uint64_t)y * methods[NV90B5_PITCH_OUT / 4], (uint64_t)words * 4);
      CHECK(line, "the memory which is filled is not mapped");
      for (uint32_t x = 0; line && x < words; x++)
         line[x] = methods[NV90B5_SET_REMAP_CONST_A / 4];
   }
}

static bool
range_mapped(void *unused, uint64_t base, uint64_t end, enum tg_gpu_pitch_access access)
{
   (void)unused, (void)access;
   return nvk_stream_mapped(base, end);
}

static bool
run_fills(const struct nvk_stream_push *push)
{
   const uint32_t *const words = push->words, count = push->bytes / 4;
   static uint32_t methods[0x2000 / 4];
   bool any = false;
   for (uint32_t i = 0; i < count;) {
      const uint32_t header = words[i++], type = header >> 29, method = header & 0xfff;
      const uint32_t field = header >> 16 & 0x1fff; /* the number of values, or the only one */
      for (uint32_t j = 0; j < (type == 4 ? 1 : field); j++) {
         const uint32_t value = type == 4 ? field : words[i++];
         const uint32_t at = method + (type == 1 ? j : type == 5 ? min(j, 1) : 0);
         if ((header >> 13 & 7) != SUBC_NV90B5 || at >= ARRAYSIZE(methods))
            continue;
         methods[at] = value;
         if (at == NV90B5_LAUNCH_DMA / 4 && (value >> (0 ? NV90B5_LAUNCH_DMA_REMAP_ENABLE) & 1)) {
            fill(methods);
            any = true;
         }
      }
   }
   if (!any)
      return false;

   uint32_t *const copy = malloc(push->bytes);
   NVK_HOST_CHECK(copy);
   memcpy(copy, words, push->bytes);
   const struct tg_gpu_command_va va = {TG_GPU_VA_LIMIT, TG_GPU_VA_LIMIT - (1u << 20), TG_GPU_VA_LIMIT};
   struct tg_gpu_command_info info = {0};
   struct tg_gpu_program_state programs = {0};
   CHECK(tg_gpu_prepare_command_stream(copy, push->bytes, &va, &info) &&
            tg_gpu_check_stream_mappings(copy, push->bytes, NULL, &programs, range_mapped, NULL),
         "the KMD refuses to fill memory");
   free(copy);
   return true;
}

/* Something has been submitted and is done now. */
static void
execute(void *data, uint32_t channel, const struct nvk_stream_push *pushes, uint32_t count)
{
   (void)data, (void)channel;
   lock_display();
   if (count == 1 && run_fills(pushes)) {
      fills++;
   } else if (expected_count) {
      const struct expected *e = &expected[expected_first];
      expected_first = (expected_first + 1) % ARRAYSIZE(expected);
      expected_count--;
      for (uint32_t i = 0; i < e->count; i++) {
         struct target *t = e->images[i].target;
         const uint32_t image = e->images[i].image, frame = e->images[i].frame;
         if (e->kind == RENDER) {
            t->image_frame[image] = frame;
            continue;
         }
         CHECK(t->image_frame[image] == frame, "frame %u is copied from an image with frame %u", frame,
               t->image_frame[image]);
         paint(t, e->images[i].chain, image);
      }
   }
   unlock_display();
}

/* The application */

/* A call into the kernel which fails while the next swapchain is made */
static struct {
   bool armed, hit;
   enum nvk_kmt_call call;
   uint32_t failed_chains;
} chain_fault;

static void
fail_next_chain(enum nvk_kmt_call call, uint32_t after, int32_t status)
{
   nvk_kmt_fail(call, after, status);
   chain_fault.armed = true;
   chain_fault.call = call;
}

static void
set_making_chain(bool now)
{
   lock_display();
   making_chain = now;
   unlock_display();
}

static void
create_chain_after(struct target *t, VkSwapchainKHR old, uint32_t images)
{
   const VkSwapchainCreateInfoKHR info = {
      .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
      .surface = t->surface,
      .minImageCount = images,
      .imageFormat = t->format,
      .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
      .imageExtent = {t->width, t->height},
      .imageArrayLayers = 1,
      .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
      .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
      .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
      .presentMode = VK_PRESENT_MODE_FIFO_KHR,
      .clipped = VK_TRUE,
      .oldSwapchain = old,
   };
   set_making_chain(true);
   VkResult result = vk.CreateSwapchainKHR(host.device, &info, NULL, &t->chain);
   if (chain_fault.armed) {
      chain_fault.armed = false;
      chain_fault.hit = nvk_kmt_failed(chain_fault.call);
      if (result != VK_SUCCESS && chain_fault.hit) {
         chain_fault.failed_chains++;
         result = vk.CreateSwapchainKHR(host.device, &info, NULL, &t->chain);
      }
   }
   set_making_chain(false);
   NVK_HOST_VK(result);
   if (old) {
      /* Whatever has been presented is on the screen before anything else. */
      const uint32_t w = t - targets;
      lock_display();
      CHECK(display.shown[w] == t->presented, "frame %u is shown when the next swapchain comes, not %u",
            display.shown[w], t->presented);
      unlock_display();
   }
   uint32_t count = MAX_IMAGES;
   VkImage handles[MAX_IMAGES];
   NVK_HOST_VK(vk.GetSwapchainImagesKHR(host.device, t->chain, &count, handles));
   NVK_HOST_CHECK(count == images);
}

static void
create_chain(struct target *t, uint32_t images)
{
   const VkSwapchainKHR old = t->chain;
   create_chain_after(t, old, images);
   vk.DestroySwapchainKHR(host.device, old, NULL);
}

static LRESULT CALLBACK
window_main(HWND window, UINT message, WPARAM w, LPARAM l)
{
   if (message == WM_PAINT) {
      ValidateRect(window, NULL);
      return 0;
   }
   return DefWindowProcW(window, message, w, l);
}

static VkCommandPool command_pool;

static VkCommandBuffer
begin_and_end(VkCommandBuffer commands)
{
   NVK_HOST_VK(host.BeginCommandBuffer(commands, &(VkCommandBufferBeginInfo) {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
   }));
   NVK_HOST_VK(host.EndCommandBuffer(commands));
   return commands;
}

static bool own_dcs; /* for new windows */

static struct target *
create_target(uint32_t w, VkFormat format, uint32_t width, uint32_t height, uint32_t images)
{
   struct target *t = &targets[w];
   lock_display();
   memset(t, 0, sizeof(*t));
   unlock_display();
   t->format = format;
   t->width = width;
   t->height = height;

   HWND window = CreateWindowExW(0, own_dcs ? L"nvk-present-check-own-dc" : L"nvk-present-check", L"",
                                 WS_POPUP | WS_VISIBLE, 0, 0, width, height, NULL, NULL, GetModuleHandleW(NULL), NULL);
   NVK_HOST_CHECK(window);
   if (own_dcs) {
      t->own_dc = GetDC(window);
      NVK_HOST_CHECK(t->own_dc && t->own_dc == GetDC(window));
   }
   for (MSG message; PeekMessageW(&message, NULL, 0, 0, PM_REMOVE);)
      DispatchMessageW(&message);
   NVK_HOST_VK(vk.CreateWin32SurfaceKHR(host.instance, &(VkWin32SurfaceCreateInfoKHR) {
      .sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR,
      .hinstance = GetModuleHandleW(NULL),
      .hwnd = window,
   }, NULL, &t->surface));
   create_chain(t, images);

   const VkSemaphoreCreateInfo semaphore = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
   for (uint32_t i = 0; i < MAX_IMAGES; i++) {
      NVK_HOST_VK(host.CreateSemaphore(host.device, &semaphore, NULL, &t->acquired[i]));
      NVK_HOST_VK(host.CreateSemaphore(host.device, &semaphore, NULL, &t->rendered[i]));
      t->commands[i] = begin_and_end(nvk_host_command_buffer(&host, command_pool));
   }

   lock_display();
   display.shown[w] = 0;
   display.look_count[w] = 0;
   t->window = window;
   unlock_display();
   return t;
}

/* Every frame has been on the screen, one after another. */
static void
check_frames(const struct target *t)
{
   const uint32_t w = t - targets;
   uint32_t last = 0;
   for (uint32_t i = 0; i < display.look_count[w]; i++) {
      const uint32_t frame = display.looks[w][i].frame;
      CHECK(frame == last || frame == last + 1 || display.looks[w][i].gap, "window %u shows frame %u after %u", w,
            frame, last);
      last = frame;
   }
   CHECK(last == t->presented, "window %u shows frame %u at the end instead of %u", w, last, t->presented);
}

static void
destroy_target(struct target *t, bool complete)
{
   vk.DestroySwapchainKHR(host.device, t->chain, NULL);
   lock_display();
   const HWND window = t->window;
   t->window = NULL;
   if (complete)
      check_frames(t);
   unlock_display();
   host.DeviceWaitIdle(host.device);
   for (uint32_t i = 0; i < MAX_IMAGES; i++) {
      host.DestroySemaphore(host.device, t->acquired[i], NULL);
      host.DestroySemaphore(host.device, t->rendered[i], NULL);
      host.FreeCommandBuffers(host.device, command_pool, 1, &t->commands[i]);
   }
   vk.DestroySurfaceKHR(host.instance, t->surface, NULL);
   if (window)
      DestroyWindow(window);
   t->chain = VK_NULL_HANDLE;
}

struct load {
   uint32_t record_ms, gpu_ms, copy_ms;
};

static struct {
   uint32_t at_once;  /* The frame was on the screen when the present returned. */
   uint32_t overlapped;
} presents;

/* For the frame which is that many after the last one that was presented */
static VkResult
acquire(struct target *t, uint32_t ahead, uint64_t timeout_ns, uint32_t *image)
{
   return vk.AcquireNextImageKHR(host.device, t->chain, timeout_ns, t->acquired[(t->presented + ahead) % MAX_IMAGES],
                                 VK_NULL_HANDLE, image);
}

/* Draws a frame for each of the targets and presents them together. */
static VkResult
draw_images(struct target *const *list, const uint32_t *indices, uint32_t count, const struct load *load)
{
   VkSwapchainKHR chains[WINDOWS];
   VkSemaphore semaphores[WINDOWS];
   if (load->record_ms)
      Sleep(load->record_ms);

   for (uint32_t i = 0; i < count; i++) {
      struct target *t = list[i];
      const uint32_t image = indices[i];
      lock_display();
      struct expected *render = expect(RENDER);
      render->count = 1;
      render->images[0].target = t;
      render->images[0].image = image;
      render->images[0].frame = t->presented + 1;
      unlock_display();
      nvk_kmt_set_duration(load->gpu_ms * 1000 / count);
      const uint64_t before = nvk_kmt_get_counts().submissions;
      const VkResult result = host.QueueSubmit2(host.queue, 1, &(VkSubmitInfo2) {
         .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
         .waitSemaphoreInfoCount = 1,
         .pWaitSemaphoreInfos = &(VkSemaphoreSubmitInfo) {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = t->acquired[t->presented % MAX_IMAGES],
            .stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
         },
         .commandBufferInfoCount = 1,
         .pCommandBufferInfos = &(VkCommandBufferSubmitInfo) {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
            .commandBuffer = t->commands[image],
         },
         .signalSemaphoreInfoCount = 1,
         .pSignalSemaphoreInfos = &(VkSemaphoreSubmitInfo) {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = t->rendered[image],
            .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
         },
      }, VK_NULL_HANDLE);
      if (result != VK_SUCCESS)
         return result;
      CHECK(nvk_kmt_get_counts().submissions == before + 1, "a frame takes several submissions");
      chains[i] = t->chain;
      semaphores[i] = t->rendered[image];
   }

   /* All images are copied at once. */
   lock_display();
   struct expected *copy = expect(COPY);
   copy->count = count;
   for (uint32_t i = 0; i < count; i++) {
      copy->images[i].target = list[i];
      copy->images[i].chain = list[i]->chain;
      copy->images[i].image = indices[i];
      copy->images[i].frame = list[i]->presented + 1;
   }
   display.copy_ms = load->copy_ms;
   display.application = GetCurrentThreadId();
   display.priority = GetThreadPriority(GetCurrentThread());
   display.dpi = GetThreadDpiAwarenessContext();
   unlock_display();
   nvk_kmt_set_duration(100);
   const uint64_t before = nvk_kmt_get_counts().submissions;
   const VkResult result = vk.QueuePresentKHR(host.queue, &(VkPresentInfoKHR) {
      .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
      .waitSemaphoreCount = count,
      .pWaitSemaphores = semaphores,
      .swapchainCount = count,
      .pSwapchains = chains,
      .pImageIndices = indices,
   });
   if (result != VK_SUCCESS)
      return result;
   CHECK(nvk_kmt_get_counts().submissions == before + 1, "presenting %u images takes several submissions", count);

   lock_display();
   for (uint32_t i = 0; i < count; i++) {
      const uint32_t frame = ++list[i]->presented, shown = display.shown[list[i] - targets];
      if (display.idle || !list[i]->window)
         continue; /* Nobody looks. */
      CHECK(shown + 1 >= frame, "the present of frame %u returns when only %u has been shown", frame, shown);
      if (shown == frame)
         presents.at_once++;
      else
         presents.overlapped++;
      CHECK(shown == frame || !never_overlaps, "the present of frame %u returns too early", frame);
   }
   unlock_display();
   return VK_SUCCESS;
}

static VkResult
draw_frame(struct target *const *list, uint32_t count, const struct load *load)
{
   uint32_t indices[WINDOWS];
   for (uint32_t i = 0; i < count; i++) {
      /* There are at least two images and at most one frame is on its way. */
      const VkResult result = acquire(list[i], 0, 0, &indices[i]);
      if (result != VK_SUCCESS) {
         CHECK(result < 0, "no image when a present has returned: %d", result);
         return result;
      }
   }
   return draw_images(list, indices, count, load);
}

/* Periods per frame between two frames of the first window, if they have been seen */
static double
frame_periods(uint32_t first, uint32_t last)
{
   uint32_t from = 0, to = 0;
   lock_display();
   for (uint32_t i = display.look_count[0]; i-- > 0;) {
      if (display.looks[0][i].frame == first)
         from = display.looks[0][i].generation;
      if (display.looks[0][i].frame == last)
         to = display.looks[0][i].generation;
   }
   unlock_display();
   return from && to ? (double)(to - from) / (last - first) : NAN;
}

static void
draw_frames(struct target *t, uint32_t frames, const struct load *load)
{
   for (uint32_t i = 0; i < frames; i++) {
      const VkResult result = draw_frame(&t, 1, load);
      CHECK(result == VK_SUCCESS, "frame %u of %u: error %d", i, frames, result);
      if (result != VK_SUCCESS)
         return;
   }
}

/* Frame times */

static void
case_loads(void)
{
   static const struct load loads[] = {
      /* fits into a period */
      {0, 5, 0}, {5, 15, 5}, {15, 5, 0},
      /* doesn't, but nothing alone takes longer than one */
      {2, 44, 0}, {2, 30, 12}, {20, 30, 0}, {25, 25, 5}, {30, 32, 0},
      /* some part does */
      {2, 60, 0}, {60, 5, 0}, {60, 60, 0}, {5, 100, 5}, {50, 100, 0},
   };
   enum { FRAMES = 24, SKIPPED = 6 };
   printf("%28s %17s %10s\n", "", "periods per frame", "");
   printf("%8s %8s %8s   %8s %8s\n", "record", "GPU", "copy", "measured", "at least");
   for (uint32_t i = 0; i < ARRAYSIZE(loads); i++) {
      const struct load *l = &loads[i];
      struct target *t = create_target(0, VK_FORMAT_B8G8R8A8_UNORM, 64, 48, 3);
      memset(&presents, 0, sizeof(presents));
      const uint32_t late = late_compositions();
      draw_frames(t, FRAMES, l);
      const bool on_time = late_compositions() == late;
      destroy_target(t, true);

      const double periods = frame_periods(1 + SKIPPED, FRAMES);
      const uint32_t all = l->record_ms + l->gpu_ms + l->copy_ms;
      const uint32_t longest = max(l->record_ms, max(l->gpu_ms, l->copy_ms));
      /* The copy waits for the composition of the frame before. */
      const double one_by_one = ceil((all + 0.5) / PERIOD_MS);
      const double at_least = max((double)longest / PERIOD_MS, 1.0);
      printf("%6u ms %5u ms %5u ms   %8.2f %8.2f   %u at once, %u overlapped%s\n", l->record_ms, l->gpu_ms,
             l->copy_ms, periods, never_overlaps ? one_by_one : at_least, presents.at_once, presents.overlapped,
             on_time ? "" : ", compositor late");
      if (all <= PERIOD_MS * 3 / 4)
         CHECK(presents.overlapped == 0 || !on_time, "%u frames which are on time overlap", presents.overlapped);
      if (!on_time)
         continue;
      if (never_overlaps) {
         CHECK(fabs(periods - one_by_one) < 0.3, "%.2f periods per frame instead of %.2f", periods, one_by_one);
      } else if (all > PERIOD_MS) {
         CHECK(presents.overlapped >= FRAMES / 2, "only %u late frames overlap", presents.overlapped);
         CHECK(periods < at_least + 0.4 * (one_by_one - at_least) + 0.2, "%.2f periods per frame instead of %.2f",
               periods, at_least);
      }
   }
}

/* From one kind of load to another and back */
static void
case_changes(void)
{
   static const struct load light = {2, 10, 0}, heavy = {2, 50, 0};
   struct target *t = create_target(0, VK_FORMAT_B8G8R8A8_UNORM, 64, 48, 2);
   for (uint32_t i = 0; i < 3; i++) {
      draw_frames(t, 12, &heavy);
      memset(&presents, 0, sizeof(presents));
      /* After a late composition, light frames overlap again for a while. */
      const uint32_t missed = late_compositions();
      draw_frames(t, 30, &light);
      const uint32_t late = presents.overlapped;
      memset(&presents, 0, sizeof(presents));
      draw_frames(t, 8, &light);
      const bool on_time = late_compositions() == missed;
      printf("%u of 30 light frames after heavy ones overlap, %u of the next 8%s\n", late, presents.overlapped,
             on_time ? "" : ", compositor late");
      CHECK(presents.overlapped == 0 || !on_time, "light frames still overlap");
   }
   destroy_target(t, true);
}

/* All ways from the image to the window, and other image counts */
static void
case_formats(void)
{
   static const struct {
      VkFormat format;
      uint32_t width, height, images;
   } kinds[] = {
      {VK_FORMAT_B8G8R8A8_UNORM, 64, 64, 2}, {VK_FORMAT_B8G8R8A8_SRGB, 32, 17, 3},
      {VK_FORMAT_R8G8B8A8_UNORM, 64, 48, 2}, {VK_FORMAT_B8G8R8A8_UNORM, 75, 33, 4}, /* rows with a gap */
   };
   for (uint32_t i = 0; i < ARRAYSIZE(kinds); i++) {
      /* on behalf of another kind of thread, too */
      const HANDLE self = GetCurrentThread();
      const int priority = GetThreadPriority(self);
      const DPI_AWARENESS_CONTEXT dpi = GetThreadDpiAwarenessContext();
      SetThreadPriority(self, i & 1 ? THREAD_PRIORITY_ABOVE_NORMAL : THREAD_PRIORITY_NORMAL);
      SetThreadDpiAwarenessContext(i & 2 ? DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE : DPI_AWARENESS_CONTEXT_UNAWARE);

      own_dcs = i >= 2;

      struct target *t =
         create_target(0, kinds[i].format, kinds[i].width, kinds[i].height, kinds[i].images);
      draw_frames(t, 4, &(struct load) {5, 5, 0});
      draw_frames(t, 8, &(struct load) {5, 50, 5});
      destroy_target(t, true);
      own_dcs = false;

      SetThreadDpiAwarenessContext(dpi);
      SetThreadPriority(self, priority);
   }
}

/* Swapchains come and go while a frame is on its way. */
static void
case_swapchains(void)
{
   static const struct load heavy = {0, 50, 5};
   struct target *t = create_target(0, VK_FORMAT_B8G8R8A8_UNORM, 64, 48, 2);
   for (uint32_t i = 0; i < 4; i++) {
      draw_frames(t, 5 + i, &heavy);
      create_chain(t, 2 + i % 3);
   }
   draw_frames(t, 5, &heavy);

   /* An image which has been acquired can still be presented when the next
    * swapchain is there. */
   for (uint32_t i = 0; i < 2; i++) {
      uint32_t image, first;
      NVK_HOST_VK(acquire(t, 0, 0, &image));
      const VkSwapchainKHR before = t->chain;
      t->chain = VK_NULL_HANDLE;
      create_chain_after(t, before, 2);
      const VkSwapchainKHR next = t->chain;
      NVK_HOST_VK(acquire(t, 1, 0, &first));

      t->chain = before;
      NVK_HOST_VK(draw_images(&t, &image, 1, &heavy));
      lock_display();
      CHECK(display.shown[0] == t->presented, "the last frame of a swapchain comes after the next one");
      unlock_display();
      t->chain = next;
      if (!i)
         vk.DestroySwapchainKHR(host.device, before, NULL);
      NVK_HOST_VK(draw_images(&t, &first, 1, &heavy));
      draw_frames(t, 4, &heavy);
      if (i)
         vk.DestroySwapchainKHR(host.device, before, NULL);
   }
   destroy_target(t, true);

   for (uint32_t i = 0; i < 5; i++) {
      t = create_target(0, VK_FORMAT_B8G8R8A8_UNORM, 64, 48, 2);
      draw_frames(t, i, &heavy);
      destroy_target(t, true);
   }
}

/* What has been presented last is in the window, and nothing else comes. */
static void
check_window(const struct target *t, const char *when)
{
   const uint32_t w = t - targets;
   lock_display();
   for (uint32_t i = 0; i < 2 || (i < 10 && display.shown[w] != t->presented); i++) {
      const uint32_t generation = display.generation;
      while (display.generation == generation)
         SleepConditionVariableCS(&display.composed, &display.lock, INFINITE);
   }
   CHECK(display.shown[w] == t->presented, "%s: window %u shows frame %u instead of %u", when, w, display.shown[w],
         t->presented);
   unlock_display();
}

/* An image of a swapchain only comes when the next one has already been on the
 * screen.  By default it gets there as well.  With "d3d11" the swapchains of a
 * window have an order, those which go back to GDI and the very first one too,
 * and an older one must not cover a newer one again.
 */
static void
case_replaced(void)
{
   static const struct load heavy = {0, 20, 0};
   static const uint64_t second = 1000000000;
   for (uint32_t round = 0; round < 2; round++) {
      struct target *t =
         create_target(0, round ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_B8G8R8A8_UNORM, 64, 48, 3);
      for (uint32_t i = 0; i < 4; i++) {
         const uint32_t newer = 1 + i % 2; /* frames before the late one */
         uint32_t early, late;
         draw_frames(t, (round + i) % 3, &heavy);
         NVK_HOST_VK(acquire(t, 0, second, &early));
         NVK_HOST_VK(acquire(t, 1 + newer, second, &late));

         /* One which has not shown anything yet does not count, and never
          * will if it goes away like that. */
         const VkSwapchainKHR before = t->chain;
         create_chain_after(t, before, 3);
         if (i & 2) {
            vk.DestroySwapchainKHR(host.device, t->chain, NULL);
            t->chain = VK_NULL_HANDLE;
         }
         VkSwapchainKHR next = t->chain;
         t->chain = before;
         NVK_HOST_VK(draw_images(&t, &early, 1, &heavy));
         check_window(t, "before the next swapchain shows anything");

         if (next == VK_NULL_HANDLE) {
            create_chain_after(t, VK_NULL_HANDLE, 3);
            next = t->chain;
         }
         t->chain = next;
         draw_frames(t, newer, &heavy);
         check_window(t, "with the next swapchain");

         /* The old chain is retired. We may still present the image acquired
          * above, but must not acquire from it again (VUID 01285).
          * look_at() also checks frame order at each composition.
          */
         t->chain = before;
         const VkResult result = draw_images(&t, &late, 1, &heavy);
         CHECK(result == (with_d3d11 ? VK_ERROR_OUT_OF_DATE_KHR : VK_SUCCESS), "a late frame ends with %d", result);
         if (result != VK_SUCCESS) {
            /* A rejected present need not wait for its copy. The two chains
             * share command buffers and semaphores by image index. Finish
             * queued work before destroying the old chain or reusing either.
             */
            NVK_HOST_VK(host.DeviceWaitIdle(host.device));
            lock_display();
            if (expected_count) {
               /* A rejection before submitting the copy leaves just its
                * expectation and potentially the render signal behind. */
               const struct expected *e = &expected[expected_first];
               NVK_HOST_CHECK(expected_count == 1 && e->kind == COPY && e->count == 1 &&
                              e->images[0].chain == before && e->images[0].image == late);
               expected_count = 0;
            }
            unlock_display();
            const VkSemaphoreCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            host.DestroySemaphore(host.device, t->rendered[late], NULL);
            NVK_HOST_VK(host.CreateSemaphore(host.device, &info, NULL, &t->rendered[late]));
         }
         check_window(t, "after a late frame");

         t->chain = next;
         if (i % 3)
            vk.DestroySwapchainKHR(host.device, before, NULL);
         draw_frames(t, 2, &heavy);
         check_window(t, "after the frames which follow");
         if (!(i % 3))
            vk.DestroySwapchainKHR(host.device, before, NULL);
      }
      destroy_target(t, true);
   }
}

/* Two windows, with a present for both of them */
static void
case_windows(void)
{
   struct target *list[WINDOWS];
   for (uint32_t w = 0; w < WINDOWS; w++)
      list[w] = create_target(w, VK_FORMAT_B8G8R8A8_UNORM, 64, 48, 3);
   for (uint32_t i = 0; i < 20; i++)
      NVK_HOST_VK(draw_frame(list, WINDOWS, &(struct load) {2, 30, 5}));
   printf("%.2f periods per frame of two windows\n", frame_periods(6, 20));
   for (uint32_t w = 0; w < WINDOWS; w++)
      destroy_target(list[w], true);
}

/* Every present returns whether the swapchain still works, at the latest with
 * the next call.
 */
static uint32_t
draw_until_error(struct target *t, VkResult expected_error)
{
   static const struct load heavy = {0, 50, 0};
   for (uint32_t i = 0; i < 3; i++) {
      const VkResult result = draw_frame(&t, 1, &heavy);
      if (result == VK_SUCCESS)
         continue;
      CHECK(result == expected_error, "error %d instead of %d", result, expected_error);
      return i;
   }
   fail("no error after three frames");
   return 3;
}

static void
forget_expected(void)
{
   host.DeviceWaitIdle(host.device);
   lock_display();
   expected_count = 0;
   unlock_display();
}

static void
set_compositor(HRESULT result)
{
   lock_display();
   display.result = result;
   unlock_display();
}

static void
case_errors(void)
{
   for (uint32_t frames = 0; frames < 6; frames += 5) {
      struct target *t = create_target(0, VK_FORMAT_B8G8R8A8_UNORM, 64, 48, 2);
      draw_frames(t, frames, &(struct load) {0, 50, 0});
      lock_display();
      const HWND window = t->window;
      t->window = NULL;
      unlock_display();
      DestroyWindow(window);
      printf("without a window: error after %u frames\n", draw_until_error(t, VK_ERROR_SURFACE_LOST_KHR));
      CHECK(draw_until_error(t, VK_ERROR_SURFACE_LOST_KHR) == 0, "a lost surface comes back");
      forget_expected();
      destroy_target(t, false);

      t = create_target(0, VK_FORMAT_B8G8R8A8_UNORM, 64, 48, 2);
      draw_frames(t, frames, &(struct load) {0, 50, 0});
      set_compositor((HRESULT)0x80263001 /* DWM_E_COMPOSITIONDISABLED */);
      printf("without a compositor: error after %u frames\n", draw_until_error(t, VK_ERROR_SURFACE_LOST_KHR));
      set_compositor(S_OK);
      CHECK(draw_until_error(t, VK_ERROR_SURFACE_LOST_KHR) == 0, "a lost surface comes back");
      forget_expected();
      destroy_target(t, false);
   }
}

/* Waits for an image end when a frame has been shown, or when none will be. */
static void
case_acquire(void)
{
   static const struct load heavy = {0, 50, 0};
   static const uint64_t second = 1000000000;
   struct target *t = create_target(0, VK_FORMAT_B8G8R8A8_UNORM, 64, 48, 2);
   for (uint32_t i = 0; i < 4; i++) {
      draw_frames(t, 5, &heavy);
      uint32_t images[2];
      NVK_HOST_VK(acquire(t, 0, 0, &images[0]));
      VkResult result = acquire(t, 1, i & 1 ? 1000000 : 0, &images[1]);
      if (never_overlaps) {
         CHECK(result == VK_SUCCESS, "no second image although nothing is on its way: %d", result);
      } else {
         CHECK(result == (i & 1 ? VK_TIMEOUT : VK_NOT_READY), "%d instead of a second image", result);
         result = acquire(t, 1, second, &images[1]);
         CHECK(result == VK_SUCCESS, "no second image within a second: %d", result);
      }
      if (result != VK_SUCCESS)
         break;
      lock_display();
      CHECK(display.shown[0] == t->presented, "both images are idle when only frame %u of %u has been shown",
            display.shown[0], t->presented);
      unlock_display();
      CHECK(images[0] != images[1], "the same image twice");
      for (uint32_t j = 0; j < 2; j++)
         NVK_HOST_VK(draw_images(&t, &images[j], 1, &heavy));
   }

   /* The window goes away while a frame is on its way. */
   draw_frames(t, 5, &heavy);
   lock_display();
   const HWND window = t->window;
   t->window = NULL;
   unlock_display();
   DestroyWindow(window);
   const LONGLONG start = ticks();
   uint32_t image;
   VkResult result = VK_SUCCESS;
   for (uint32_t i = 0; result == VK_SUCCESS && i < 2; i++)
      result = acquire(t, i, second, &image);
   if (!never_overlaps) {
      CHECK(result == VK_ERROR_SURFACE_LOST_KHR, "waiting for an image of a lost surface ends with %d", result);
      CHECK(to_ms(ticks() - start) < 500, "waiting for an image of a lost surface takes %.0f ms",
            to_ms(ticks() - start));
   }
   forget_expected();
   destroy_target(t, false);
}

/* No thread can be started: everything works as without overlap. */
static void
case_no_thread(void)
{
   struct target *t = create_target(0, VK_FORMAT_B8G8R8A8_UNORM, 64, 48, 2);
   lock_display();
   display.no_threads = true;
   const uint32_t threads = display.threads;
   unlock_display();
   memset(&presents, 0, sizeof(presents));
   draw_frames(t, 10, &(struct load) {0, 50, 0});
   CHECK(presents.overlapped == 0, "frames overlap without a thread");
   lock_display();
   CHECK(never_overlaps || display.threads == threads + 1, "%u threads instead of one attempt",
         display.threads - threads);
   display.no_threads = false;
   unlock_display();
   draw_frames(t, 5, &(struct load) {0, 50, 0});
   destroy_target(t, true);
}

/* The window is covered: nothing waits for the compositor. */
static void
case_idle(void)
{
   struct target *t = create_target(0, VK_FORMAT_B8G8R8A8_UNORM, 64, 48, 3);
   draw_frames(t, 3, &(struct load) {0, 5, 0});
   lock_display();
   display.idle = true;
   const HWND window = t->window;
   t->window = NULL; /* Frames come faster than it looks. */
   unlock_display();
   static const struct load loads[] = {{0, 2, 0}, {30, 40, 0}};
   for (uint32_t i = 0; i < ARRAYSIZE(loads); i++) {
      const LONGLONG start = ticks();
      for (uint32_t f = 0; f < 20; f++) {
         struct target *const list = t;
         NVK_HOST_VK(draw_frame(&list, 1, &loads[i]));
      }
      const double ms = to_ms(ticks() - start) / 20;
      printf("covered, with %u ms on the CPU and %u ms on the GPU: %.1f ms per frame\n", loads[i].record_ms,
             loads[i].gpu_ms, ms);
      /* There still is a limit of 60 frames per second. */
      CHECK(ms > 14, "%.1f ms per frame are too few", ms);
   }
   Sleep(100); /* The last one may be on its way. */
   lock_display();
   display.idle = false;
   display.shown[0] = t->presented;
   t->window = window;
   unlock_display();
   /* The next one is seen again. */
   draw_frames(t, 3, &(struct load) {0, 5, 0});
   destroy_target(t, false);
}

/* The GPU hangs with a frame on its way.  Nothing waits forever.  What that
 * frame looks like is nobody's business.
 */
static void
case_lost_device(void)
{
   struct target *t = create_target(0, VK_FORMAT_B8G8R8A8_UNORM, 64, 48, 2);
   draw_frames(t, 6, &(struct load) {0, 50, 0});
   lock_display();
   const HWND window = t->window;
   t->window = NULL;
   unlock_display();
   nvk_kmt_remove_device();
   printf("lost device: error after %u frames\n", draw_until_error(t, VK_ERROR_DEVICE_LOST));
   lock_display();
   expected_count = 0;
   unlock_display();
   destroy_target(t, false);
   DestroyWindow(window);
}

static void
open_device(void)
{
   NVK_HOST_VK(nvk_host_create_device(&host, NULL));
#define X(name)                                                               \
   vk.name = (PFN_vk##name)host.GetDeviceProcAddr(host.device, "vk" #name);   \
   NVK_HOST_CHECK(vk.name);
   PRESENT_DEVICE_FUNCS(X)
#undef X
   command_pool = nvk_host_command_pool(&host);
   /* The first submission comes with some of the driver's own. */
   nvk_host_submit(&host, begin_and_end(nvk_host_command_buffer(&host, command_pool)));
}

static void
close_device(void)
{
   nvk_kmt_set_duration(0);
   host.DestroyCommandPool(host.device, command_pool, NULL);
   nvk_host_destroy_device(&host);
   const uint32_t left = nvk_kmt_live_objects();
   CHECK(!left, "%u kernel objects are left", left);
   CHECK(!nvk_host_allocations(), "%lld blocks of host memory are left", (long long)nvk_host_allocations());
}

/* Which memory the images of a swapchain get, for each kind of system */

static struct {
   uint64_t attempts, invalidations;
   uint32_t fills;
} seen;

static void
look_at_memory(void)
{
   const struct nvk_kmt_counts counts = nvk_kmt_get_counts();
   seen.attempts = counts.cached;
   seen.invalidations = counts.invalidations;
   lock_display();
   seen.fills = fills;
   unlock_display();
}

/* What has happened since */
static void
check_memory(const char *when, uint32_t attempts, uint32_t rounds, uint32_t invalidations)
{
   const uint64_t old_attempts = seen.attempts, old_invalidations = seen.invalidations;
   const uint32_t old_fills = seen.fills;
   look_at_memory();
   CHECK(seen.attempts - old_attempts == attempts, "%s: asked %llu times for cached memory instead of %u", when,
         (unsigned long long)(seen.attempts - old_attempts), attempts);
   CHECK(seen.fills - old_fills == rounds, "%s: %u rounds of the test instead of %u", when, seen.fills - old_fills,
         rounds);
   CHECK(seen.invalidations - old_invalidations == invalidations, "%s: %llu invalidations instead of %u", when,
         (unsigned long long)(seen.invalidations - old_invalidations), invalidations);
}

/* The images which the CPU reads through a cache */
static uint32_t
cached_images(const struct target *t)
{
   VK_FROM_HANDLE(wsi_swapchain, chain, t->chain);
   uint32_t cached = 0;
   for (uint32_t i = 0; i < chain->image_count; i++) {
      void *const map = chain->get_wsi_image(chain, i)->cpu_map;
      cached += nvk_kmt_gpu_view(map) != map;
   }
   return cached;
}

/* The queue which fills the memory holds something else already, like the code
 * of a new shader.  No failure may lose that.
 */
static void
queue_other(uint32_t value)
{
   VK_FROM_HANDLE(nvk_device, dev, host.device);
   other = nvk_host_buffer_create(&host, 4096);
   memset(other.map, 0, other.size);
   NVK_HOST_VK(nvk_upload_queue_fill(dev, &dev->upload, other.address, value, other.size));
}

static uint32_t
missing_words(uint32_t value)
{
   /* It is there before whatever is submitted next. */
   nvk_host_submit(&host, begin_and_end(nvk_host_command_buffer(&host, command_pool)));
   uint32_t missing = 0;
   for (uint32_t i = 0; i < other.size / 4; i++)
      missing += ((const uint32_t *)other.map)[i] != value;
   nvk_host_buffer_finish(&host, &other);
   return missing;
}

static void
new_device(enum nvk_kmt_cache cache)
{
   close_device();
   nvk_kmt_set_cache(cache);
   open_device();
   look_at_memory();
}

static VkResult
allocate_readback(VkDeviceMemory *memory)
{
   const struct wsi_memory_allocate_info wsi = {
      .sType = VK_STRUCTURE_TYPE_WSI_MEMORY_ALLOCATE_INFO_MESA,
      .win32_cpu_reads = true,
   };
   const VkMemoryAllocateInfo info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext = &wsi,
      .allocationSize = 16384,
      .memoryTypeIndex = host.host_type,
   };
   return host.AllocateMemory(host.device, &info, NULL, memory);
}

static void
case_memory(void)
{
   static const struct {
      const char *name;
      enum nvk_kmt_cache cache;
      bool works;
      uint32_t rounds;
   } systems[] = {
      {"works", NVK_KMT_CACHE_WORKS, true, 2},     {"coherent", NVK_KMT_CACHE_COHERENT, false, 8},
      {"one proof", NVK_KMT_CACHE_ONE_PROOF, false, 8},
      {"stale", NVK_KMT_CACHE_STALE, false, 1},    {"stale line", NVK_KMT_CACHE_STALE_LINE, false, 1},
      {"absent", NVK_KMT_CACHE_ABSENT, false, 0},  {"refused", NVK_KMT_CACHE_REFUSED, false, 0},
   };
   static const struct load light = {0, 5, 0}, heavy = {0, 50, 5};
   for (uint32_t i = 0; i < ARRAYSIZE(systems); i++) {
      const bool works = systems[i].works && !never_cached;
      const uint32_t rounds = never_cached ? 0 : systems[i].rounds;
      const uint32_t own_view = works && systems[i].cache == NVK_KMT_CACHE_WORKS;
      printf("%s\n", systems[i].name);
      new_device(systems[i].cache);

      /* Each image is invalidated once at the start, the first one also after
       * every round.  Where it does not work, one attempt is enough. */
      struct target *t = create_target(0, VK_FORMAT_B8G8R8A8_UNORM, 64, 48, 3);
      check_memory("first swapchain", works ? 3 : !never_cached, rounds,
                   rounds + (works ? 3 : (rounds != 0)));
      CHECK(cached_images(t) == 3 * own_view, "%u cached images", cached_images(t));
      draw_frames(t, 6, &light);
      draw_frames(t, 8, &heavy);
      create_chain(t, 2);
      check_memory("14 frames and another swapchain", works ? 2 : 0, 0, works ? 14 + 2 : 0);
      draw_frames(t, 5, &light);
      destroy_target(t, true);

      /* A successful 12 KiB probe cannot vouch for the last page of 16 KiB. */
      t = create_target(0, VK_FORMAT_B8G8R8A8_UNORM, 64, 64, 2);
      draw_frames(t, 2, &light);
      destroy_target(t, true);
      check_memory("larger within the same power of two", works ? 2 : 0, works ? rounds : 0,
                   works ? 5 + 2 + 2 + rounds : 0);
      t = create_target(0, VK_FORMAT_B8G8R8A8_UNORM, 640, 300, 2);
      check_memory("larger window", works ? 2 : 0, works ? rounds : 0, works ? rounds + 2 : 0);
      CHECK(cached_images(t) == 2 * own_view, "%u cached images", cached_images(t));
      draw_frames(t, 4, &heavy);
      destroy_target(t, true);
      t = create_target(0, VK_FORMAT_B8G8R8A8_UNORM, 64, 48, 2);
      check_memory("small window again", works ? 2 : 0, 0, works ? 4 + 2 : 0);
      draw_frames(t, 3, &light);
      destroy_target(t, true);
   }

   /* What the driver fills when it allocates it is written by the CPU, and the
    * cache would write that back at any time. */
   {
      new_device(NVK_KMT_CACHE_WORKS);
      VK_FROM_HANDLE(nvk_device, dev, host.device);
      nvk_device_physical_mut(dev)->debug_flags |= NVK_DEBUG_TRASH_MEMORY;
      struct target *t = create_target(0, VK_FORMAT_B8G8R8A8_UNORM, 64, 48, 2);
      check_memory("memory which is filled", 0, 0, 0);
      draw_frames(t, 3, &heavy);
      destroy_target(t, true);
      nvk_device_physical_mut(dev)->debug_flags &= ~NVK_DEBUG_TRASH_MEMORY;
   }

   /* Inject a single removal directly into a readback allocation. A retry
    * with ordinary memory would succeed and conceal the lost device. */
   static const enum nvk_kmt_call removed_at[] = {
      NVK_KMT_ALLOCATE, NVK_KMT_RESERVE, NVK_KMT_MAP, NVK_KMT_LOCK, NVK_KMT_INVALIDATE,
   };
   for (uint32_t i = 0; i < ARRAYSIZE(removed_at) && !never_cached; i++) {
      new_device(NVK_KMT_CACHE_WORKS);
      const struct nvk_kmt_counts before = nvk_kmt_get_counts();
      nvk_kmt_fail(removed_at[i], 0, (int32_t)0xc00002b6 /* DEVICE_REMOVED */);
      VkDeviceMemory memory;
      const VkResult result = allocate_readback(&memory);
      CHECK(nvk_kmt_failed(removed_at[i]), "removal at %u was not injected", i);
      CHECK(result == VK_ERROR_DEVICE_LOST, "removal at %u returned %d", i, result);
      if (result == VK_SUCCESS)
         host.FreeMemory(host.device, memory, NULL);
      const struct nvk_kmt_counts after = nvk_kmt_get_counts();
      CHECK(after.allocations == before.allocations + 1 && after.cached == before.cached + 1,
            "expected exactly one cached allocation at %u", i);
   }

   /* Hold the GPU fill pending. Fail its signal or its CPU wait, then
    * optionally fail the other operation on the independent idle fence. */
   for (unsigned i = 0; i < 4 && !never_cached; ++i) {
      new_device(NVK_KMT_CACHE_WORKS);
      VK_FROM_HANDLE(nvk_device, dev, host.device);
      const bool signal = i & 1, both = i & 2;
      const int32_t error = (int32_t)0xc000000d; /* INVALID_PARAMETER */
      set_making_chain(true);
      nvk_kmt_set_backlog(64);
      const struct nvk_kmt_counts before = nvk_kmt_get_counts();
      if (signal || both)
         nvk_kmt_fail(NVK_KMT_GPU_SIGNAL, signal ? 0 : 1, error);
      if (!signal || both)
         nvk_kmt_fail(NVK_KMT_CPU_WAIT, 0, error);
      VkDeviceMemory memory;
      const VkResult result = allocate_readback(&memory);
      const struct nvk_kmt_counts after = nvk_kmt_get_counts();
      /* nvk_kmt_failed reports the last fault armed for that call, even
       * across devices. Check only the injections made in this iteration.
       */
      if (signal || both)
         CHECK(nvk_kmt_failed(NVK_KMT_GPU_SIGNAL), "signal injection %u", i);
      if (!signal || both)
         CHECK(nvk_kmt_failed(NVK_KMT_CPU_WAIT), "wait injection %u", i);
      CHECK(after.gpu_signals == before.gpu_signals + 2, "missing independent idle fence %u", i);
      CHECK(after.allocations == before.allocations + (both ? 1 : 2), "unexpected fallback %u", i);
      CHECK(result == (both ? VK_ERROR_DEVICE_LOST : VK_SUCCESS), "completion failure %u returned %d", i, result);
      CHECK((dev->upload.pending_readback != NULL) == both, "fill lifetime %u", i);
      nvk_kmt_set_backlog(0);
      set_making_chain(false);
      if (result == VK_SUCCESS)
         host.FreeMemory(host.device, memory, NULL);
      /* The next new_device checks the final device teardown for leaks. */
   }

   /* Something goes wrong while the driver makes a swapchain.  It is made at
    * the second attempt at the latest, and it works.
    */
   static const struct {
      enum nvk_kmt_call call;
      const char *name;
   } calls[] = {
      {NVK_KMT_ALLOCATE, "allocation"},     {NVK_KMT_RESERVE, "reservation"},  {NVK_KMT_MAP, "mapping"},
      {NVK_KMT_LOCK, "lock"},               {NVK_KMT_INVALIDATE, "invalidation"}, {NVK_KMT_SUBMIT, "submission"},
      {NVK_KMT_GPU_SIGNAL, "signal"},       {NVK_KMT_CREATE_FENCE, "fence"},
   };
   static const int32_t statuses[] = {
      (int32_t)0xc0000017 /* NO_MEMORY */, (int32_t)0xc01e0100 /* GRAPHICS_NO_VIDEO_MEMORY */,
      (int32_t)0xc000000d /* INVALID_PARAMETER */,
   };
   for (uint32_t i = 0; i < ARRAYSIZE(calls) * ARRAYSIZE(statuses); i++) {
      const uint32_t c = i / ARRAYSIZE(statuses), s = i % ARRAYSIZE(statuses);
      uint32_t n = 0, ordinary = 0;
      chain_fault.failed_chains = 0;
      for (bool hit = true; hit; n += hit) {
         new_device(NVK_KMT_CACHE_WORKS);
         const uint32_t failed = chain_fault.failed_chains;
         queue_other(0x0ce40000 + n);
         fail_next_chain(calls[c].call, n, statuses[s]);
         struct target *t = create_target(0, VK_FORMAT_B8G8R8A8_UNORM, 64, 48, 3);
         hit = chain_fault.hit;
         const uint32_t missing = missing_words(0x0ce40000 + n);
         CHECK(!missing, "%s %u, %08x: %u words of something else are missing", calls[c].name, n, statuses[s], missing);

         const uint32_t cached = cached_images(t), wanted = never_cached ? 0 : 3;
         if (failed != chain_fault.failed_chains || !hit) {
            /* It was about something else.  All images are new. */
            CHECK(cached == wanted, "%s %u, %08x: %u images are cached instead of %u", calls[c].name, n, statuses[s],
                  cached, wanted);
         } else {
            /* Too little memory concerns one image, anything else also those
             * after it. */
            VK_FROM_HANDLE(wsi_swapchain, chain, t->chain);
            uint32_t first = 0;
            for (void *map; first < 3; first++) {
               map = chain->get_wsi_image(chain, first)->cpu_map;
               if (nvk_kmt_gpu_view(map) == map)
                  break;
            }
            CHECK(!never_cached && cached == (s < 2 ? 2 : first),
                  "%s %u, %08x: %u images are cached, %u before the first other one", calls[c].name, n, statuses[s],
                  cached, first);
            ordinary++;
         }
         draw_frames(t, 2, &light);
         create_chain(t, 2);
         CHECK(cached_images(t) == (never_cached || (s == 2 && cached < 3) ? 0 : 2),
               "%s %u, %08x: %u images of the next swapchain are cached", calls[c].name, n, statuses[s],
               cached_images(t));
         draw_frames(t, 1, &light);
         destroy_target(t, true);
      }
      printf("%-12s %08x: %2u calls, %u failed swapchains, %u with ordinary memory\n", calls[c].name, statuses[s],
             n, chain_fault.failed_chains, ordinary);
   }

   /* It fails for a frame.  That one is not shown, and the next swapchain does
    * without.  Another one can be on its way already.  At last the device is
    * gone, which is another error. */
   for (uint32_t i = 0; i < 6 && !never_cached; i++) {
      const uint32_t later = i / 2 % 2;
      const bool removed = i >= 4;
      const VkResult error = removed ? VK_ERROR_DEVICE_LOST : VK_ERROR_OUT_OF_DATE_KHR;
      new_device(NVK_KMT_CACHE_WORKS);
      struct target *t = create_target(0, VK_FORMAT_B8G8R8A8_UNORM, 64, 48, 3);
      draw_frames(t, 5, i & 1 ? &heavy : &light);
      Sleep(3 * PERIOD_MS); /* until the last one is there */
      lock_display();
      display.gaps = true;
      unlock_display();
      const uint32_t broken = 5 + later + 1;
      nvk_kmt_fail(NVK_KMT_INVALIDATE, later,
                   (int32_t)(removed ? 0xc00002b6 /* DEVICE_REMOVED */ : 0xc000000d /* INVALID_PARAMETER */));
      const uint32_t frames = draw_until_error(t, error);
      CHECK(nvk_kmt_failed(NVK_KMT_INVALIDATE), "no invalidation has failed");
      CHECK(frames <= later + 1, "error after %u frames", frames);
      CHECK(draw_until_error(t, error) == 0, "the swapchain works again");
      forget_expected();
      Sleep(3 * PERIOD_MS);
      lock_display();
      for (uint32_t l = 0; l < display.look_count[0]; l++)
         CHECK(display.looks[0][l].frame != broken, "frame %u has been shown", broken);
      CHECK(display.shown[0] == broken - 1 || (display.shown[0] == broken + 1 && !never_overlaps),
            "frame %u has been shown at last, and frame %u was broken", display.shown[0], broken);
      t->presented = display.shown[0];
      display.gaps = false;
      unlock_display();
      create_chain(t, 2);
      CHECK(!cached_images(t), "%u images are cached", cached_images(t));
      draw_frames(t, 6, &heavy);
      destroy_target(t, true);
   }
   nvk_kmt_set_cache(NVK_KMT_CACHE_WORKS);
}

static const struct {
   const char *name;
   void (*run)(void);
} cases[] = {
   {"loads", case_loads},           {"changes", case_changes}, {"formats", case_formats},
   {"swapchains", case_swapchains}, {"windows", case_windows}, {"acquire", case_acquire},
   {"errors", case_errors},         {"no_thread", case_no_thread}, {"idle", case_idle},
   {"lost_device", case_lost_device}, {"memory", case_memory},
   {"replaced", case_replaced},
};

int
main(int argc, char **argv)
{
   int arg = 1;
   never_overlaps = arg < argc && !strcmp(argv[arg], "sync");
   arg += never_overlaps;
   never_cached = arg < argc && !strcmp(argv[arg], "uncached");
   arg += never_cached;
   with_d3d11 = arg < argc && !strcmp(argv[arg], "d3d11");
   arg += with_d3d11;
   if (arg < argc) {
      uint32_t i = 0;
      while (i < ARRAYSIZE(cases) && strcmp(argv[arg], cases[i].name))
         i++;
      if (i == ARRAYSIZE(cases) || arg + 1 != argc) {
         fprintf(stderr, "usage: %s [sync] [uncached] [d3d11] [case]\n", argv[0]);
         return 2;
      }
   }
   /* A failed allocation while deserializing a cached blit shader can
    * be retried by compiling the shader in the same swapchain. That is
    * unrelated to the readback fallback exercised by case_memory. Give
    * every fault index the same cold shader path, even after a prior run.
    */
   NVK_HOST_CHECK(_putenv("MESA_SHADER_CACHE_DISABLE=true") == 0);

   /* The driver only looks once. */
   if (never_overlaps)
      _putenv("MESA_WSI_WIN32_PRESENT_OVERLAP=false");
   if (never_cached)
      _putenv("MESA_WSI_WIN32_CACHED_READBACK=false");
   if (with_d3d11)
      _putenv("MESA_WSI_WIN32_D3D11=true");
   nvk_host_as_application = with_d3d11; /* tgd3d's own instance does without. */

   LARGE_INTEGER now;
   QueryPerformanceFrequency(&now);
   frequency = now.QuadPart;
   InitializeCriticalSection(&display.lock);
   InitializeConditionVariable(&display.composed);
   display.period = frequency * PERIOD_MS / 1000;
   display.start = ticks();
   const MMRESULT timer = timeBeginPeriod(1);

   NVK_HOST_CHECK(RegisterClassW(&(WNDCLASSW) {
      .lpfnWndProc = window_main, .hInstance = GetModuleHandleW(NULL), .lpszClassName = L"nvk-present-check",
   }));
   NVK_HOST_CHECK(RegisterClassW(&(WNDCLASSW) {
      .style = CS_OWNDC, .lpfnWndProc = window_main, .hInstance = GetModuleHandleW(NULL),
      .lpszClassName = L"nvk-present-check-own-dc",
   }));
   nvk_stream_set_exec(execute, NULL);
   static const char *const instance_extensions[] = {
      VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME,
   };
   nvk_host_init_instance(&host, vk_icdGetInstanceProcAddr, ARRAYSIZE(instance_extensions), instance_extensions);
   host.extensions[host.extension_count++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
   host.allocator = &nvk_host_counting_allocator;
#define X(name)                                                               \
   vk.name = (PFN_vk##name)host.GetInstanceProcAddr(host.instance, "vk" #name); \
   NVK_HOST_CHECK(vk.name);
   PRESENT_INSTANCE_FUNCS(X)
#undef X

   HANDLE thread = (HANDLE)check__beginthreadex(NULL, 0, display_main, NULL, 0, NULL);
   NVK_HOST_CHECK(thread);

   for (uint32_t i = 0; i < ARRAYSIZE(cases); i++) {
      if (arg < argc && strcmp(argv[arg], cases[i].name))
         continue;
      case_name = cases[i].name;
      printf("== %s\n", case_name);
      fflush(stdout);
      open_device();
      cases[i].run();
      close_device();
   }
   lock_display();
   display.stop = true;
   unlock_display();
   NVK_HOST_CHECK(WaitForSingleObject(thread, INFINITE) == WAIT_OBJECT_0);
   CloseHandle(thread);
   nvk_stream_set_exec(NULL, NULL);
   nvk_host_close_instance(&host);
   DeleteCriticalSection(&display.lock);
   if (timer == TIMERR_NOERROR)
      timeEndPeriod(1);
   CHECK(!nvk_stream_failures(), "%u errors in the kernel model", nvk_stream_failures());

   printf(failures ? "FAIL\n" : "PASS\n");
   fflush(stdout);
   return failures != 0;
}
