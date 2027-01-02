/* SPDX-License-Identifier: MIT
 *
 * A Direct3D 9 device for the host programs, opened and driven through the
 * device function table the Direct3D 9 runtime gets, and Shader Model 2
 * shaders assembled from what they should read.
 */
#ifndef TGD3D_HOST_D3D9_WRAPPER_H
#define TGD3D_HOST_D3D9_WRAPPER_H

#include "host_support.h"

#include <d3d9.h>
#include <d3dumddi.h>
#include <array>
#include <atomic>
#include <functional>
#include <initializer_list>
#include <vector>

namespace tgd3d::legacy9 { struct LegacyDevice; struct QueuedDevice; }

namespace host {

/* Reads of a generated shader; every one of them reaches an output. */
struct Shader9Desc {
   uint32_t constants = 4;    /* float registers c0..cN-1 */
   uint32_t textures = 0;     /* pixel shader: 2D samplers s0..sN-1 */
   uint32_t salt = 0;         /* makes otherwise equal shaders differ */
   bool second = false;       /* also passes on TEXCOORD1 */
   /* vertex shader */
   bool color = true, coordinates = true; /* reads COLOR0, TEXCOORD0 */
   bool relative = false;     /* also reads c[a0.x + 4] */
   bool loop = false;         /* repeats i0 times and branches on b0 */
};
/* Inputs are POSITION, COLOR0 and TEXCOORD0; the position is transformed by
 * c0..c3 and the other registers are added to the color. */
std::vector<UINT> assemble9_vertex(const Shader9Desc &desc);
std::vector<UINT> assemble9_pixel(const Shader9Desc &desc);

struct Vertex9 { float x, y, z; UINT color; float u, v; };

/* Every call which fails ends the program, with the exception of those which
 * return an HRESULT, or throws Gone if it says that the GPU has gone. */
class Device9 {
public:
   /* For programs which look at the driver itself: how soon its queue, if it
    * has one, gives calls to its thread, and how many of 256 calls that takes
    * its time for. */
   struct Watch { uint32_t batch, wake, spin; unsigned slow; };
   /* `threads`: may the driver have some? */
   explicit Device9(Adapter &adapter, bool threads = true, const Watch *watch = nullptr);
   ~Device9();
   Device9(const Device9 &) = delete;

   HANDLE surface(UINT width, UINT height, D3DDDIFORMAT format, bool target);
   HANDLE texture(UINT width, UINT height, UINT levels, D3DDDIFORMAT format, const void *data);
   HANDLE target_texture(UINT width, UINT height, D3DDDIFORMAT format);
   /* in memory of the application, all levels of 4-byte texels in one place */
   HANDLE system_texture(UINT width, UINT height, UINT levels, D3DDDIFORMAT format, void *data);
   /* `locked`: draws may come while the application holds a lock */
   HANDLE vertex_buffer(UINT bytes, bool dynamic, const void *data = nullptr, bool locked = false);
   HANDLE index_buffer(UINT bytes, bool dynamic, const void *data = nullptr, UINT index_size = 2, bool locked = false);
   HANDLE declaration(std::initializer_list<D3DDDIVERTEXELEMENT> elements);
   HANDLE vertex_shader(const std::vector<UINT> &code);
   HANDLE pixel_shader(const std::vector<UINT> &code);

