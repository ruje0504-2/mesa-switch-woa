/* SPDX-License-Identifier: MIT
 *
 * Usage: nvk-static-state-check [sequences] [operations]
 *
 * Binding a pipeline sets its static state with
 * vk_dynamic_graphics_state_copy_static(), which skips whatever the command
 * buffer has already.  It has to leave exactly the same state and dirty bits
 * behind as vk_dynamic_graphics_state_copy().  This goes through random
 * sequences of everything that happens to the state of a command buffer, once
 * with each of the two, and compares all of it after every step.
 */
#include "host_arguments.h"

#include "vk_alloc.h"
#include "vk_command_buffer.h"
#include "vk_common_entrypoints.h"
#include "vk_device.h"
#include "vk_graphics_state.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr)                                                           \
   do {                                                                       \
      if (!(expr)) {                                                          \
         fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #expr);     \
         exit(1);                                                             \
      }                                                                       \
   } while (0)

enum { PIPELINES = 48, STATES = MESA_VK_DYNAMIC_GRAPHICS_STATE_ENUM_MAX };

/* Dynamic state together with what it points to */
struct state {
   struct vk_dynamic_graphics_state dyn;
   struct vk_vertex_input_state vi;
   struct vk_sample_locations_state sl;
};

struct commands {
   struct vk_command_buffer cmd;
   struct vk_vertex_input_state vi;
   struct vk_sample_locations_state sl;
};

static uint64_t random_state = 88172645463325252ull;

static unsigned
pick(unsigned n)
{
   random_state ^= random_state << 13;
   random_state ^= random_state >> 7;
   random_state ^= random_state << 17;
   return (random_state >> 32) % n;
}

static uint32_t
pick_mask(void)
{
   return pick(4) ? pick(2) ? pick(16) : 0xffffffffu >> pick(32) : (uint32_t)random_state;
}

/* Bytes of 0 and 1 are valid for all types there are, and equal by chance
 * often enough.  Some are taken from another state to have more in common. */
static void
randomize(struct state *s, const struct state *other)
{
   uint8_t *bytes = (uint8_t *)s;
   for (size_t i = 0; i < sizeof(*s); i++)
      bytes[i] = pick(2);
   if (other && pick(2)) {
      const size_t from = pick(sizeof(*s)), size = pick(sizeof(*s) - from + 1);
      memcpy(bytes + from, (const uint8_t *)other + from, size);
   }

   struct vk_dynamic_graphics_state *dyn = &s->dyn;
   dyn->vi = &s->vi;
   dyn->ms.sample_locations = &s->sl;
   dyn->vi_bindings_valid = pick_mask();
   s->vi.bindings_valid = pick_mask();
   s->vi.attributes_valid = pick_mask();
   dyn->vp.viewport_count = pick(MESA_VK_MAX_VIEWPORTS + 1);
   dyn->vp.scissor_count = pick(MESA_VK_MAX_SCISSORS + 1);
   dyn->dr.rectangle_count = pick(MESA_VK_MAX_DISCARD_RECTANGLES + 1);
   dyn->cb.attachment_count = pick(MESA_VK_MAX_COLOR_ATTACHMENTS + 1);
   s->sl.per_pixel = 1u << pick(4);
   s->sl.grid_size.width = 1 + pick(2);
   s->sl.grid_size.height = 1 + pick(2);

   memset(dyn->dirty, 0, sizeof(dyn->dirty));
   memset(dyn->static_ids, 0, sizeof(dyn->static_ids));
   memset(dyn->static_sets, 0, sizeof(dyn->static_sets));
   memset(dyn->set, 0, sizeof(dyn->set));
}

/* Values only come with their number. */
static void
choose(struct vk_dynamic_graphics_state *dyn, unsigned state)
{
   BITSET_SET(dyn->set, state);
   if (state == MESA_VK_DYNAMIC_VP_VIEWPORTS)
      BITSET_SET(dyn->set, MESA_VK_DYNAMIC_VP_VIEWPORT_COUNT);
   if (state == MESA_VK_DYNAMIC_VP_SCISSORS)
      BITSET_SET(dyn->set, MESA_VK_DYNAMIC_VP_SCISSOR_COUNT);
   if (state == MESA_VK_DYNAMIC_VI_BINDING_STRIDES)
      BITSET_SET(dyn->set, MESA_VK_DYNAMIC_VI_BINDINGS_VALID);
}

static void
init(struct commands *c)
{
   memset(c, 0, sizeof(*c));
   vk_dynamic_graphics_state_init(&c->cmd.dynamic_graphics_state);
   c->cmd.dynamic_graphics_state.vi = &c->vi;
   c->cmd.dynamic_graphics_state.ms.sample_locations = &c->sl;
}

