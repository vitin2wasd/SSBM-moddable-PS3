#!/usr/bin/env python3
"""Make a texture patch file for the PS3 mod loader from DTW-style PNG files.

Usage:
    python3 ps3/tools/texpatch.py <mod folder>

Each PNG named <archive>_0x<file offset>_<GX type>.png (for example
MnSlChr.usd_0x316A40_9.png) is converted to GX tile data and a RGB5A3
palette. The writes go in <mod folder>/<archive>.patch. The port loader
applies the patch when it loads <archive>. Type 9 (C8, 256 colors) and
type 8 (C4, 16 colors) are supported. Only the Python standard library
is needed.
"""

import collections
import os
import re
import struct
import sys
import zlib

NAME_RE = re.compile(r'^(?P<archive>.+)_0x(?P<offset>[0-9A-Fa-f]+)_(?P<fmt>\d+)\.png$')


def read_png(path):
    with open(path, 'rb') as f:
        data = f.read()
    if data[:8] != b'\x89PNG\r\n\x1a\n':
        raise ValueError('not a PNG file')
    at = 8
    ihdr = None
    palette = b''
    trns = b''
    idat = bytearray()
    while at + 8 <= len(data):
        length, kind = struct.unpack_from('>I4s', data, at)
        chunk = data[at + 8:at + 8 + length]
        at += 12 + length
        if kind == b'IHDR':
            ihdr = struct.unpack('>IIBBBBB', chunk)
        elif kind == b'PLTE':
            palette = chunk
        elif kind == b'tRNS':
            trns = chunk
        elif kind == b'IDAT':
            idat.extend(chunk)
        elif kind == b'IEND':
            break
    if ihdr is None:
        raise ValueError('PNG has no IHDR')
    width, height, depth, ctype, _comp, _filter, interlace = ihdr
    if interlace != 0:
        raise ValueError('interlaced PNG is not supported')
    channels = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[ctype]
    raw = zlib.decompress(bytes(idat))
    bits = channels * depth
    stride = (width * bits + 7) // 8
    bpp = max(1, (bits + 7) // 8)
    if len(raw) < (stride + 1) * height:
        raise ValueError('PNG image data is short')
    rows = []
    prev = bytearray(stride)
    pos = 0
    for _y in range(height):
        ftype = raw[pos]
        cur = bytearray(raw[pos + 1:pos + 1 + stride])
        pos += stride + 1
        if ftype == 1:
            for i in range(bpp, stride):
                cur[i] = (cur[i] + cur[i - bpp]) & 255
        elif ftype == 2:
            for i in range(stride):
                cur[i] = (cur[i] + prev[i]) & 255
        elif ftype == 3:
            for i in range(stride):
                left = cur[i - bpp] if i >= bpp else 0
                cur[i] = (cur[i] + ((left + prev[i]) >> 1)) & 255
        elif ftype == 4:
            for i in range(stride):
                a = cur[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                pred = a if pa <= pb and pa <= pc else (b if pb <= pc else c)
                cur[i] = (cur[i] + pred) & 255
        elif ftype != 0:
            raise ValueError('bad PNG filter')
        rows.append(cur)
        prev = cur

    pixels = []
    indices = None
    pal = None
    if ctype == 3:
        pal = []
        for i in range(len(palette) // 3):
            a = trns[i] if i < len(trns) else 255
            pal.append((palette[i * 3], palette[i * 3 + 1], palette[i * 3 + 2], a))
        indices = []
        for row in rows:
            if depth == 8:
                indices.extend(row[:width])
            else:
                per_byte = 8 // depth
                mask = (1 << depth) - 1
                for x in range(width):
                    byte = row[x // per_byte]
                    shift = 8 - depth * ((x % per_byte) + 1)
                    indices.append((byte >> shift) & mask)
        pixels = [pal[i] if i < len(pal) else (0, 0, 0, 0) for i in indices]
    elif ctype in (0, 4):
        for row in rows:
            for x in range(width):
                if depth == 8:
                    g = row[x * channels]
                    a = row[x * channels + 1] if channels == 2 else 255
                elif depth == 16:
                    g = row[x * channels * 2]
                    a = row[x * channels * 2 + 2] if channels == 2 else 255
                else:
                    raise ValueError('unsupported gray depth')
                pixels.append((g, g, g, a))
    elif ctype in (2, 6):
        if depth != 8:
            raise ValueError('unsupported RGB depth')
        for row in rows:
            for x in range(width):
                off = x * channels
                if channels == 3:
                    pixels.append((row[off], row[off + 1], row[off + 2], 255))
                else:
                    pixels.append((row[off], row[off + 1], row[off + 2], row[off + 3]))
    else:
        raise ValueError('unsupported PNG color type')
    return width, height, pixels, indices, pal


def clamp8(v):
    return 0 if v < 0 else (255 if v > 255 else int(round(v)))


def encode_rgb5a3(color):
    r, g, b, a = color
    if a >= 224:
        return 0x8000 | ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3)
    return ((a >> 5) << 12) | ((r >> 4) << 8) | ((g >> 4) << 4) | (b >> 4)


def decode_rgb5a3(value):
    if value & 0x8000:
        return (((value >> 10) & 31) * 8, ((value >> 5) & 31) * 8, (value & 31) * 8, 255)
    return (((value >> 8) & 15) * 17, ((value >> 4) & 15) * 17, (value & 15) * 17,
            ((value >> 12) & 7) * 32)


def color_distance(a, b):
    return ((a[0] - b[0]) ** 2 + (a[1] - b[1]) ** 2 + (a[2] - b[2]) ** 2 +
            3 * (a[3] - b[3]) ** 2)


def quantize(pixels, limit):
    counts = collections.Counter(pixels)
    if len(counts) <= limit:
        palette = list(counts)
    else:
        boxes = [list(counts.items())]
        while len(boxes) < limit:
            best_index = -1
            best_score = -1
            best_channel = 0
            for index, box in enumerate(boxes):
                if len(box) <= 1:
                    continue
                ranges = []
                for c in range(4):
                    vals = [p[0][c] for p in box]
                    ranges.append(max(vals) - min(vals))
                channel = max(range(4), key=lambda c: ranges[c])
                total = sum(count for _, count in box)
                score = ranges[channel] * total
                if score > best_score:
                    best_index = index
                    best_score = score
                    best_channel = channel
            if best_index < 0:
                break
            box = boxes.pop(best_index)
            box.sort(key=lambda item: item[0][best_channel])
            total = sum(count for _, count in box)
            half = total / 2
            acc = 0
            split = 1
            for i, (_color, count) in enumerate(box):
                acc += count
                if acc >= half:
                    split = i + 1
                    break
            split = max(1, min(len(box) - 1, split))
            boxes.append(box[:split])
            boxes.append(box[split:])
        palette = []
        for box in boxes:
            total = sum(count for _, count in box)
            palette.append(tuple(clamp8(sum(color[ch] * n for color, n in box) / total) for ch in range(4)))
    if len(palette) < limit:
        palette += [(0, 0, 0, 0)] * (limit - len(palette))
    encoded = [encode_rgb5a3(c) for c in palette[:limit]]
    decoded = [decode_rgb5a3(v) for v in encoded]
    lookup = {}
    for color in counts:
        lookup[color] = min(range(limit), key=lambda i: color_distance(color, decoded[i]))
    indices = [lookup[p] for p in pixels]
    return indices, encoded


def encode_image(indices, width, height, fmt):
    out = bytearray()
    if fmt == 9:
        bw, bh = 8, 4
        for by in range(0, height, bh):
            for bx in range(0, width, bw):
                for y in range(by, by + bh):
                    for x in range(bx, bx + bw):
                        out.append(indices[y * width + x] if y < height and x < width else 0)
    elif fmt == 8:
        bw, bh = 8, 8
        for by in range(0, height, bh):
            for bx in range(0, width, bw):
                for y in range(by, by + bh):
                    for x in range(bx, bx + bw, 2):
                        hi = indices[y * width + x] if y < height and x < width else 0
                        lo = indices[y * width + x + 1] if y < height and x + 1 < width else 0
                        out.append(((hi & 15) << 4) | (lo & 15))
    else:
        raise ValueError('unsupported texture type')
    return bytes(out)


def convert_png(path):
    name_map = NAME_RE.match(os.path.basename(path))
    if not name_map:
        return None
    archive = name_map.group('archive')
    offset = int(name_map.group('offset'), 16)
    fmt = int(name_map.group('fmt'))
    if fmt not in (8, 9):
        return None
    limit = 256 if fmt == 9 else 16
    palette_len = 0x200 if fmt == 9 else 0x20
    width, height, pixels, indices, pal = read_png(path)
    if indices is not None and pal is not None and len(pal) <= limit:
        encoded_palette = [encode_rgb5a3(c) for c in pal] + [0] * (limit - len(pal))
        out_indices = indices
    else:
        out_indices, encoded_palette = quantize(pixels, limit)
    image = encode_image(out_indices, width, height, fmt)
    palette = b''.join(struct.pack('>H', v) for v in encoded_palette)
    if len(palette) != palette_len:
        raise ValueError('palette length mismatch')
    return archive, offset, image, palette, (width, height)


def make_patch(folder):
    groups = collections.defaultdict(list)
    for root, _dirs, files in os.walk(folder):
        for name in sorted(files):
            if not name.lower().endswith('.png'):
                continue
            path = os.path.join(root, name)
            try:
                result = convert_png(path)
            except Exception as err:
                print('skip %s: %s' % (name, err))
                continue
            if result is None:
                continue
            archive, offset, image, palette, dims = result
            groups[archive].append((offset, image, palette, dims, name))
            print('%s -> %s @ 0x%X (%dx%d, %d+%d bytes)' %
                  (name, archive, offset, dims[0], dims[1], len(image), len(palette)))
    for archive, entries in groups.items():
        patch = bytearray(b'MTP2' + struct.pack('>I', len(entries)))
        for offset, image, palette, _dims, _name in entries:
            patch += b'\x01' + struct.pack('>III', offset, len(image), 0) + image
            patch += struct.pack('>I', len(palette)) + palette
        out = os.path.join(folder, archive + '.patch')
        with open(out, 'wb') as f:
            f.write(patch)
        print('wrote %s (%d bytes, %d texture(s))' % (out, len(patch), len(entries)))


def main(argv):
    if len(argv) != 2:
        print(__doc__)
        return 2
    make_patch(argv[1])
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
