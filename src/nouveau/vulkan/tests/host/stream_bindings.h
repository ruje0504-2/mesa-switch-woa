/* SPDX-License-Identifier: MIT
 *
 * What a shader would find in its bindings at a draw: NVK's root table,
 * descriptor memory and hardware constant-buffer slots, resolved against the
 * state of a StreamModel.
 */
#ifndef NVK_STREAM_BINDINGS_H
#define NVK_STREAM_BINDINGS_H

#include "stream_model.h"

#include <functional>
#include <string>
#include <vector>

extern "C" {
#include "nvk_probe.h"
}

struct StreamUbo {
   uint64_t address = 0;
   uint32_t size = 0;
   bool promoted = false; /* read through a hardware slot */
   bool read = true;      /* false: the compiled shader does not look at it */
};

/* Goes through all reads of the root table in NAK's listing, which is what the
 * hardware will do. False if the shader was compiled without keeping one. */
bool stream_root_reads(const nvk_probe_shader &shader, const std::function<void(uint32_t offset, uint32_t bytes)> &read);
/* The same from the code, which is all that there is of the shaders of other
 * compilers. False if there is none. */
bool stream_code_root_reads(const nvk_probe_shader &shader,
                            const std::function<void(uint32_t offset, uint32_t bytes)> &read);
/* Where both do not have the same reads, or empty. */
std::string stream_root_reads_differ(const nvk_probe_shader &shader);

/* What these are made of: one entry for each instruction which reads. If the
 * place depends on a register that is all behind it in the same part. */
struct RootRead {
   uint32_t offset, bytes;
   bool operator==(const RootRead &o) const { return offset == o.offset && bytes == o.bytes; }
   bool operator<(const RootRead &o) const { return offset != o.offset ? offset < o.offset : bytes < o.bytes; }
};
std::vector<RootRead> root_reads_of_listing(const char *text);
std::vector<RootRead> root_reads_of_code(const uint64_t *code, uint32_t bytes);
std::string root_reads_differ(std::vector<RootRead> listing, std::vector<RootRead> code);

/* What is wrong with a shader which finds its textures and samplers through
 * words of the root table between `begin` and `end`, or empty. It may read
 * those at `handles` only. If it has none it has to be looked at all the same:
 * there must be its code, and unless it is `foreign`, the work of another
 * compiler, a listing which says the same. Null means that there is none. */
std::string root_handles_wrong(const std::vector<RootRead> *listing, const std::vector<RootRead> *code, bool foreign,
                               uint32_t begin, uint32_t end, const std::vector<uint32_t> &handles);
std::string stream_handles_wrong(const nvk_probe_shader &shader, bool foreign, uint32_t begin, uint32_t end,
                                 const std::vector<uint32_t> &handles);

class StreamBindings {
public:
   explicit StreamBindings(const StreamModel &model) : model_(model) {}

   uint32_t root_word(unsigned group, uint32_t offset);
   /* Memory of a descriptor set as the shader addresses it. */
   uint64_t set_address(const nvk_probe_shader &shader, uint32_t set);
   uint32_t set_word(const nvk_probe_shader &shader, uint32_t set, uint32_t offset);
   /* Does the compiled shader look at the memory of this set? */
   bool reads_set(const nvk_probe_shader &shader, uint32_t set) const;
   /* Dynamic buffers follow those of the sets before, which the shader may
    * have been compiled to know. */
   StreamUbo ubo(const nvk_probe_shader &shader, VkDescriptorSetLayout layout, uint32_t set, uint32_t binding,
                 uint32_t element = 0, uint32_t dynamic_before = 0);
   /* Are the shader's own constants bound where it reads them? */
   void check_data(const nvk_probe_shader &shader);
   /* What gl_BaseVertex and gl_BaseInstance read. */
   uint32_t base_vertex(unsigned group) { return root_word(group, nvk_probe_root_base_vertex()); }
   uint32_t base_instance(unsigned group) { return root_word(group, nvk_probe_root_base_instance()); }

   std::string error; /* the first thing which could not be read */
   /* How shaders got at what was asked for */
   uint64_t set_slots = 0, set_addresses = 0, dynamic_buffers = 0, dynamic_starts = 0;

private:
   const StreamCbuf &bound(unsigned group, unsigned slot);
   void fail(const char *format, ...) __attribute__((format(printf, 2, 3)));
   const StreamModel &model_;
};

#endif
