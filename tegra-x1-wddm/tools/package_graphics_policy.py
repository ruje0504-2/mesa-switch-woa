#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Package the repository's promotion policy for the on-device boot tool."""
import argparse
import hashlib
import json
from pathlib import Path, PureWindowsPath
import re
import shutil


def wow_d3d11_selection(selected: dict) -> dict:
    """Bind the three WOW DDI slots to one package and its private x86 pair."""
    if not isinstance(selected, dict) or not isinstance(selected.get("components"), dict):
        raise ValueError("WOW D3D11 requires a selected component profile")
    if not isinstance(selected.get("directory"), str) or not PureWindowsPath(selected["directory"]).is_absolute():
        raise ValueError("WOW D3D11 requires a selected package directory")
    components = {}
    for name in ("private-x86/TegraGpuD3DVk.dll", "private-x86/libvulkan_nouveau.dll"):
        digest = selected["components"].get(name)
        if not isinstance(digest, str) or not re.fullmatch("[0-9a-f]{64}", digest):
            raise ValueError(f"Missing tracked private x86 component: {name}")
        components[name] = digest
    return {"directory": selected["directory"], "components": components}


def stage_graphics_policy(root: Path, output: Path, *, wow_d3d11: bool = False) -> str:
    display = root / "tegra-x1-wddm"
    scripts = display / "tools/tgd3d-default"
    sources = [
        scripts / "Native-Boot.ps1",
        scripts / "Baseline-Promotion.ps1",
        scripts / "Baseline-Device.ps1",
        scripts / "Install-GraphicsBootPolicy.ps1",
        scripts / "Invoke-GraphicsBootPolicy.ps1",
        display / "docs/open-faults.json",
        display / "docs/graphics-baseline.json",
    ]
    output.mkdir(parents=True, exist_ok=True)
    hashes = {}
    for source in sources:
        target = output / source.name
        shutil.copyfile(source, target)
        hashes[source.name] = hashlib.sha256(target.read_bytes()).hexdigest()
    manifest = output / "graphics-policy-manifest.json"
    policy = {"schema": 1, "files": hashes}
    if wow_d3d11:
        selected = json.loads((output / "graphics-baseline.json").read_bytes())
        policy["wow_d3d11"] = wow_d3d11_selection(selected)
    body = json.dumps(policy, indent=2, sort_keys=True) + "\n"
    manifest.write_bytes(body.encode("utf-8"))
    return hashlib.sha256(manifest.read_bytes()).hexdigest()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--wow-d3d11", action="store_true",
                        help="require the selected private x86 driver in the DX9, DX10 and DX11 slots")
    args = parser.parse_args()
    print(stage_graphics_policy(Path(__file__).resolve().parents[2], args.out, wow_d3d11=args.wow_d3d11))
