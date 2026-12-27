#!/bin/bash
set -eu
cd "$(dirname "$0")/.."
out="${1:?output directory}"
geometry="${2:-1280x720}"
mkdir -p "$out"
ffmpeg -v error -f lavfi -i "testsrc2=size=$geometry:rate=24:duration=2" -f lavfi -i 'anullsrc=r=48000:cl=stereo:d=2' -map 0:v:0 -map 1:a:0 -c:v libx264 -profile:v main -pix_fmt yuv420p -preset veryfast -g 24 -bf 2 -refs 2 -c:a aac -movflags +faststart -threads 2 -y "$out/test-av.mp4"
ffmpeg -v error -i "$out/test-av.mp4" -an -vcodec copy -movflags '+empty_moov+frag_keyframe+default_base_moof+dash' -y "$out/fmp4.mp4"
ffmpeg -v error -i "$out/test-av.mp4" -vn -acodec copy -movflags '+empty_moov+frag_keyframe+default_base_moof+dash' -y "$out/audio.mp4"
node tests/segments.cjs "$out/fmp4.mp4"
node tests/seek.cjs "$out/fmp4.mp4"
