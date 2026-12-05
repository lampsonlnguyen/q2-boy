#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Builds a console's cartridge-insert scene (art/slot-<system>.q2s) from a rendered clip of it.

    python3 tools/make-slot-scene.py snes render.gif art/slot-snes.q2s [--preview dir]

As q2-n64's tool of the same name: the clip is the console seen from the front on a light
backdrop, with its cartridge lifted clear of it in one frame. From that frame:
  plate   the console cut out of the backdrop (makers' marks blanked), its shadow on the floor
          kept as a darkening, scaled to the Q2's 375x320 view; the player draws the backdrop
          in the Q2 Pod theme's colours;
  cart    the cartridge cut out, with the rectangle where each game's label goes;
  places  where the cartridge sits when it's in, the line it disappears behind, the light.
Where it sits comes from the seated frame, measured once per render (SYSTEMS below), in the
lifted frame's pixels.

File layout (little-endian), as q2-n64's Q2S2:
  "Q2S2", u16 width, u16 height, u32 size, zlib(plate RGBA8888),
  u16 cart_w, u16 cart_h, u32 size, zlib(cart RGBA8888),
  u16 label x, y, w, h (in the cart), i16 seated x, y, u16 slot_y, u16 hover_y,
  u16 light x, y, w, h, u32 reserved.
"""
import argparse
import os
import struct
import zlib

import numpy as np
from PIL import Image
from scipy import ndimage

VIEW_W, VIEW_H = 375, 320

# Per render, in its lifted frame's pixels. seat_top: the cartridge's top when it's in; slot_y:
# where it disappears into the console; light: the power light's box; blank: makers' marks to
# smooth away; scale and foot: how large the console is drawn and where its feet stand.
SYSTEMS = {
    'snes': dict(
        lifted=0,
        seat_top=110, slot_y=188,       # from frame 17 (the camera zooms 3.6% by then; scaled back)
        light=(200, 273, 213, 285),
        blank=[(240, 186, 312, 204),    # the slot housing's embossed lettering
               (377, 165, 422, 173)],   # the top's badge
        scale=1.05, foot=302,
    ),
}


def fill_rows(img, mask):
    out = img.copy()
    for y in range(img.shape[0]):
        xs = np.where(mask[y])[0]
        good = np.where(~mask[y])[0]
        if len(xs) and len(good) >= 2:
            for c in range(3):
                out[y, xs, c] = np.interp(xs, good, img[y, good, c])
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('system', choices=sorted(SYSTEMS))
    ap.add_argument('input')
    ap.add_argument('output')
    ap.add_argument('--preview')
    a = ap.parse_args()
    cfg = SYSTEMS[a.system]
    im = Image.open(a.input)
    im.seek(cfg['lifted'])
    src = np.asarray(im.convert('RGB')).astype(np.float32)
    H, W, _ = src.shape

    for x0, y0, x1, y1 in cfg['blank']:
        box = src[y0:y1, x0:x1]
        m = np.zeros(box.shape[:2], bool)
        m[1:-1, 2:-2] = True
        src[y0:y1, x0:x1] = fill_rows(box, m)

    # The backdrop: what's backdrop-bright and reachable from the frame's edges. The render's dark
    # outlines stop it, so a surface inside them as light as the backdrop (the console's grey under
    # the glow behind it) stays solid. Its brightness there, smoothed, is what a shadow darkens.
    lum = src.mean(2)
    lab_b, _ = ndimage.label(lum >= cfg.get('backdrop', 195))
    edge = np.unique(np.concatenate([lab_b[0], lab_b[-1], lab_b[:, 0], lab_b[:, -1]]))
    backdrop = np.isin(lab_b, edge[edge > 0])
    solid = ndimage.binary_fill_holes(~backdrop)
    w = ndimage.gaussian_filter(backdrop.astype(np.float32), 12)
    bg = ndimage.gaussian_filter(np.where(backdrop, lum, 0), 12) / np.maximum(w, 1e-3)
    lab, n = ndimage.label(solid)
    sizes = ndimage.sum(solid, lab, range(1, n + 1))
    order = np.argsort(sizes)[::-1] + 1
    pieces = sorted(order[:2], key=lambda k: np.where(lab == k)[0].mean())   # the cartridge above
    cart_m, console_m = lab == pieces[0], lab == pieces[1]

    # The cartridge: its box, alpha from its mask (soft edge).
    ys, xs = np.where(cart_m)
    cx0, cx1, cy0, cy1 = xs.min(), xs.max() + 1, ys.min(), ys.max() + 1
    cart = np.zeros((cy1 - cy0, cx1 - cx0, 4), np.float32)
    cart[..., :3] = src[cy0:cy1, cx0:cx1]
    soft = ndimage.gaussian_filter(cart_m[cy0:cy1, cx0:cx1].astype(np.float32), 0.6)
    cart[..., 3] = np.clip(soft * 2 - 0.5, 0, 1) * 255
    # The label: the dark-bordered, coloured panel in the cartridge's upper part.
    sub = src[cy0:cy1, cx0:cx1]
    dark = (sub.mean(2) < 70) | ((sub.max(2) - sub.min(2)) > 60)
    dark[int(dark.shape[0] * 0.75):] = False
    cols = np.where(dark.mean(0) > 0.35)[0]
    rows = np.where(dark.mean(1) > 0.35)[0]
    label = (int(cols.min()), int(rows.min()), int(cols.max() - cols.min() + 1), int(rows.max() - rows.min() + 1))

    # The console over a clear backdrop, its shadow a darkening.
    console_e = ndimage.binary_erosion(console_m, iterations=1)
    shadow = np.clip((bg - lum) / np.maximum(bg, 1), 0, 1) * 1.4
    shadow = ndimage.gaussian_filter(np.where(console_m | cart_m, 0, shadow), 2)
    shadow[shadow < 0.04] = 0
    shadow = np.minimum(shadow, 0.7)
    plate = np.zeros((H, W, 4), np.float32)
    plate[console_e, :3] = src[console_e]
    plate[console_e, 3] = 255
    rest = ~console_e
    plate[rest, 3] = shadow[rest] * 255

    s = cfg['scale']
    ox = VIEW_W / 2 - (W / 2) * s
    oy = cfg['foot'] - console_m.nonzero()[0].max() * s
    def vx(x): return x * s + ox
    def vy(y): return y * s + oy

    def scaled(rgba, size):
        cover = rgba[..., 3] / 255
        pre = [np.asarray(Image.fromarray((rgba[..., i] * cover).astype(np.float32), 'F').resize(size, Image.LANCZOS)) for i in range(3)]
        al = np.clip(np.asarray(Image.fromarray(rgba[..., 3].astype(np.float32), 'F').resize(size, Image.LANCZOS)), 0, 255)
        rgb = np.stack(pre, -1) / np.maximum(al[..., None] / 255, 1e-3)
        return np.dstack([np.clip(rgb, 0, 255), al])

    big = scaled(plate, (round(W * s), round(H * s)))
    plate_out = np.zeros((VIEW_H, VIEW_W, 4), np.float32)
    px, py = round(ox), round(oy)
    for y in range(VIEW_H):
        sy = y - py
        if 0 <= sy < big.shape[0]:
            x_lo, x_hi = max(0, px), min(VIEW_W, px + big.shape[1])
            plate_out[y, x_lo:x_hi] = big[sy, x_lo - px:x_hi - px]

    cw, ch = round(cart.shape[1] * s), round(cart.shape[0] * s)
    cart_out = scaled(cart, (cw, ch))
    lab_v = tuple(round(v * s) for v in label)
    seat = (round(vx(cx0)), round(vy(cfg['seat_top'])))
    slot = round(vy(cfg['slot_y']))
    hover = max(0, slot - ch - 6)
    lx0, ly0, lx1, ly1 = cfg['light']
    light = (round(vx(lx0)), round(vy(ly0)), round((lx1 - lx0) * s), round((ly1 - ly0) * s))

    with open(a.output, 'wb') as f:
        f.write(b'Q2S2' + struct.pack('<HH', VIEW_W, VIEW_H))
        z = zlib.compress(np.rint(plate_out).astype(np.uint8).tobytes(), 9)
        f.write(struct.pack('<I', len(z)) + z)
        f.write(struct.pack('<HH', cw, ch))
        z = zlib.compress(np.rint(cart_out).astype(np.uint8).tobytes(), 9)
        f.write(struct.pack('<I', len(z)) + z)
        f.write(struct.pack('<HHHH', *lab_v))
        f.write(struct.pack('<hhHH', seat[0], seat[1], slot, hover))
        f.write(struct.pack('<HHHH', *light))
        f.write(struct.pack('<I', 0))
    print(f'{a.output}: {os.path.getsize(a.output)} bytes; cart {cw}x{ch}, label {lab_v}, seated {seat}, '
          f'slot {slot}, hover {hover}, light {light}')
    if a.preview:
        os.makedirs(a.preview, exist_ok=True)
        Image.fromarray(np.rint(plate_out).astype(np.uint8), 'RGBA').save(os.path.join(a.preview, 'plate.png'))
        Image.fromarray(np.rint(cart_out).astype(np.uint8), 'RGBA').save(os.path.join(a.preview, 'cart.png'))


if __name__ == '__main__':
    main()
