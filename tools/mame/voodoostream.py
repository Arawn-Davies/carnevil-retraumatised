"""Reader for voodoo-stream.bin (docs/analysis/frame-capture.md, "The stream file").

Standard library only. `records(path)` yields one tuple per record, in file order:
    ("cpu", time_ps, addr, mask, value, pc)
    ("pci", time_ps, reg, mask, value)
    ("dma", time_ps, head, flags, [(count, src, dst, next, data), ...])
    ("done", time_ps, head, words, mismatched, first_ps)
    ("late", time_ps, addr, mask, value)
    ("frame", time_ps, number, width, height)
    ("end", time_ps, chains, done, open)
    ("fix", time_ps, head, [(index, addr, value, mask), ...])
`header(path)` returns (version, entry_ps).
"""
import struct

MAGIC = b"CVSTREAM"
VERSION = 2
HEADER = struct.Struct("<8sIIQQ")          # magic, version, header length, entry ps, reserved
COMMON = struct.Struct("<IIQ")             # type, record length, time ps
WORDS4 = struct.Struct("<IIII")
DONE = struct.Struct("<IIIIQ")
DMA_HEAD = struct.Struct("<IIII")          # head, records, flags, reserved
DMA_REC = struct.Struct("<IIII")           # count, source, destination, next

T_CPU, T_PCI, T_DMA, T_DONE, T_LATE, T_FRAME, T_END, T_FIX = 1, 2, 3, 4, 5, 6, 7, 8


def header(path):
    with open(path, "rb") as f:
        magic, version, hlen, entry_ps, _ = HEADER.unpack(f.read(HEADER.size))
    if magic != MAGIC or version != VERSION or hlen != HEADER.size:
        raise ValueError(f"{path}: not a version {VERSION} Voodoo stream")
    return version, entry_ps


def records(path, chunk=1 << 24):
    """Every record of the file, in order (see the module docstring)."""
    header(path)
    with open(path, "rb") as f:
        f.seek(HEADER.size)
        buf, pos = b"", 0
        while True:
            if len(buf) - pos < COMMON.size:
                more = f.read(chunk)
                if not more:
                    if len(buf) != pos:
                        raise ValueError(f"{path}: {len(buf) - pos} trailing bytes")
                    return
                buf, pos = buf[pos:] + more, 0
                continue
            kind, length, ps = COMMON.unpack_from(buf, pos)
            if length < COMMON.size:
                raise ValueError(f"{path}: record of length {length}")
            while len(buf) - pos < length:
                more = f.read(max(chunk, length))
                if not more:
                    raise ValueError(f"{path}: truncated record of type {kind}")
                buf, pos = buf[pos:] + more, 0
            body = pos + COMMON.size
            if kind in (T_CPU, T_PCI, T_LATE, T_FRAME, T_END):
                a, b, c, d = WORDS4.unpack_from(buf, body)
                if kind == T_CPU:
                    yield ("cpu", ps, a, b, c, d)
                elif kind == T_PCI:
                    yield ("pci", ps, a, b, c)
                elif kind == T_LATE:
                    yield ("late", ps, a, b, c)
                elif kind == T_FRAME:
                    yield ("frame", ps, a, b, c)
                else:
                    yield ("end", ps, a, b, c)
            elif kind == T_DONE:
                head, words, bad, _, first = DONE.unpack_from(buf, body)
                yield ("done", ps, head, words, bad, first)
            elif kind == T_DMA:
                head, n, flags, _ = DMA_HEAD.unpack_from(buf, body)
                at, recs = body + DMA_HEAD.size, []
                for _ in range(n):
                    count, src, dst, nxt = DMA_REC.unpack_from(buf, at)
                    padded = (count + 3) & ~3
                    recs.append((count, src, dst, nxt, buf[at + 16:at + 16 + padded]))
                    at += 16 + padded
                if at != pos + length:
                    raise ValueError(f"{path}: DMA record length {length} does not match")
                yield ("dma", ps, head, flags, recs)
            elif kind == T_FIX:
                head, n, _, _ = WORDS4.unpack_from(buf, body)
                if length != COMMON.size + WORDS4.size * (n + 1):
                    raise ValueError(f"{path}: fix record length {length} does not match")
                yield ("fix", ps, head, [WORDS4.unpack_from(buf, body + 16 * (i + 1))
                                         for i in range(n)])
            # other types: skipped by their length (a later version's additions)
            pos += length
