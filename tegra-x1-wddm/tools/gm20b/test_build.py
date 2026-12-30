# SPDX-License-Identifier: MIT
"""Exercise DKSH layout checks without any host tools or GPU."""
import struct
import unittest

from build import decode


def dksh(vs):
    data = bytearray(512)
    struct.pack_into("<9I", data, 0, 0x48534B44, 24, 256, 256, 24, 1,
                     0 if vs else 1, 48, 4)
    words = [0] * 20
    words[0] = 0x60461 if vs else 0x65462
    words[4] = 0xff000
    if vs:
        words[10], words[13] = 1 << 31, 0xf000
    else:
        words[5], words[18] = 1 << 31, 0xf
    struct.pack_into("<20I", data, 304, *words)
    return data


class Layout(unittest.TestCase):
    def test_pair(self):
        for vs in (True, False):
            data = dksh(vs)
            self.assertEqual(decode(data, vs), (4, data[304:]))
            struct.pack_into("<I", data, 32, 24)
            self.assertEqual(decode(data, vs), (24, data[304:]))
            self.assertRaises(ValueError, decode, data, not vs)

    def test_bounds(self):
        for vs in (True, False):
            data = dksh(vs)
            for size in range(len(data)):
                self.assertRaises(ValueError, decode, data[:size], vs)
            for i, value in [(0, 0), (4, 28), (8, 0), (12, 0), (16, 0),
                             (16, 25), (16, 248), (20, 2), (28, 32), (32, 3), (32, 25),
                             (40, 1), (44, 1)]:
                damaged = data[:]
                struct.pack_into("<I", damaged, i, value)
                self.assertRaises(ValueError, decode, damaged, vs)

    def test_code_range(self):
        for vs in (True, False):
            original = dksh(vs)
            self.assertRaises(ValueError, decode, original + b"!", vs)
            for n in (255, 257, 2304):
                data = original[:256] + bytearray(n)
                data[304:384] = original[304:384]
                struct.pack_into("<I", data, 12, n)
                self.assertRaises(ValueError, decode, data, vs)

    def test_shader_interface(self):
        for vs in (True, False):
            for i in range(80):
                data = dksh(vs)
                data[304 + i] ^= 1
                self.assertRaises(ValueError, decode, data, vs)


if __name__ == "__main__":
    unittest.main()
