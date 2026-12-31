/* SPDX-License-Identifier: MIT */
#include "stream_bindings.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

/* Maxwell's encoding: constants are an operand of most instructions, LDC loads
 * them with an offset from a register. */
bool
stream_code_root_reads(const nvk_probe_shader &shader,
                       const std::function<void(uint32_t offset, uint32_t bytes)> &read)
{
   uint32_t bytes = 0;
   const uint64_t *code = nvk_probe_shader_code(&shader, &bytes);
   for (uint32_t i = 0; code && i < bytes / 8; i++) {
      if (i % 4 == 0) /* schedules the three which follow */
         continue;
      const uint64_t word = code[i];
      const uint32_t op = word >> 48;
      if (op >> 12 == 0x4 || op >> 8 == 0x51 || op >> 8 == 0x52 || op >> 8 == 0x53) {
         if ((word >> 34 & 0x1f) == 0)
            read((word >> 20 & 0x3fff) * 4, 4);
      } else if ((op & 0xfff8) == 0xef90 && (word >> 36 & 0x1f) == 0) {
         const uint32_t offset = word >> 20 & 0xffff, size = op & 7;
         read(offset, (word >> 8 & 0xff) != 0xff ? nvk_probe_root_part_end(offset) - offset :
                      size == 6 ? 16 : size == 5 ? 8 : 4);
      }
   }
   return code != nullptr;
}

bool
stream_root_reads(const nvk_probe_shader &shader, const std::function<void(uint32_t offset, uint32_t bytes)> &read)
{
   const char *text = nvk_probe_shader_asm(&shader);
   if (!text)
      return stream_code_root_reads(shader, read);
   static const char root[] = "c[0x0][";
   for (const char *p = text; (p = strstr(p, root)) != nullptr;) {
      const char *line = p;
      while (line > text && line[-1] != '\n')
         line--;
      const std::string op(line, p - line);
      p += sizeof(root) - 1;
      const std::string operand(p, strcspn(p, "]"));
      const size_t hex = operand.find("0x");
      const uint32_t offset = hex == std::string::npos ? 0 : strtoul(operand.c_str() + hex, nullptr, 16);
      uint32_t bytes = 4;
      for (uint32_t bits = 64; bits <= 128; bits += 32) {
         if (op.find("ldc") != std::string::npos && op.find(".b" + std::to_string(bits)) != std::string::npos)
            bytes = bits / 8;
      }
      if (operand.find('r') != std::string::npos)
         bytes = nvk_probe_root_part_end(offset) - offset;
      read(offset, bytes);
   }
   return true;
}

void
StreamBindings::fail(const char *format, ...)
{
   if (!error.empty())
      return;
   char text[200];
   va_list args;
   va_start(args, format);
   vsnprintf(text, sizeof(text), format, args);
   va_end(args);
   error = text;
}

const StreamCbuf &
StreamBindings::bound(unsigned group, unsigned slot)
{
   const StreamCbuf &c = model_.cbuf(group, slot);
   if (c.leftover)
      fail("group %u slot %u still holds what an earlier command buffer bound", group, slot);
   return c;
}

uint32_t
StreamBindings::root_word(unsigned group, uint32_t offset)
{
   const StreamCbuf &root = bound(group, 0);
   const auto *cpu = root.valid && offset + 4 <= root.size ?
      static_cast<const uint32_t *>(nvk_stream_map(root.address + offset, 4)) : nullptr;
   if (!cpu) {
      fail("root table is not readable for group %u", group);
      return 0;
   }
   return *cpu;
}

uint64_t
StreamBindings::set_address(const nvk_probe_shader &shader, uint32_t set)
{
   const int slot = nvk_probe_set_slot(&shader, set);
   (slot < 0 ? set_addresses : set_slots)++;
   if (slot < 0) {
      const uint32_t offset = nvk_probe_root_set(set);
      return (uint64_t)root_word(shader.group, offset + 4) << 32 | root_word(shader.group, offset);
   }
   const StreamCbuf &c = bound(shader.group, slot);
   if (!c.valid)
      fail("group %u slot %d for set %u is unbound", shader.group, slot, set);
   return c.address;
}

bool
StreamBindings::reads_set(const nvk_probe_shader &shader, uint32_t set) const
{
   return nvk_probe_set_slot(&shader, set) >= 0 || nvk_probe_root_read_known(&shader, nvk_probe_root_set(set), 8);
}

uint32_t
StreamBindings::set_word(const nvk_probe_shader &shader, uint32_t set, uint32_t offset)
{
   const uint64_t memory = set_address(shader, set);
   const auto *cpu = static_cast<const uint32_t *>(nvk_stream_map(memory + offset, 4));
   if (!cpu) {
      fail("set %u: descriptor memory is not mapped at offset %x", set, offset);
      return 0;
   }
   return *cpu;
}

StreamUbo
StreamBindings::ubo(const nvk_probe_shader &shader, VkDescriptorSetLayout layout, uint32_t set, uint32_t binding,
                    uint32_t element, uint32_t dynamic_before)
{
   const uint32_t offset = nvk_probe_binding_offset(layout, binding, element);
   const int dynamic = nvk_probe_binding_dynamic(layout, binding, element);
   const int slot = nvk_probe_ubo_slot(&shader, set, offset, dynamic);
   StreamUbo u;
   if (slot >= 0) {
      const StreamCbuf &c = bound(shader.group, slot);
      if (c.valid) { /* otherwise it reads zeros, like a null descriptor */
         u.address = c.address;
         u.size = c.size;
      }
      u.promoted = true;
   } else if (dynamic >= 0 ? !nvk_probe_root_read_known(&shader, nvk_probe_root_dynamic_buffer(0, 0), 4) :
                             !reads_set(shader, set)) {
      u.read = false;
   } else if (dynamic >= 0) {
      const uint32_t start = nvk_probe_root_dynamic_start(set);
      dynamic_buffers++;
      if (nvk_probe_root_read_known(&shader, start, 1)) {
         dynamic_before = root_word(shader.group, start & ~3u) >> (8 * (start & 3)) & 0xff;
         dynamic_starts++;
      }
      const uint32_t index = dynamic_before + dynamic;
      u.address = (uint64_t)root_word(shader.group, nvk_probe_root_dynamic_buffer(1, index)) << 32 |
                  root_word(shader.group, nvk_probe_root_dynamic_buffer(0, index));
      u.size = root_word(shader.group, nvk_probe_root_dynamic_buffer(2, index));
   } else {
      u.address = (uint64_t)set_word(shader, set, offset + 4) << 32 | set_word(shader, set, offset);
      u.size = set_word(shader, set, offset + 8);
   }
   return u;
}

void
StreamBindings::check_data(const nvk_probe_shader &shader)
{
   uint64_t address;
   const int slot = nvk_probe_data_slot(&shader, &address);
   if (slot < 0)
      return;
   const StreamCbuf &c = bound(shader.group, slot);
   if (!c.valid || c.address != address)
      fail("group %u slot %d: shader constants at %llx, bound is %llx", shader.group, slot, (unsigned long long)address,
           c.valid ? (unsigned long long)c.address : 0ull);
}
