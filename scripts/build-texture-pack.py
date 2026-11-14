#!/usr/bin/env python3
"""Builds an HD texture pack from the game's own textures.

Run the game with "Dump textures" on (or UC2_TEXTURE_DUMP=1): every texture it
uses is written to <data>/dump/textures/<id>.tga. This script upscales them
with Real-ESRGAN (realesrgan-ncnn-vulkan, github.com/xinntao/Real-ESRGAN) and
writes <data>/override/textures/<id>.dds, which the game loads with "Load HD
texture packs" on. Nothing leaves your machine; the pack is made from your
copy of the game.

- Colour goes through Real-ESRGAN, alpha through a bilinear resize (as the
  GPU samples the original, so alpha-tested surfaces get no new holes).
- Textures are padded with their own opposite edges before upscaling and cut
  back afterwards, so tiling textures stay seamless.
- Masks and weight maps (by name: TextureN, *alpha*, *mask*, *shadow*,
  lm_*) are resized smoothly instead: they are data, not pictures.
- The result is capped at --max pixels a side and saved with mipmaps by
  ImageMagick (for textures with alpha, from mipmaps made here: colour and
  alpha filtered apart, so transparent patches don't turn black), in the
  original's DXT kind (DXT3 stays DXT3: its exact alpha
  steps matter to the game's combiners); other formats with alpha
  uncompressed (capped at 1024).
- Textures already in the pack are skipped, so it can be run again after more
  dumping.

Usage:
  build-texture-pack.py --esrgan /path/to/realesrgan-ncnn-vulkan \
      [--data ~/.local/share/uc2-native] [--scale 4] [--max 2048]
"""
import argparse
import re
import os
import shutil
import subprocess
import sys
import tempfile

from PIL import Image


def bleed(im):
    """The colour of an RGBA image whose alpha is a cut-out (only 0 and 255),
    with the cut-out texels filled from the nearest visible ones: they are
    black (DXT1's transparent texel), and upscaled as they are the black
    spreads past the edge. Other alpha (masks the game's shaders use, with
    real colour under alpha 0) leaves the colour as it is."""
    import numpy as np

    a = np.asarray(im).astype(np.float32)
    alpha = a[..., 3]
    if not np.isin(alpha, (0, 255)).all():
        return im.convert("RGB")
    rgb, known = a[..., :3].copy(), alpha > 0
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


# NV2A colour formats (names.txt, from uc2-run --dump-textures).
DXT1, DXT3, DXT5 = 0x0C, 0x0E, 0x0F
DATA_NAME = re.compile(r"^texture\d+$|alpha|mask|shadow|^lm_", re.I)


def read_names(dump):
    """id -> (texture name, NV2A colour format) from the disc dump's index."""
    names = {}
    path = os.path.join(dump, "names.txt")
    if os.path.exists(path):
        for line in open(path):
            p = line.split()
            if len(p) >= 4 and p[0] not in names:
                names[p[0]] = (p[1].split(":", 1)[-1], int(p[3], 16))
    return names


def compression(fmt, alpha):
    """The original's DXT kind, so alpha keeps its precision (DXT3's exact
    4-bit steps turn into DXT5's interpolated ones otherwise, and small
    values the game's combiners multiply by become 0: black specks); other
    formats with alpha uncompressed."""
    if alpha is None:
        return "dxt1"
    if fmt == DXT3:
        return "dxt3"
    if fmt == DXT5 or (fmt == DXT1 and alpha is not None):
        return "dxt5"
    if fmt is not None:
        return "none"
    return "dxt5"


