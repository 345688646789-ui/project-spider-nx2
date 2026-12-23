#!/usr/bin/env python3
"""bbport: the Switch button prompts (bb_switch_prompt_icons.inc) from the icon pack
"Switch Button Icons and Controls" by Zacksly (https://zacksly.itch.io, CC BY 3.0).

The pack's "Buttons Full Solid" shapes are restyled to sit in the game's key guide like its own
icons: a charcoal button with a soft bevel and the letter in the game's tan, at the size and inset
of the game's 32x32 icons (round buttons 3 px in from each edge; shoulder buttons the full width).
The output is the icons at 128x128, straight-alpha RGBA8, zlib-compressed, for bb_switch_prompts.cpp.

  python3 -I make_prompt_icons.py "<pack folder>" bb_switch_prompt_icons.inc [preview.png]
"""
import struct
import sys
import zlib

SIDE = 128
# The game's key guide icon -> the pack's icon (Switch 2 layout of the port's pad table:
# cross B, circle A, square Y, triangle X, L1 L, R1 R, L2 ZL, R2 ZR, L3/R3 stick clicks,
# options +, touchpad -). The d-pad icons stay the game's (no entry).
ICONS = [
    ('KG_OK', 'A', 'round'), ('KG_Cancel', 'B', 'round'), ('KG_R_U', 'X', 'round'),
    ('KG_R_L', 'Y', 'round'), ('KG_L1', 'L', 'shoulder'), ('KG_L2', 'ZL', 'shoulder'),
    ('KG_R1', 'R', 'shoulder'), ('KG_R2', 'ZR', 'shoulder'), ('KG_L3', 'Left Stick Click', 'round'),
    ('KG_R3', 'Right Stick Click', 'round'), ('KG_Start', 'Plus', 'round'),
    ('KG_TP_L', 'Minus', 'round'), ('KG_TP_R', 'Minus', 'round'),
    ('KG_LS', 'Left Stick', 'round'), ('KG_RS', 'Right Stick', 'round'),
]
# The game's palette (sampled from its key guide icons): body, its lit top edge and shaded bottom,
# and the letters' tan.
BODY_TOP, BODY_BOTTOM = (58, 57, 55), (33, 33, 32)
RIM_LIGHT, RIM_DARK = (84, 82, 78), (22, 22, 21)
INK_TOP, INK_BOTTOM = (204, 172, 122), (166, 136, 92)


