#!/usr/bin/env python3
"""Rewrites 8-bit RGBA PNG files with deflate compression and per-row filters: the same pixels, fewer bytes.

The render graph examples write their screenshots with stored (uncompressed) deflate blocks: a PNG encoder needs no zlib
then. The references stored in the repository (examples/render_graph/references) are recompressed with this script.

    python tools/compress_png.py <file.png> [<file.png> ...]

Only the Python standard library is used. Each row takes the filter (none, sub, up, average, Paeth) whose output has the
smallest sum of absolute values, as libpng does by default; the result is decoded again and compared with the input before
the file is replaced.
"""

import struct
import sys
import zlib


def read_png(path):
    """Returns (width, height, rows) of an 8-bit RGBA PNG; rows are bytearrays of width * 4 bytes."""
    data = open(path, 'rb').read()
    if data[:8] != b'\x89PNG\r\n\x1a\n':
        raise ValueError(f'{path}: not a PNG file')
    position = 8
    compressed = b''
    width = height = 0
    while position < len(data):
        length = struct.unpack('>I', data[position:position + 4])[0]
        kind = data[position + 4:position + 8]
        chunk = data[position + 8:position + 8 + length]
        position += 12 + length
        if kind == b'IHDR':
            width, height, depth, color, _, _, interlace = struct.unpack('>IIBBBBB', chunk)
            if depth != 8 or color != 6 or interlace != 0:
                raise ValueError(f'{path}: only 8-bit RGBA PNG files without interlacing are handled')
        elif kind == b'IDAT':
            compressed += chunk
    raw = zlib.decompress(compressed)
    stride = width * 4
    rows = []
    previous = bytearray(stride)
    offset = 0
    for _ in range(height):
        kind = raw[offset]
        line = bytearray(raw[offset + 1:offset + 1 + stride])
        offset += 1 + stride
        for index in range(stride):
            left = line[index - 4] if index >= 4 else 0
            above = previous[index]
            corner = previous[index - 4] if index >= 4 else 0
            if kind == 1:
                line[index] = (line[index] + left) & 255
            elif kind == 2:
                line[index] = (line[index] + above) & 255
            elif kind == 3:
                line[index] = (line[index] + (left + above) // 2) & 255
            elif kind == 4:
                line[index] = (line[index] + paeth(left, above, corner)) & 255
        rows.append(line)
        previous = line
    return width, height, rows


def paeth(left, above, corner):
    estimate = left + above - corner
    to_left, to_above, to_corner = abs(estimate - left), abs(estimate - above), abs(estimate - corner)
    if to_left <= to_above and to_left <= to_corner:
        return left
    return above if to_above <= to_corner else corner


def filtered(line, previous, kind):
    out = bytearray(len(line))
    for index in range(len(line)):
        left = line[index - 4] if index >= 4 else 0
        above = previous[index]
        corner = previous[index - 4] if index >= 4 else 0
        predictor = (0, left, above, (left + above) // 2, paeth(left, above, corner))[kind]
        out[index] = (line[index] - predictor) & 255
    return out


def write_png(path, width, height, rows):
    stream = bytearray()
    previous = bytearray(width * 4)
    for line in rows:
        candidates = [filtered(line, previous, kind) for kind in range(5)]
        costs = [sum(value if value < 128 else 256 - value for value in candidate) for candidate in candidates]
        best = costs.index(min(costs))
        stream.append(best)
        stream += candidates[best]
        previous = line

    def chunk(kind, payload):
        return struct.pack('>I', len(payload)) + kind + payload + struct.pack('>I', zlib.crc32(kind + payload) & 0xFFFFFFFF)

    header = struct.pack('>IIBBBBB', width, height, 8, 6, 0, 0, 0)
    content = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', header) + chunk(b'IDAT', zlib.compress(bytes(stream), 9)) + chunk(b'IEND', b'')
    open(path, 'wb').write(content)


def main(paths):
    for path in paths:
        before = open(path, 'rb').read()
        width, height, rows = read_png(path)
        write_png(path, width, height, rows)
        if read_png(path)[2] != rows:
            open(path, 'wb').write(before)
            raise RuntimeError(f'{path}: the recompressed pixels differ (file left as it was)')
        after = len(open(path, 'rb').read())
        print(f'{path}: {len(before)} -> {after} bytes')


if __name__ == '__main__':
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(2)
    main(sys.argv[1:])
