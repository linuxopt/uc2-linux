#!/usr/bin/env python3
"""Builds an HD texture pack from the game's own textures.

Run the game with "Dump textures" on (or UC2_TEXTURE_DUMP=1): every texture it
uses is written to <data>/dump/textures/<id>.tga. This script upscales them
with Real-ESRGAN (realesrgan-ncnn-vulkan, github.com/xinntao/Real-ESRGAN) and
writes <data>/override/textures/<id>.dds, which the game loads with "Load HD
texture packs" on. Nothing leaves your machine; the pack is made from your
copy of the game.

- Colour goes through Real-ESRGAN, alpha through a Lanczos resize.
- Textures are padded with their own opposite edges before upscaling and cut
  back afterwards, so tiling textures stay seamless.
- The result is capped at --max pixels a side and saved as DXT1 (opaque) or
  DXT5 (with alpha) with mipmaps, by ImageMagick.
- Textures already in the pack are skipped, so it can be run again after more
  dumping.

Usage:
  build-texture-pack.py --esrgan /path/to/realesrgan-ncnn-vulkan \
      [--data ~/.local/share/uc2-native] [--scale 4] [--max 2048]
"""
import argparse
import os
import shutil
import subprocess
import sys
import tempfile

from PIL import Image


def bleed(im):
    """The colour of an RGBA image with its fully transparent texels filled
    from the nearest visible ones. They are black in most of the game's
    textures (DXT1's transparent texel); upscaled as they are, the black
    spreads past the alpha edge as dark blotches."""
    import numpy as np

    a = np.asarray(im).astype(np.float32)
    rgb, known = a[..., :3].copy(), a[..., 3] > 0
    if known.all() or not known.any():
        return im.convert("RGB")
    h, w = known.shape
    for r in (1, 2, 4, 8, 16, 32, 64, 128):
        if known.all():
            break
        m = known.astype(np.float32)
        s = np.zeros_like(rgb)
        c = np.zeros_like(m)
        for dy in (-r, 0, r):
            for dx in (-r, 0, r):
                s += np.roll(np.roll(rgb * m[..., None], dy, 0), dx, 1)
                c += np.roll(np.roll(m, dy, 0), dx, 1)
        fill = (~known) & (c > 0)
        rgb[fill] = s[fill] / c[fill][:, None]
        known = known | fill
    return Image.fromarray(np.clip(rgb, 0, 255).astype(np.uint8), "RGB")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--data", default=os.path.expanduser("~/.local/share/uc2-native"))
    ap.add_argument("--esrgan", required=True, help="realesrgan-ncnn-vulkan binary (its models/ next to it)")
    ap.add_argument("--model", default="realesrgan-x4plus")
    ap.add_argument("--scale", type=int, default=4, choices=(2, 3, 4))
    ap.add_argument("--max", type=int, default=2048, help="largest side of a replacement")
    ap.add_argument("--min", type=int, default=16, help="smallest side of a texture worth upscaling")
    ap.add_argument("--force", action="store_true", help="rebuild textures already in the pack")
    a = ap.parse_args()

    dump = os.path.join(a.data, "dump", "textures")
    out = os.path.join(a.data, "override", "textures")
    os.makedirs(out, exist_ok=True)
    if not os.path.isdir(dump):
        sys.exit(f"no dumped textures in {dump}: play with 'Dump textures' on first")

    todo = []
    for name in sorted(os.listdir(dump)):
        if not name.endswith(".tga"):
            continue
        tid = name[:-4]
        if not a.force and os.path.exists(os.path.join(out, tid + ".dds")):
            continue
        todo.append(tid)
    print(f"{len(todo)} textures to upscale ({dump} -> {out})", flush=True)
    if not todo:
        return

    work = tempfile.mkdtemp(prefix="uc2-texpack-")
    src_dir, up_dir = os.path.join(work, "in"), os.path.join(work, "up")
    os.makedirs(src_dir)
    os.makedirs(up_dir)
    meta = {}
    try:
        # 1. Colour, padded with its own opposite edges (wrap-around).
        for tid in todo:
            im = Image.open(os.path.join(dump, tid + ".tga")).convert("RGBA")
            w, h = im.size
            if min(w, h) < a.min:
                continue
            p = max(4, min(w, h) // 8)
            rgb = bleed(im)
            pad = Image.new("RGB", (w + 2 * p, h + 2 * p))
            for dx in (-1, 0, 1):
                for dy in (-1, 0, 1):
                    pad.paste(rgb, (p + dx * w, p + dy * h))
            pad.save(os.path.join(src_dir, tid + ".png"))
            alpha = im.getchannel("A")
            meta[tid] = (w, h, p, alpha if alpha.getextrema() != (255, 255) else None)

        # 2. Real-ESRGAN over the whole folder (on the GPU, through Vulkan).
        models = os.path.join(os.path.dirname(os.path.abspath(a.esrgan)), "models")
        cmd = [a.esrgan, "-i", src_dir, "-o", up_dir, "-n", a.model, "-s", str(a.scale), "-f", "png", "-m", models]
        print("upscaling:", " ".join(cmd), flush=True)
        r = subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        if r.returncode != 0:
            sys.exit("Real-ESRGAN failed:\n" + r.stderr[-2000:])

        # 3. Cut the padding off, add the alpha, cap the size, save as DDS.
        done = 0
        for tid, (w, h, p, alpha) in meta.items():
            up_path = os.path.join(up_dir, tid + ".png")
            if not os.path.exists(up_path):
                print(f"  {tid}: no output, skipped", flush=True)
                continue
            up = Image.open(up_path).convert("RGB")
            s = a.scale
            up = up.crop((p * s, p * s, (p + w) * s, (p + h) * s))
            W, H = up.size
            k = min(1.0, a.max / max(W, H))
            if k < 1.0:
                W, H = max(1, int(W * k)), max(1, int(H * k))
                up = up.resize((W, H), Image.LANCZOS)
            if alpha is not None:
                img = up.convert("RGBA")
                img.putalpha(alpha.resize((W, H), Image.LANCZOS))
            else:
                img = up
            png = os.path.join(work, tid + ".png")
            img.save(png)
            dds = os.path.join(out, tid + ".dds")
            comp = "dxt5" if alpha is not None else "dxt1"
            # ImageMagick writes the full mipmap chain by default.
            r = subprocess.run(["magick", png, "-define", f"dds:compression={comp}", dds],
                               capture_output=True, text=True)
            os.remove(png)
            if r.returncode != 0:
                print(f"  {tid}: DDS failed: {r.stderr.strip()[:200]}", flush=True)
                continue
            done += 1
            if done % 50 == 0:
                print(f"  {done}/{len(meta)}", flush=True)
        print(f"{done} replacement textures written to {out}", flush=True)
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    main()
