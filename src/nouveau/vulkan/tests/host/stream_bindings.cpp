/* SPDX-License-Identifier: MIT */
#include "stream_bindings.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

/* Do the operands of an instruction have 64 bits? These are for doubles, or
 * convert from such a type. */
static bool
wide_operands(uint64_t word)
{
   static constexpr struct { uint16_t op, mask; } doubles[] = {
      {0x4c50, 0xfff8} /* dmnmx */, {0x4c70, 0xfff8} /* dadd */, {0x4c80, 0xfff8} /* dmul */,
      {0x4b70, 0xfff0} /* dfma */, {0x5370, 0xfff0} /* dfma */, {0x4b80, 0xfff0} /* dsetp */};
   static constexpr uint16_t conversions[] = {0x4ca8 /* f2f */, 0x4cb0 /* f2i */, 0x4cb8 /* i2f */, 0x4ce0 /* i2i */};
   const uint16_t op = word >> 48;
   for (const auto &d : doubles)
      if ((op & d.mask) == d.op) return true;
   for (const uint16_t c : conversions)
      if ((op & 0xfff8) == c) return (word >> 10 & 3) == 3;
   return false;
}

/* Maxwell's encoding: constants are an operand of most instructions, LDC loads
 * them with an offset from a register. */
std::vector<RootRead>
root_reads_of_code(const uint64_t *code, uint32_t bytes)
{
   static constexpr uint8_t widths[8] = {1, 1, 2, 2, 4, 8, 16, 0};
   std::vector<RootRead> reads;
   for (uint32_t i = 0; i < bytes / 8; i++) {
      if (i % 4 == 0) /* schedules the three which follow */
         continue;
      const uint64_t word = code[i];
      const uint32_t op = word >> 48;
      if (op >> 12 == 0x4 || op >> 8 == 0x51 || op >> 8 == 0x52 || op >> 8 == 0x53) {
         if ((word >> 34 & 0x1f) == 0)
            reads.push_back({uint32_t(word >> 20 & 0x3fff) * 4, wide_operands(word) ? 8u : 4u});
      } else if ((op & 0xfff8) == 0xef90 && (word >> 36 & 0x1f) == 0) {
         const uint32_t offset = word >> 20 & 0xffff;
         reads.push_back({offset, (word >> 8 & 0xff) != 0xff ? nvk_probe_root_part_end(offset) - offset : widths[op & 7]});
      }
   }
   return reads;
}

/* The same width from the name of an instruction, with its types. */
static uint32_t
listed_width(const std::string &name)
{
   std::vector<std::string> parts;
   for (size_t at = 0; at <= name.size();) {
      const size_t dot = std::min(name.find('.', at), name.size());
      parts.push_back(name.substr(at, dot - at));
      at = dot + 1;
   }
   uint32_t types[2] = {}, count = 0;
   for (size_t i = 1; i < parts.size() && count < 2; i++) {
      const std::string &t = parts[i];
      if (t.size() > 1 && strchr("fiub", t[0]) && t.find_first_not_of("0123456789", 1) == std::string::npos)
         types[count++] = strtoul(t.c_str() + 1, nullptr, 10);
   }
   if (parts[0] == "ldc")
      return types[0] / 8;
   for (const char *wide : {"dadd", "dfma", "dmnmx", "dmul", "dsetp"})
      if (parts[0] == wide) return 8;
   /* Conversions have the type of the result first. */
   for (const char *conversion : {"f2f", "f2i", "i2f", "i2i"})
      if (parts[0] == conversion && types[1] == 64) return 8;
   return 4;
}

std::vector<RootRead>
root_reads_of_listing(const char *text)
{
   static const char root[] = "c[0x0][";
   std::vector<RootRead> reads;
   for (const char *p = text; (p = strstr(p, root)) != nullptr;) {
      const char *line = p;
      while (line > text && line[-1] != '\n')
         line--;
      /* The name is behind the results. */
      const std::string before(line, p - line);
      const size_t results = before.find(" = "), name = before.find_first_not_of(' ', results == std::string::npos ? 0 : results + 3);
      p += sizeof(root) - 1;
      const std::string operand(p, strcspn(p, "]"));
      const size_t hex = operand.find("0x");
      const uint32_t offset = hex == std::string::npos ? 0 : strtoul(operand.c_str() + hex, nullptr, 16);
      reads.push_back({offset, operand.find('r') != std::string::npos ? nvk_probe_root_part_end(offset) - offset :
                               listed_width(before.substr(name, before.find(' ', name) - name))});
   }
   return reads;
}

std::string
root_reads_differ(std::vector<RootRead> listing, std::vector<RootRead> code)
{
   std::sort(listing.begin(), listing.end());
   std::sort(code.begin(), code.end());
   const auto [l, c] = std::mismatch(listing.begin(), listing.end(), code.begin(), code.end());
   if (l == listing.end() && c == code.end())
      return "";
   /* The lesser one of both is not among the others, or not as often. */
   const bool listed = c == code.end() || (l != listing.end() && *l < *c);
   const RootRead &read = listed ? *l : *c;
   char text[120];
   snprintf(text, sizeof(text), "%u bytes at %x of the root table are read more often in its %s", read.bytes, read.offset,
            listed ? "listing than in its code" : "code than in its listing");
   return text;
}

bool
stream_root_reads(const nvk_probe_shader &shader, const std::function<void(uint32_t offset, uint32_t bytes)> &read)
{
   const char *text = nvk_probe_shader_asm(&shader);
   if (!text)
      return false;
   for (const RootRead &r : root_reads_of_listing(text))
      read(r.offset, r.bytes);
   return true;
}

bool
stream_code_root_reads(const nvk_probe_shader &shader,
                       const std::function<void(uint32_t offset, uint32_t bytes)> &read)
{
   uint32_t bytes = 0;
   const uint64_t *code = nvk_probe_shader_code(&shader, &bytes);
   if (!code || !bytes)
      return false;
   for (const RootRead &r : root_reads_of_code(code, bytes))
      read(r.offset, r.bytes);
   return true;
}

std::string
root_handles_wrong(const std::vector<RootRead> *listing, const std::vector<RootRead> *code, bool foreign, uint32_t begin,
                   uint32_t end, const std::vector<uint32_t> &handles)
{
   if (!code || (!listing && !foreign))
      return code ? "there is no listing" : "there is no code";
   for (const RootRead &r : foreign ? *code : *listing) {
      for (uint32_t at = std::max(r.offset & ~3u, begin); at < std::min(r.offset + r.bytes, end); at += 4) {
         if (std::find(handles.begin(), handles.end(), at) == handles.end())
            return "it reads handle " + std::to_string((at - begin) / 4) + ", which belongs to none of its slots";
      }
   }
   /* What the code of another compiler says can be trusted if it is right for
    * those which have a listing. */
   return foreign ? "" : root_reads_differ(*listing, *code);
}

std::string
stream_handles_wrong(const nvk_probe_shader &shader, bool foreign, uint32_t begin, uint32_t end,
                     const std::vector<uint32_t> &handles)
{
   std::vector<RootRead> listing, code;
   const bool listed = stream_root_reads(shader, [&](uint32_t offset, uint32_t bytes) { listing.push_back({offset, bytes}); });
   const bool coded = stream_code_root_reads(shader, [&](uint32_t offset, uint32_t bytes) { code.push_back({offset, bytes}); });
   return root_handles_wrong(listed ? &listing : nullptr, coded ? &code : nullptr, foreign, begin, end, handles);
}

std::string
stream_root_reads_differ(const nvk_probe_shader &shader)
{
   return stream_handles_wrong(shader, false, 0, 0, {});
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