def dxt5_to_dxt3(path, alpha):
    """Rewrites an ImageMagick DXT5 file (it has no DXT3 encoder) as DXT3: the
    colour blocks are the same, the alpha becomes explicit 4-bit steps, from
    `alpha` box-filtered to each level."""
    import struct

    import numpy as np

    b = bytearray(open(path, "rb").read())
    h, w = struct.unpack_from("<II", b, 12)
    levels = max(1, struct.unpack_from("<I", b, 28)[0])
    off = 128
    for _ in range(levels):
        bw, bh = max(1, (w + 3) // 4), max(1, (h + 3) // 4)
        a = alpha.resize((w, h), Image.BOX) if (w, h) != alpha.size else alpha
        n = (np.asarray(a, dtype=np.uint16) + 8) // 17  # 4-bit steps
        n = np.pad(n, ((0, bh * 4 - h), (0, bw * 4 - w)), mode="edge").astype(np.uint8)
        t = n.reshape(bh, 4, bw, 4).transpose(0, 2, 1, 3).reshape(bh * bw, 16)  # texels per block
        q = (t[:, 0::2] | (t[:, 1::2] << 4)).astype(np.uint8)  # 8 bytes per block
        blocks = np.frombuffer(bytes(b[off:off + bw * bh * 16]), np.uint8).reshape(-1, 16).copy()
        blocks[:, :8] = q
        b[off:off + bw * bh * 16] = blocks.tobytes()
        off += bw * bh * 16
        w, h = max(1, w // 2), max(1, h // 2)
    b[84:88] = b"DXT3"
    open(path, "wb").write(bytes(b))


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
    names = read_names(dump)
    try:
        # 1. Colour, padded with its own opposite edges (wrap-around).
        for tid in todo:
            im = Image.open(os.path.join(dump, tid + ".tga")).convert("RGBA")
            w, h = im.size
            if min(w, h) < a.min:
                continue
            name, fmt = names.get(tid, ("", None))
            alpha = im.getchannel("A")
            alpha = alpha if alpha.getextrema() != (255, 255) else None
            if DATA_NAME.search(name):
                # A mask or weight map, not a picture: resized smoothly (the
                # network turns soft gradients into hard-edged blobs). Colour
                # on its own: Pillow resizes RGBA premultiplied, which wipes
                # the colour wherever alpha is 0, and terrain weight maps keep
                # their weights in the colour with alpha 0 (Judgment's
                # Texture3: the whole terrain went black).
                rgb = im.convert("RGB").resize((w * a.scale, h * a.scale), Image.BICUBIC)
                meta[tid] = (w, h, 0, alpha, fmt, rgb)
                continue
            p = max(4, min(w, h) // 8)
            rgb = bleed(im)
            pad = Image.new("RGB", (w + 2 * p, h + 2 * p))
            for dx in (-1, 0, 1):
                for dy in (-1, 0, 1):
                    pad.paste(rgb, (p + dx * w, p + dy * h))
            pad.save(os.path.join(src_dir, tid + ".png"))
            meta[tid] = (w, h, p, alpha, fmt, None)

        # 2. Real-ESRGAN over the whole folder (on the GPU, through Vulkan),
        # when there is anything for it.
        if os.listdir(src_dir):
            models = os.path.join(os.path.dirname(os.path.abspath(a.esrgan)), "models")
            cmd = [a.esrgan, "-i", src_dir, "-o", up_dir, "-n", a.model, "-s", str(a.scale), "-f", "png", "-m", models]
            print("upscaling:", " ".join(cmd), flush=True)
            r = subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
            if r.returncode != 0:
                sys.exit("Real-ESRGAN failed:\n" + r.stderr[-2000:])

        # 3. Cut the padding off, add the alpha, cap the size, save as DDS.
        done = 0
        for tid, (w, h, p, alpha, fmt, smooth) in meta.items():
            if smooth is not None:
                up = smooth.convert("RGB")
            else:
                up_path = os.path.join(up_dir, tid + ".png")
                if not os.path.exists(up_path):
                    print(f"  {tid}: no output, skipped", flush=True)
                    continue
                up = Image.open(up_path).convert("RGB")
                s = a.scale
                up = up.crop((p * s, p * s, (p + w) * s, (p + h) * s))
            W, H = up.size
            comp = compression(fmt, alpha)
            k = min(1.0, (a.max if comp != "none" else min(a.max, 1024)) / max(W, H))
            if k < 1.0:
                W, H = max(1, int(W * k)), max(1, int(H * k))
                up = up.resize((W, H), Image.LANCZOS)
            if alpha is not None:
                img = up.convert("RGBA")
                # Bilinear, as the GPU samples the original: a sharper filter
                # grows the texels under an alpha-tested material's
                # threshold into visible holes.
                img.putalpha(alpha.resize((W, H), Image.BILINEAR))
            else:
                img = up
            png = os.path.join(work, tid + ".png")
            img.save(png)
            pngs = [png]
            if alpha is not None:
                # The mipmaps made here, colour and alpha each box-filtered on
                # their own: ImageMagick's own weight colour by alpha, so where
                # alpha is 0 (most of the game's masks have such patches) its
                # smaller levels turn black, and surfaces got black blotches
                # at a distance.
                lw, lh, k = W, H, 1
                while lw > 1 or lh > 1:
                    lw, lh = max(1, lw // 2), max(1, lh // 2)
                    lvl = up.resize((lw, lh), Image.BOX).convert("RGBA")
                    lvl.putalpha(img.getchannel("A").resize((lw, lh), Image.BOX))
                    pngs.append(os.path.join(work, f"{tid}.{k}.png"))
                    lvl.save(pngs[-1])
                    k += 1
            dds = os.path.join(out, tid + ".dds")
            im_comp = "dxt5" if comp == "dxt3" else comp
            # ImageMagick writes the full mipmap chain by default.
            mips = ["-define", "dds:mipmaps=fromlist"] if len(pngs) > 1 else []
            r = subprocess.run(["magick", *pngs, "-define", f"dds:compression={im_comp}", *mips, dds],
                               capture_output=True, text=True)
            if r.returncode == 0 and comp == "dxt3":
                dxt5_to_dxt3(dds, img.getchannel("A"))
            for f in pngs:
                os.remove(f)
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