   void state(D3DRENDERSTATETYPE state, UINT value);
   void stage(UINT stage, D3DDDITEXTURESTAGESTATETYPE state, UINT value);
   void bind_texture(UINT stage, HANDLE texture);
   void stream(UINT index, HANDLE buffer, UINT offset, UINT stride);
   void user_stream(UINT index, const void *data, UINT stride);
   void frequency(UINT index, UINT divider);
   void indices(HANDLE buffer, UINT index_size = 2);
   void vs_constants(UINT first, UINT count, const void *data);
   void ps_constants(UINT first, UINT count, const void *data);
   void target(HANDLE color, HANDLE depth);
   void viewport(UINT width, UINT height, UINT x = 0, UINT y = 0);
   void scissor(LONG left, LONG top, LONG right, LONG bottom);
   void clear(UINT color, bool depth);
   void fill(HANDLE surface, const RECT &rect, UINT color);
   void stretch(HANDLE to, HANDLE from, const RECT &rect); /* without stretching */
   void update_texture(HANDLE to, HANDLE from, const RECT &rect);
   /* write only; the rows are `pitch` bytes apart */
   void *lock_texture(HANDLE texture, const RECT &rect, UINT *pitch);
   HANDLE occlusion_query();
   void issue(HANDLE query, bool begin);
   bool result(HANDLE query, UINT *count); /* whether it is there */
   enum Lock { Plain, NoOverwrite, Discard, ReadOnly };
   void *lock(HANDLE buffer, UINT offset, UINT bytes, Lock kind, bool drawn = false); /* while it is locked? */
   void unlock(HANDLE buffer);
   void draw(UINT first_vertex, UINT triangles);
   void draw_indexed(INT base, UINT minimum, UINT vertices, UINT start, UINT triangles);
   void flush();
   /* Everything that ends a frame but the picture itself, of which the driver
    * would need the allocation. `showing` is what the runtime does before it
    * is through with that. */
   void present();
   std::function<void()> showing;
   void check(HRESULT hr, const char *what);
   void created(HRESULT hr, const char *what); /* see not_made() */
   /* The same result, of which the application takes notice. */
   HRESULT heard(HRESULT hr);
   bool removed() const { return removed_; } /* does it know that the GPU is gone? */
   bool denied() const { return denied_; } /* or that a call could not do anything as there was no memory? */

   /* What the runtime sets before the application gets the device. */
   void initialize();

   /* Of a watched device. The driver may let calls wait in a queue, for a
    * thread of its own.
    *
    * then() does something at this place in the order of the driver's calls,
    * on the thread which makes them: now if there is no queue. It adds nothing
    * that would keep the two threads in order. */
   void then(std::function<void()> what);
   void finish(); /* the driver gets all calls */
   bool queued() const { return queue_ != nullptr; }
   static thread_local bool passing_on; /* is this thread the one which does it, whoever's it is? */
   tgd3d::legacy9::LegacyDevice *driver() const { return driver_; }
   HRESULT drawn() const { return drawn_; } /* the driver's answer to the last draw it got from the queue */
   /* Could a draw from the queue not be made, or a change of a surface? Those
    * behind it find something else there then than the application believes. */
   bool astray() const { return astray_; }
   uint64_t drawn_by_others() const { return drawn_by_others_; } /* than the application's thread */
   uint64_t later() const { return later_; } /* buffers of which more was uploaded at a Present, each time */
   /* An answer may tell of a draw which has failed in the queue, or of a
    * change of a surface for which there was no memory. The call's own one,
    * as far as it is known then. */
   HRESULT without_late(HRESULT hr);

   /* What the driver has of the device. It belongs to the thread which makes
    * the calls. */
   tgd3d::Device *state() const;

   D3DDDI_DEVICEFUNCS ddi = {};
   HANDLE handle = nullptr;
   AsyncCallbacks async{this};

private:
   HANDLE buffer(UINT bytes, bool dynamic, const void *data, UINT index_size, bool locked);
   template<auto member, bool draw = true> struct Watched;
   static HRESULT APIENTRY waited(HANDLE h, const D3DDDIARG_WINFO *args);
   static HRESULT APIENTRY presented(HANDLE h, D3DDDIARG_PRESENT1 *args);
   void watch(const Watch &how);
   void seen_by_driver();
   void destroy();
   D3DDDI_DEVICECALLBACKS callbacks = {};
   unsigned presents_ = 0;
   bool removed_ = false, denied_ = false;
   bool has_queue_ = false;

   tgd3d::legacy9::LegacyDevice *driver_ = nullptr;
   tgd3d::legacy9::QueuedDevice *queue_ = nullptr;
   D3DDDI_DEVICEFUNCS behind_ = {}; /* the functions of the driver itself */
   struct _TEB *const thread_ = NtCurrentTeb();
   HRESULT drawn_ = S_OK;
   bool astray_ = false;
   uint64_t drawn_by_others_ = 0, later_ = 0;
   uint32_t slow_ = 0, dice_ = 1;
   std::array<std::atomic<HRESULT>, 4096> failures_ = {}; /* of calls from the queue, the last ones */
   std::atomic<unsigned> failed_{0};
   unsigned told_ = 0; /* the application knows of those before */
};

}

#endif
