# SPDX-License-Identifier: MIT
"""Check the opt-in without staging an actual boot policy on a device."""
import hashlib
import json
from pathlib import Path
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[4]
sys.path.insert(0, str(ROOT / "tegra-x1-wddm/tools"))
from package_graphics_policy import wow_d3d11_selection, stage_graphics_policy


class WowPolicy(unittest.TestCase):
    def test_selection_is_pinned_in_manifest(self):
        source = ROOT / "tegra-x1-wddm/docs/graphics-baseline.json"
        original = source.read_bytes()
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            baseline = folder / source.name
            manifest = folder / "graphics-policy-manifest.json"
            old = stage_graphics_policy(ROOT, folder)
            self.assertEqual(baseline.read_bytes(), original)
            new = stage_graphics_policy(ROOT, folder, wow_d3d11=True)
            self.assertNotEqual(new, old)
            self.assertEqual(new, hashlib.sha256(manifest.read_bytes()).hexdigest())
            self.assertEqual(json.loads(manifest.read_bytes())["files"][source.name],
                             hashlib.sha256(baseline.read_bytes()).hexdigest())
            self.assertEqual(baseline.read_bytes(), original)
            selected = json.loads(original)
            binding = json.loads(manifest.read_bytes())["wow_d3d11"]
            self.assertEqual(binding["directory"], selected["directory"])
            expected = {k: v for k, v in selected["components"].items() if k.startswith("private-x86/")}
            self.assertEqual(binding["components"], expected)
            self.assertEqual(stage_graphics_policy(ROOT, folder), old)
            self.assertEqual(source.read_bytes(), original)

    def test_incomplete_profile(self):
        for name in ("TegraGpuD3DVk.dll", "libvulkan_nouveau.dll"):
            profile = {"directory": "test", "components": {"private-x86/" + name: "a" * 64}}
            with self.assertRaises(ValueError):
                wow_d3d11_selection(profile)


if __name__ == "__main__":
    unittest.main()