static bool
same(const struct commands *a, const struct commands *b)
{
   struct vk_dynamic_graphics_state x = a->cmd.dynamic_graphics_state;
   const struct vk_dynamic_graphics_state *y = &b->cmd.dynamic_graphics_state;
   x.vi = y->vi;
   x.ms.sample_locations = y->ms.sample_locations;
   memcpy(x.static_ids, y->static_ids, sizeof(x.static_ids));
   memcpy(x.static_sets, y->static_sets, sizeof(x.static_sets));
   return !memcmp(&x, y, sizeof(x)) && !memcmp(&a->vi, &b->vi, sizeof(a->vi)) && !memcmp(&a->sl, &b->sl, sizeof(a->sl));
}

static bool
same_content(const struct vk_static_state *a, const struct vk_static_state *b, unsigned kind)
{
   const unsigned last = VK_DYNAMIC_STATE_PART_COUNT - 1;
   const uint32_t first_a = kind ? a->word_ends[kind - 1][last] : 0, first_b = kind ? b->word_ends[kind - 1][last] : 0;
   const uint32_t count = a->word_ends[kind][last] - first_a;
   for (unsigned p = 0; p <= last; p++) {
      if (a->word_ends[kind][p] - first_a != b->word_ends[kind][p] - first_b)
         return false;
   }
   return !memcmp(a->sets[kind], b->sets[kind], sizeof(a->sets[kind])) &&
          (!count || (!memcmp(a->words + first_a, b->words + first_b, count * sizeof(a->words[0])) &&
                      !memcmp(a->offsets + first_a, b->offsets + first_b, count * sizeof(a->offsets[0])))) &&
          (kind != VK_STATIC_STATE_KIND_OTHER || a->rasterization_order_access == b->rasterization_order_access);
}

static void
check_empty_state(struct vk_device *device)
{
   const struct vk_dynamic_graphics_state empty = {0};
   struct vk_dynamic_graphics_state dst = {0};
   struct vk_static_state *a = vk_static_state_create(device, NULL, &empty);
   struct vk_static_state *b = vk_static_state_create(device, NULL, &empty);
   CHECK(a && b);
   vk_dynamic_graphics_state_copy_static(&dst, a);
   vk_dynamic_graphics_state_copy_static(&dst, b);
   for (unsigned k = 0; k < VK_STATIC_STATE_KIND_COUNT; k++) {
      CHECK(!a->word_ends[k][VK_DYNAMIC_STATE_PART_COUNT - 1]);
      CHECK(same_content(a, b, k));
      CHECK(a->ids[k] && a->ids[k] == b->ids[k] && dst.static_ids[k] == a->ids[k]);
   }
   CHECK(!memcmp(dst.set, empty.set, sizeof(dst.set)));
   CHECK(!memcmp(dst.dirty, empty.dirty, sizeof(dst.dirty)));
   /* Even without any words, the metadata of the OTHER group matters. */
   const struct vk_dynamic_graphics_state ordered = {
      .rasterization_order_access = VK_IMAGE_ASPECT_COLOR_BIT,
   };
   struct vk_static_state *c = vk_static_state_create(device, NULL, &ordered);
   CHECK(c && !same_content(a, c, VK_STATIC_STATE_KIND_OTHER));
   CHECK(a->ids[VK_STATIC_STATE_KIND_OTHER] != c->ids[VK_STATIC_STATE_KIND_OTHER]);
   vk_dynamic_graphics_state_copy_static(&dst, c);
   CHECK(dst.rasterization_order_access == VK_IMAGE_ASPECT_COLOR_BIT);
   vk_free2(&device->alloc, NULL, c);
   vk_free2(&device->alloc, NULL, a);
   vk_free2(&device->alloc, NULL, b);
}

static VKAPI_ATTR void *VKAPI_CALL
no_memory(void *data, size_t size, size_t alignment, VkSystemAllocationScope scope)
{
   (*(unsigned *)data)++;
   return NULL;
}

static VKAPI_ATTR void VKAPI_CALL
free_nothing(void *data, void *memory)
{
   CHECK(!memory);
}

