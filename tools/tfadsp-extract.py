#!/usr/bin/env python3
"""tfadsp-extract.py SPEAKER.acdb OUT: what Android sends the audio DSP for the Mi 9T's speaker protection (drivers/board/tfadsp.h).

SPEAKER.acdb is the phone's own /vendor/etc/acdbdata/Forte/Forte_Speaker_cal.acdb; OUT goes into firmware/davinci/fw/tfadsp.bin
(NXP's and Xiaomi's tuning: never published). OUT is the two AFE topologies (788 bytes: a count, then 98 words each, built here:
one module each), then the 17 parameters of module 0x1000B911 for the speaker, each behind its 12-byte header (2308 bytes).
"""
import struct
import sys

SPEAKER, RATE, RX, TX = 10011, 48000, 0x1000B911, 0x1000B912
TOPOLOGIES = ((0x1000B910, RX), (0x1000B909, TX))
PARAMS = [0x1000B920] + list(range(0x1000B930, 0x1000B940))     # B93F (Re at 25 C) last: it makes the module "configured"


def chunk(data, tag):
    at = data.index(tag)
    size, = struct.unpack_from("<I", data, at + 8)
    return data[at + 12:at + 12 + size]


def words(data, at, count):
    return struct.unpack_from(f"<{count}I", data, at)


def calibration(data):
    lut, ids, places, pool = (chunk(data, t) for t in (b"AFEILUT0", b"AFEICDFT", b"AFEICDOT", b"DATAPOOL"))
    rows = [words(lut, 4 + 16 * i, 4) for i in range(words(lut, 0, 1)[0])]
    (id_at, place_at), = [r[2:] for r in rows if r[:2] == (SPEAKER, RATE)]
    count, = words(ids, id_at, 1)
    if words(places, place_at, 1)[0] != count:
        sys.exit("the parameters' ids and places do not match")
    out, seen = b"", []
    for i in range(count):
        module, _, param = words(ids, id_at + 4 + 12 * i, 3)
        at, = words(places, place_at + 4 + 4 * i, 1)
        size, = words(pool, at, 1)
        if module != RX or size % 4 or at + 4 + size > len(pool):
            sys.exit(f"parameter {i}: module {module:#x}, {size} bytes at {at:#x}: not what was expected")
        seen.append(param)
        out += struct.pack("<IIHH", module, param, size, 0) + pool[at + 4:at + 4 + size]
    if seen != PARAMS:
        sys.exit(f"the parameters are not the 17 expected: {[hex(p) for p in seen]}")
    return out


def main():
    with open(sys.argv[1], "rb") as f:
        cal = calibration(f.read())
    top = struct.pack("<I", 2) + b"".join(struct.pack("<98I", t, 1, m, *[0] * 95) for t, m in TOPOLOGIES)
    if (len(top), len(cal)) != (788, 2308):
        sys.exit(f"{len(top)} + {len(cal)} bytes, not 788 + 2308 (tfadsp.h)")
    with open(sys.argv[2], "wb") as f:
        f.write(top + cal)


if __name__ == "__main__":
    main()