def read_png(path):
    d = open(path, 'rb').read()
    assert d[:8] == b'\x89PNG\r\n\x1a\n', path
    p, idat, plte, trns = 8, b'', None, None
    while p < len(d):
        n, t = struct.unpack('>I4s', d[p:p + 8])
        body = d[p + 8:p + 8 + n]
        p += 12 + n
        if t == b'IHDR':
            w, h, bd, ct, _, _, il = struct.unpack('>IIBBBBB', body)
        elif t == b'PLTE':
            plte = body
        elif t == b'tRNS':
            trns = body
        elif t == b'IDAT':
            idat += body
    assert bd == 8 and il == 0, (path, bd, il)
    ch = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[ct]
    raw = zlib.decompress(idat)
    stride = w * ch
    out = bytearray(w * h * ch)
    prev = bytearray(stride)
    for y in range(h):
        f = raw[y * (stride + 1)]
        line = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):
            a = line[i - ch] if i >= ch else 0
            b = prev[i]
            c = prev[i - ch] if i >= ch else 0
            if f == 1:
                line[i] = (line[i] + a) & 255
            elif f == 2:
                line[i] = (line[i] + b) & 255
            elif f == 3:
                line[i] = (line[i] + (a + b) // 2) & 255
            elif f == 4:
                pa, pb, pc = abs(b - c), abs(a - c), abs(a + b - 2 * c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        out[y * stride:(y + 1) * stride] = line
        prev = line
    alpha = [0.0] * (w * h)
    for i in range(w * h):
        if ct == 6:
            alpha[i] = out[i * 4 + 3] / 255
        elif ct == 4:
            alpha[i] = out[i * 2 + 1] / 255
        elif ct == 3:
            k = out[i]
            alpha[i] = (trns[k] if trns and k < len(trns) else 255) / 255
        else:
            alpha[i] = 1.0
    return w, h, alpha


def masks(w, h, alpha):
    """The button's body (the shape with its letter's holes filled) and the letter (the holes)."""
    outside = bytearray(w * h)
    stack = [i for i in range(w)] + [(h - 1) * w + i for i in range(w)] + \
            [y * w for y in range(h)] + [y * w + w - 1 for y in range(h)]
    while stack:
        i = stack.pop()
        if outside[i] or alpha[i] >= 0.5:
            continue
        outside[i] = 1
        x, y = i % w, i // w
        if x > 0: stack.append(i - 1)
        if x < w - 1: stack.append(i + 1)
        if y > 0: stack.append(i - w)
        if y < h - 1: stack.append(i + w)
    body = [0.0] * (w * h)
    for i in range(w * h):
        if outside[i]:
            body[i] = alpha[i]
            continue
        x, y = i % w, i // w
        edge = (x > 0 and outside[i - 1]) or (x < w - 1 and outside[i + 1]) or \
               (y > 0 and outside[i - w]) or (y < h - 1 and outside[i + w])
        body[i] = alpha[i] if edge else 1.0
    letter = [max(0.0, body[i] - alpha[i]) for i in range(w * h)]
    return body, letter


def fit(w, h, planes, kind):
    """The planes resampled (area average) into SIDE x SIDE where the game's own icon of that kind sits."""
    xs = [i % w for i in range(w * h) if planes[0][i] > 0.02]
    ys = [i // w for i in range(w * h) if planes[0][i] > 0.02]
    x0, x1, y0, y1 = min(xs), max(xs) + 1, min(ys), max(ys) + 1
    bw, bh = x1 - x0, y1 - y0
    # The game's round icons: 3..28 of 32; its shoulder icons: the full width, 22 of 32 high.
    box_w, box_h = (SIDE - 24, SIDE - 24) if kind == 'round' else (SIDE - 4, SIDE * 22 // 32)
    s = min(box_w / bw, box_h / bh)
    ox = (SIDE - bw * s) / 2 - x0 * s
    oy = (SIDE - bh * s) / 2 - y0 * s
    # Area average: each output pixel takes the mean of every source pixel whose centre falls in it
    # (the whole source image, so the count is right at the shape's edges too).
    tx_of = [int((x + 0.5) * s + ox) for x in range(w)]
    ty_of = [int((y + 0.5) * s + oy) for y in range(h)]
    out = []
    for plane in planes:
        acc = [0.0] * (SIDE * SIDE)
        cnt = [0] * (SIDE * SIDE)
        for y in range(h):
            ty = ty_of[y]
            if not 0 <= ty < SIDE:
                continue
            row, base = y * w, ty * SIDE
            for x in range(w):
                tx = tx_of[x]
                if 0 <= tx < SIDE:
                    acc[base + tx] += plane[row + x]
                    cnt[base + tx] += 1
        out.append([min(1.0, a / c) if c else 0.0 for a, c in zip(acc, cnt)])
    return out


def shade(body, letter):
    """Straight-alpha RGBA8: the game's charcoal with a lit top rim and shaded bottom, tan letters."""
    lerp = lambda a, b, t: tuple(a[k] + (b[k] - a[k]) * t for k in range(3))
    px = bytearray(SIDE * SIDE * 4)
    rim = 3  # 3 of 128: about the game's one pixel of bevel at 32
    ys = [i // SIDE for i in range(SIDE * SIDE) if body[i] > 0.5]
    top, bottom = min(ys), max(ys)
    for i in range(SIDE * SIDE):
        a = body[i]
        if a <= 0:
            continue
        x, y = i % SIDE, i // SIDE
        t = (y - top) / max(1, bottom - top)
        c = lerp(BODY_TOP, BODY_BOTTOM, t)
        above = body[i - rim * SIDE] if y >= rim else 0.0
        below = body[i + rim * SIDE] if y + rim < SIDE else 0.0
        lit, dark = max(0.0, a - above), max(0.0, a - below)
        c = lerp(c, RIM_LIGHT, min(1.0, lit) * 0.8)
        c = lerp(c, RIM_DARK, min(1.0, dark) * 0.7)
        ink = letter[i] / a if a > 0 else 0.0
        c = lerp(c, lerp(INK_TOP, INK_BOTTOM, t), min(1.0, ink))
        px[i * 4:i * 4 + 4] = bytes([round(c[0]), round(c[1]), round(c[2]), round(min(1.0, a) * 255)])
    return px


def write_png(path, w, h, rgba):
    raw = b''.join(b'\0' + bytes(rgba[y * w * 4:(y + 1) * w * 4]) for y in range(h))
    chunk = lambda t, d: struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
    open(path, 'wb').write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 6, 0, 0, 0)) +
                           chunk(b'IDAT', zlib.compress(raw, 9)) + chunk(b'IEND', b''))


def main():
    pack, out = sys.argv[1], sys.argv[2]
    preview = sys.argv[3] if len(sys.argv) > 3 else None
    made = {}
    blob = bytearray()
    for _, source, kind in ICONS:
        if (source, kind) not in made:
            w, h, alpha = read_png(f'{pack}/Buttons Full Solid/White/512w/{source}.png')
            body, letter = fit(w, h, masks(w, h, alpha), kind)
            made[(source, kind)] = shade(body, letter)
        blob += made[(source, kind)]
    packed = zlib.compress(bytes(blob), 9)
    with open(out, 'w') as f:
        f.write('// Generated by make_prompt_icons.py: do not edit.\n'
                '// The Switch button icons: "Switch Button Icons and Controls" by Zacksly\n'
                '// (https://zacksly.itch.io), licensed under CC BY 3.0\n'
                '// (https://creativecommons.org/licenses/by/3.0/). Modified: recoloured and reshaded to\n'
                '// match the game\'s key guide icons, resized to 128x128.\n')
        f.write(f'constexpr std::uint32_t kSwitchIconCount = {len(ICONS)};\n')
        f.write('constexpr const char* kSwitchIconNames[] = {' +
                ', '.join(f'"{n}"' for n, _, _ in ICONS) + '};\n')
        f.write(f'constexpr std::size_t kSwitchIconBytes = {len(blob)};\n')
        f.write('constexpr unsigned char kSwitchIconBlob[] = {\n')
        for i in range(0, len(packed), 24):
            f.write('    ' + ', '.join(f'0x{b:02x}' for b in packed[i:i + 24]) + ',\n')
        f.write('};\n')
    print(f'{len(ICONS)} icons, {len(blob)} bytes, {len(packed)} compressed -> {out}')
    if preview:
        # The icons over the game's backdrop at their real size (32) and at 4x, as the game draws them.
        cols = len(ICONS)
        W, H = cols * SIDE, SIDE + 40
        img = bytearray([18, 17, 16, 255] * W * H)
        for k in range(cols):
            icon = blob[k * SIDE * SIDE * 4:(k + 1) * SIDE * SIDE * 4]
            for y in range(SIDE):
                for x in range(SIDE):
                    i, o = (y * SIDE + x) * 4, (y * W + k * SIDE + x) * 4
                    a = icon[i + 3] / 255
                    for c in range(3):
                        img[o + c] = round(icon[i + c] * a + img[o + c] * (1 - a))
            for y in range(32):  # 32x32 box average, as the renderer's small copy
                for x in range(32):
                    acc = [0, 0, 0, 0]
                    for dy in range(4):
                        for dx in range(4):
                            i = ((y * 4 + dy) * SIDE + x * 4 + dx) * 4
                            a = icon[i + 3]
                            for c in range(3):
                                acc[c] += icon[i + c] * a
                            acc[3] += a
                    o = ((SIDE + 4 + y) * W + k * SIDE + 48 + x) * 4
                    a = acc[3] / (16 * 255)
                    for c in range(3):
                        col = acc[c] / acc[3] if acc[3] else 0
                        img[o + c] = round(col * a + img[o + c] * (1 - a))
        write_png(preview, W, H, img)


if __name__ == '__main__':
    main()