int
main(int argc, char **argv)
{
   const unsigned sequences = host_count(argc, argv, 1, 200), operations = host_count(argc, argv, 2, 2000);
   static struct state pipelines[PIPELINES], change;
   struct vk_static_state *prepared[PIPELINES];
   static struct commands ordinary, skipping, saved[2];
   static struct vk_device device;
   device.alloc = *vk_default_allocator();
   check_empty_state(&device);
   uint64_t binds = 0, skipped = 0, equal_ids = 0;

   for (unsigned sequence = 0; sequence < sequences; sequence++) {
      for (unsigned i = 0; i < PIPELINES; i++) {
         struct state *p = &pipelines[i];
         randomize(p, i ? &pipelines[pick(i)] : NULL);
         const unsigned share = pick(9);
         if (i && pick(2)) { /* the same states, perhaps with the same values */
            const struct state *other = &pipelines[pick(i)];
            memcpy(p->dyn.set, other->dyn.set, sizeof(p->dyn.set));
         } else {
            for (unsigned s = 0; s < STATES; s++) {
               if (pick(8) < share)
                  choose(&p->dyn, s);
            }
         }
         prepared[i] = vk_static_state_create(&device, NULL, &p->dyn);
         CHECK(prepared[i]);
      }
      for (unsigned i = 0; i < PIPELINES; i++) {
         for (unsigned j = 0; j < i; j++) {
            for (unsigned k = 0; k < VK_STATIC_STATE_KIND_COUNT; k++) {
               const bool equal = prepared[i]->ids[k] == prepared[j]->ids[k];
               CHECK(prepared[i]->ids[k] && equal == same_content(prepared[i], prepared[j], k));
               equal_ids += equal;
            }
         }
      }

      init(&ordinary);
      init(&skipping);
      struct vk_dynamic_graphics_state *a = &ordinary.cmd.dynamic_graphics_state;
      struct vk_dynamic_graphics_state *b = &skipping.cmd.dynamic_graphics_state;
      bool is_saved = false;
      unsigned last = 0;
      for (unsigned n = 0; n < operations; n++) {
         const unsigned op = pick(20);
         switch (op) {
         default: { /* bind a pipeline, often one of the last ones */
            last = pick(3) ? (last + pick(3)) % PIPELINES : pick(PIPELINES);
            vk_dynamic_graphics_state_copy(a, &pipelines[last].dyn);
            bool known = true;
            for (unsigned k = 0; k < VK_STATIC_STATE_KIND_COUNT; k++)
               known &= b->static_ids[k] == prepared[last]->ids[k];
            vk_dynamic_graphics_state_copy_static(b, prepared[last]);
            binds++;
            skipped += known;
            break;
         }
         case 0: case 1: case 2: case 3: case 4: case 5:
            /* Set a few states.  All commands which do that take the same
             * way as this copy, which has the advantage that it knows them
             * all.  The one for vertex input is different, see below. */
            randomize(&change, pick(2) ? &pipelines[last] : NULL);
            for (unsigned s = 1 + pick(3); s; s--)
               choose(&change.dyn, pick(STATES));
            change.dyn.rasterization_order_access = 0; /* not a state */
            vk_dynamic_graphics_state_copy(a, &change.dyn);
            vk_dynamic_graphics_state_copy(b, &change.dyn);
            break;
         case 6: {
            const VkVertexInputBindingDescription2EXT binding = {
               .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT,
               .binding = pick(3), .stride = pick(4), .inputRate = pick(2), .divisor = pick(2),
            };
            const VkVertexInputAttributeDescription2EXT attribute = {
               .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT,
               .location = pick(3), .binding = binding.binding, .format = 1 + pick(3), .offset = pick(4),
            };
            const unsigned count = pick(2);
            vk_common_CmdSetVertexInputEXT(vk_command_buffer_to_handle(&ordinary.cmd), 1, &binding, count, &attribute);
            vk_common_CmdSetVertexInputEXT(vk_command_buffer_to_handle(&skipping.cmd), 1, &binding, count, &attribute);
            break;
         }
         case 7: {
            const VkDeviceSize strides[2] = {pick(3), pick(3)};
            const unsigned first = pick(MESA_VK_MAX_VERTEX_BINDINGS - 1);
            vk_cmd_set_vertex_binding_strides(&ordinary.cmd, first, 2, strides);
            vk_cmd_set_vertex_binding_strides(&skipping.cmd, first, 2, strides);
            break;
         }
         case 8: case 9: /* a draw */
            vk_dynamic_graphics_state_clear_dirty(a);
            vk_dynamic_graphics_state_clear_dirty(b);
            break;
         case 10: /* an operation of the driver, which restores all of it */
            if (!is_saved) {
               saved[0] = ordinary;
               saved[1] = skipping;
            } else {
               ordinary = saved[0];
               skipping = saved[1];
               memcpy(a->dirty, a->set, sizeof(a->dirty));
               memcpy(b->dirty, b->set, sizeof(b->dirty));
            }
            is_saved = !is_saved;
            break;
         case 11:
            if (!pick(20)) { /* reset */
               vk_dynamic_graphics_state_clear(a);
               vk_dynamic_graphics_state_clear(b);
               is_saved = false;
            }
            break;
         }
         if (!same(&ordinary, &skipping)) {
            fprintf(stderr, "FAIL: sequence %u: different after operation %u of kind %u, pipeline %u\n", sequence, n,
                    op, last);
            return 1;
         }
      }
      for (unsigned i = 0; i < PIPELINES; i++)
         vk_free2(&device.alloc, NULL, prepared[i]);
   }

   unsigned attempts = 0;
   const VkAllocationCallbacks nothing = {
      .pUserData = &attempts, .pfnAllocation = no_memory, .pfnFree = free_nothing,
   };
   CHECK(!vk_static_state_create(&device, &nothing, &pipelines[0].dyn) && attempts == 1);

   printf("PASS: %llu binds, %llu of them of the state that was set, %llu pairs of equal ids\n",
          (unsigned long long)binds, (unsigned long long)skipped, (unsigned long long)equal_ids);
   return 0;
}
