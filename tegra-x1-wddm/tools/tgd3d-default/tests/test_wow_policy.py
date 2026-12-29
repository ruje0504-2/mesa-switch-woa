# SPDX-License-Identifier: MIT
"""Check the opt-in without staging an actual boot policy on a device."""
import hashlib
import json
from pathlib import Path
import shutil
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[4]
sys.path.insert(0, str(ROOT / "tegra-x1-wddm/tools"))
from package_graphics_policy import wow_d3d11_selection, stage_graphics_policy


class WowPolicy(unittest.TestCase):
    def setUp(self):
        self.pair = {"private-x86/TegraGpuD3DVk.dll": "a" * 64,
                     "private-x86/libvulkan_nouveau.dll": "b" * 64}
        self.profile = {"directory": r"C:\GPU\fixture", "components": self.pair.copy()}

    def test_selection_is_pinned_in_manifest(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            display = root / "tegra-x1-wddm"
            (display / "docs").mkdir(parents=True)
            (display / "docs/open-faults.json").write_text("{}")
            scripts = display / "tools/tgd3d-default"
            scripts.mkdir(parents=True)
            for script in (ROOT / "tegra-x1-wddm/tools/tgd3d-default").glob("*.ps1"):
                shutil.copyfile(script, scripts / script.name)
            source = display / "docs/graphics-baseline.json"
            self.profile["components"]["private-x86/other.dll"] = "c" * 64
            source.write_text(json.dumps(self.profile))
            original = source.read_bytes()
            folder = root / "stage"
            baseline = folder / source.name
            manifest = folder / "graphics-policy-manifest.json"
            old = stage_graphics_policy(root, folder)
            self.assertNotIn("wow_d3d11", json.loads(manifest.read_bytes()))
            new = stage_graphics_policy(root, folder, wow_d3d11=True)
            self.assertNotEqual(new, old)
            self.assertEqual(new, hashlib.sha256(manifest.read_bytes()).hexdigest())
            data = json.loads(manifest.read_bytes())
            self.assertEqual(data["files"][source.name], hashlib.sha256(original).hexdigest())
            self.assertEqual(baseline.read_bytes(), original)
            self.assertEqual(data["wow_d3d11"], {"directory": self.profile["directory"],
                                                 "components": self.pair})
            self.assertEqual(stage_graphics_policy(root, folder), old)
            self.assertEqual(source.read_bytes(), original)

    def test_incomplete_profile(self):
        for name in self.pair:
            for invalid in (None, "A" * 64, "a" * 63):
                with self.assertRaises(ValueError):
                    wow_d3d11_selection(dict(self.profile, components={**self.pair, name: invalid}))
            with self.assertRaises(ValueError):
                wow_d3d11_selection(dict(self.profile, components={name: self.pair[name]}))
        for directory in ("", " ", "relative", "C:relative", None):
            with self.assertRaises(ValueError):
                wow_d3d11_selection(dict(self.profile, directory=directory))
        with self.assertRaises(ValueError):
            wow_d3d11_selection({"directory": self.profile["directory"]})


if __name__ == "__main__":
    unittest.main()
