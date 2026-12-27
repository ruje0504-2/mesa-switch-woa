#!/usr/bin/env python3
"""Pack just the Chromium browser. Fixtures are explicit and opt-in."""
from pathlib import Path
import argparse, base64, zipfile, hashlib
root=Path(__file__).resolve().parents[1]
p=argparse.ArgumentParser()
p.add_argument('out',type=Path)
p.add_argument('--fixture',type=Path)
a=p.parse_args()
files='package.json main.cjs navigation.cjs shell.cjs index.html ui.css ui.js mark.svg mark.ico web-main.cjs web-preload.cjs web-worker.cjs'.split()
a.out.parent.mkdir(parents=True,exist_ok=True)
with zipfile.ZipFile(a.out,'w',compression=zipfile.ZIP_DEFLATED) as z:
 def add(path,name):
  entry=zipfile.ZipInfo(name)
  entry.compress_type=zipfile.ZIP_DEFLATED
  entry.create_system=3
  entry.external_attr=0o100644 << 16
  z.writestr(entry,path.read_bytes())
 for name in files:add(root/'browser'/name,name)
 add(root/'app/nvdec.node','nvdec.node')
 add(root/'FFmpeg-LICENSE.txt','FFmpeg-LICENSE.txt')
 if a.fixture:
  for name in ('web-test.html','web-test.js'):z.write(root/'tests'/name,name)
  encoded=lambda f:base64.b64encode((a.fixture/f).read_bytes()).decode('ascii')
  z.writestr('samples.js',"const fixtureAudio='"+encoded('audio.mp4')+"',fixtureVideo='"+encoded('fmp4.mp4')+"';")
print(hashlib.sha256(a.out.read_bytes()).hexdigest().upper())
