#!/usr/bin/env python3
"""The "seed" of the data volume of iOS for davinci: the blocks an empty HFS Plus volume really needs, in the file
init/datavol_seed.c (run by init with boot-arg var_hfs_format=1|2) writes onto the data window of darwin through the
kernel's native UFS write path.

    tools/mkseed.py VOLUME.raw datavol.seed      make a seed from a raw volume (tools/mkdatavol.py --raw), then verify it
    tools/mkseed.py --expand datavol.seed OUT    write the seed's blocks into a file of the volume's size (for tests)
    tools/mkseed.py --verify VOLUME.raw datavol.seed
                                                 expand the seed onto an all-0xA5 "dirty" copy and fsck it
    tools/mkseed.py --selftest                   round trips; with hfsprogs and a C compiler, also a real 64 MiB volume
                                                 written by the host build of init/datavol_seed.c onto a dirty file

Options: --tmpdir DIR (where --verify puts its volume-sized dirty copy: ~12 GiB for the real volume);
environment MKSEED_NOVERIFY=1 skips the verify after making a seed (not for a seed that is going onto a phone).

Why a seed and not the whole volume: the volume is ~12 GiB but an empty one uses ~35 MiB of it, and almost all of that
is zeros. Which blocks matter:

  * every block the HFS allocation bitmap marks used: the volume header block 0, the allocation file, the extents,
    catalog and attributes B-trees, the journal info block and the journal, whatever else mkfs placed. They are
    written IN FULL, including the blocks that are all zeros: the flash holds old data (the phone's Android, earlier
    tests) and a zero that is not written is not a zero. (The allocation file is the one that shows why: an empty
    volume's bitmap is one block of ones and ~95 blocks of zeros; old bytes left in those would mark random blocks
    used. An earlier packer that kept only the non-zero blocks had exactly that fault.)
  * the volume's last block, which holds the alternate volume header (at end - 1024) whether or not the bitmap says so.

Every other block is FREE: HFS Plus never reads a free block, so it may hold anything. --verify proves it: the seed is
expanded onto a copy of the volume in which every byte is first 0xA5, and `fsck.hfsplus -fn` must say OK.

THE FILE FORMAT is the one init/datavol_seed.c reads (its header comment is the reference; all numbers little endian):

    0    8   magic "HKDVSEED"
    8    4   version, 1
    12   4   hdr_bytes: header plus extent table, a multiple of 4096 (the payload starts there)
    16   4   nextents
    20   4   block size, 4096
    24   8   volume_blocks: the volume's size in blocks; the writer requires exactly the node's size (3,129,339 on the phone)
    32   8   payload_blocks: the blocks stored after the header (the sum of the DATA extents)
    40   8   flags, 0
    48   32  sha256 of the file from byte 80 to its end
    80   ... extent table: nextents * { u64 first_block, u64 count_and_kind }, then zeros up to hdr_bytes.
             count_and_kind: the low 63 bits are the extent's block count; bit 63 set = a ZERO extent: its blocks are
             written as zeros and have no bytes in the payload; clear = a DATA extent, its blocks are next in the payload.

Extents ascend and never overlap; together they are exactly the used blocks plus the last block. Zero and data runs
alternate as the volume's bytes do. The seed is data for a person (or init's first boot) to use; this tool writes only
the files it is given and never touches a device.
"""
import argparse
import hashlib
import os
import shutil
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mkdatavol as dv                                   # noqa: E402  (the volume header/bitmap readers, constants)

BS = dv.BS
MAGIC = b'HKDVSEED'
VERSION = 1
HEAD = struct.Struct('<8sIIIIQQQ32s')                    # 8+4*4+8*3+32 = 80 bytes
FIXED = HEAD.size
EXT = struct.Struct('<QQ')
ZERO_BIT = 1 << 63
MAX_EXTENTS = 4096                                       # init/datavol_seed.c MAX_EXTENTS
MAX_HDR = 1 << 20                                        # init/datavol_seed.c: hdr_bytes no more than one chunk
assert FIXED == 80


def seed_extents(img):
    """[(start, count)] block runs to write: the bitmap's used blocks plus the last block, merged; and the total."""
    block_size, total, _attr, used = dv.volume_header(img)
    if block_size != BS:
        sys.exit(f'mkseed.py: the volume has blocks of {block_size}, not {BS}')
    runs = []
    for b in range(total):
        if used(b) or b == total - 1:
            if runs and runs[-1][0] + runs[-1][1] == b:
                runs[-1][1] += 1
            else:
                runs.append([b, 1])
    return [tuple(r) for r in runs], total


def build_seed(img):
    """The seed file's bytes for the volume in the open file IMG; also [(start, count, is_zero)] and the volume size."""
    runs, total = seed_extents(img)
    zero = bytes(BS)
    exts, payload = [], []
    for start, count in runs:
        img.seek(start * BS)
        data = img.read(count * BS)
        if len(data) != count * BS:
            sys.exit('mkseed.py: the volume file is shorter than its header says')
        for i in range(count):
            blk = data[i * BS:(i + 1) * BS]
            z = blk == zero
            if exts and exts[-1][2] == z and exts[-1][0] + exts[-1][1] == start + i:
                exts[-1][1] += 1
            else:
                exts.append([start + i, 1, z])
            if not z:
                payload.append(blk)
    if len(exts) > MAX_EXTENTS:
        sys.exit(f'mkseed.py: {len(exts)} extents, the writer takes at most {MAX_EXTENTS}')
    table = b''.join(EXT.pack(s, c | (ZERO_BIT if z else 0)) for s, c, z in exts)
    hdr_bytes = (FIXED + len(table) + BS - 1) // BS * BS
    if hdr_bytes > MAX_HDR:
        sys.exit('mkseed.py: the extent table is larger than the writer takes')
    body = table + bytes(hdr_bytes - FIXED - len(table)) + b''.join(payload)
    head = HEAD.pack(MAGIC, VERSION, hdr_bytes, len(exts), BS, total, len(payload), 0, hashlib.sha256(body).digest())
    return head + body, [tuple(e) for e in exts], total


def parse_seed(blob):
    """Check a seed as init/datavol_seed.c does and return (volume blocks, [(start, count, data or None for zeros)])."""
    if len(blob) < BS:
        sys.exit('mkseed.py: the seed is shorter than one block')
    magic, ver, hdr_bytes, n, bs, total, payload_blocks, flags, digest = HEAD.unpack_from(blob)
    if magic != MAGIC or ver != VERSION or bs != BS or flags != 0:
        sys.exit('mkseed.py: not a seed this tool knows (magic/version/block size/flags)')
    if hdr_bytes < BS or hdr_bytes % BS or hdr_bytes > MAX_HDR or n == 0 or n > MAX_EXTENTS or FIXED + n * EXT.size > hdr_bytes:
        sys.exit('mkseed.py: a bad header (header size or extent count)')
    if total == 0 or total > dv.VOLUME_BLOCKS or payload_blocks > total or len(blob) != hdr_bytes + payload_blocks * BS:
        sys.exit('mkseed.py: bad sizes (volume, payload, file)')
    if hashlib.sha256(blob[FIXED:]).digest() != digest:
        sys.exit('mkseed.py: the seed fails its sha256')
    out, prev_end, pb = [], 0, 0
    for i in range(n):
        start, raw = EXT.unpack_from(blob, FIXED + i * EXT.size)
        count, z = raw & ~ZERO_BIT, bool(raw & ZERO_BIT)
        if count == 0 or start > total or count > total - start or (i and start < prev_end):
            sys.exit('mkseed.py: an extent is empty, out of order, overlapping or beyond the volume')
        prev_end = start + count
        if z:
            out.append((start, count, None))
        else:
            out.append((start, count, blob[hdr_bytes + pb * BS:hdr_bytes + (pb + count) * BS]))
            pb += count
    if pb != payload_blocks:
        sys.exit('mkseed.py: the data extents do not add up to the payload')
    return total, out


def expand(blob, path, dirty=None):
    """Write the seed's blocks into PATH, a file of the volume's size (made if needed: a hole, or DIRTY bytes
    repeated in every byte first). Returns the volume's blocks."""
    total, exts = parse_seed(blob)
    with open(path, 'wb') as f:
        if dirty is None:
            f.truncate(total * BS)
        else:
            fill_file(f, total * BS, dirty)
        for start, count, data in exts:
            f.seek(start * BS)
            f.write(data if data is not None else bytes(count * BS))
    return total


def fill_file(f, size, byte):
    chunk = bytes([byte]) * (1 << 20)
    f.seek(0)
    left = size
    while left:
        f.write(chunk[:left])
        left -= min(left, len(chunk))


def compare(vol_path, blob):
    """Every block the seed names is the same as in the source volume (zeros included); exit if not."""
    _, exts = parse_seed(blob)
    with open(vol_path, 'rb') as a:
        for start, count, data in exts:
            a.seek(start * BS)
            if a.read(count * BS) != (data if data is not None else bytes(count * BS)):
                sys.exit(f'mkseed.py: the seed differs from the volume at blocks {start}..{start + count - 1}')


def verify(vol_path, seed_blob, tmp=None):
    """Expand the seed onto an all-0xA5 copy of the volume's size and fsck.hfsplus -fn it; compare it with the
    source. Returns (ok, fsck output, volume blocks)."""
    compare(vol_path, seed_blob)
    with tempfile.TemporaryDirectory(dir=tmp) as d:
        dirty = os.path.join(d, 'dirty.raw')
        total = expand(seed_blob, dirty, dirty=0xA5)
        ok, out = dv.fsck_ok(dirty)
        return ok, out, total


def host_writer(tmp):
    """The host build of init/datavol_seed.c (-DDATAVOL_HOST: the same code over files), or None without a compiler."""
    cc = shutil.which('cc') or shutil.which('clang') or shutil.which('gcc')
    if cc is None:
        return None
    src = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'init', 'datavol_seed.c')
    exe = os.path.join(tmp, 'datavol_seed_host')
    subprocess.run([cc, '-DDATAVOL_HOST', '-O1', '-Wall', '-Wextra', '-Werror', '-o', exe, src], check=True)
    return exe


def run_writer(exe, node, seed, *extra):
    r = subprocess.run([exe, *extra, '--node', node, seed], capture_output=True, text=True)
    return r.returncode, r.stdout + r.stderr


def selftest():
    """Round trips on made-up volumes; with mkfs.hfsplus and fsck.hfsplus present, also a real 64 MiB volume built,
    fixed, seeded and checked on a dirty copy; with a C compiler, the same seed through the host build of the writer."""
    with tempfile.TemporaryDirectory() as tmp:
        # 1. synthetic: a header, a bitmap, a few used blocks (one all zero) and the last
        blocks = 40000
        vol = os.path.join(tmp, 'syn')
        with open(vol, 'wb') as f:
            f.truncate(blocks * BS)
            vh = bytearray(512)
            vh[0:2] = b'H+'
            struct.pack_into('>I', vh, 4, dv.JOURNALED)
            struct.pack_into('>II', vh, 40, BS, blocks)
            bmb = (blocks + BS * 8 - 1) // (BS * 8)
            struct.pack_into('>II', vh, 112 + 16, 1, bmb)
            f.seek(1024)
            f.write(vh)
            bm = bytearray(bmb * BS)
            for b in (0, 1, 2, 7, 8, 9):                 # NOT the last block: the seed must add it anyway
                bm[b >> 3] |= 0x80 >> (b & 7)
            f.seek(BS)
            f.write(bm)
            f.seek(7 * BS)
            f.write(bytes(BS))                            # a used all-zero block must still be written
            f.seek(8 * BS)
            f.write(b'\x5A' * BS)
            f.seek((blocks - 1) * BS)
            f.write(b'\x77' * BS)
        with open(vol, 'rb') as img:
            blob, exts, total = build_seed(img)
        # block 0 (header), block 1 (bitmap, non-zero), block 2 (zero), 7 (zero), 8 (0x5A), 9 (zero), the last
        assert exts == [(0, 2, False), (2, 1, True), (7, 1, True), (8, 1, False), (9, 1, True), (blocks - 1, 1, False)], exts
        assert len(blob) == BS + 4 * BS, len(blob)
        out = os.path.join(tmp, 'out')
        expand(blob, out, dirty=0xA5)
        with open(out, 'rb') as o, open(vol, 'rb') as v:
            for start, count, _z in exts:
                o.seek(start * BS); v.seek(start * BS)
                assert o.read(count * BS) == v.read(count * BS)
            o.seek(5 * BS)
            assert o.read(BS) == b'\xA5' * BS            # a free block stays dirty
        compare(vol, blob)
        # damage must be refused
        flip = bytearray(blob); flip[-1] ^= 1
        for bad in (blob[:-1], blob[:FIXED - 1], b'X' + blob[1:], bytes(flip)):
            try:
                parse_seed(bad)
            except SystemExit:
                pass
            else:
                sys.exit('selftest: a damaged seed was accepted')
        msg = f'selftest: synthetic ok ({len(blob)} bytes, {len(exts)} extents)'
        # 2. real volume
        have = all(shutil.which(p) for p in ('mkfs.hfsplus', 'fsck.hfsplus'))
        if not have:
            print(msg + '; (no hfsprogs: real-volume part skipped)')
            return
        real = os.path.join(tmp, 'real')
        dv.make_volume(real, 'mkfs.hfsplus', 16384, 'Data')      # 64 MiB; checks fsck itself
        with open(real, 'rb') as img:
            blob, exts, total = build_seed(img)
        seed = os.path.join(tmp, 'real.seed')
        with open(seed, 'wb') as f:
            f.write(blob)
        ok, text, _ = verify(real, blob, tmp=tmp)
        assert ok, text
        msg += f'; real 64 MiB volume: seed {len(blob)} bytes, {len(exts)} extents, fsck OK on a dirty copy'
        # 3. the writer itself (host build) onto a dirty "node" of the volume's size
        exe = host_writer(tmp)
        if exe is None:
            print(msg + '; (no C compiler: the writer part skipped)')
            return
        node = os.path.join(tmp, 'node')
        with open(node, 'wb') as f:
            fill_file(f, total * BS, 0xA5)
        rc, o = run_writer(exe, node, seed)
        assert rc == 0 and 'datavol: OK' in o, o
        ok, text = dv.fsck_ok(node)
        assert ok, text
        rc, o = run_writer(exe, node, seed)                    # a volume is there: left alone
        assert rc == 3, o
        with open(node, 'r+b') as f:                           # replace over a volume someone has changed
            f.seek(exts[-1][0] * BS); f.write(b'\x33' * BS)
        rc, o = run_writer(exe, node, seed, '--replace')
        assert rc == 0, o
        ok, text = dv.fsck_ok(node)
        assert ok, text
        bad = os.path.join(tmp, 'bad.seed')                    # damage: refused before anything is written
        with open(bad, 'wb') as f:
            f.write(bytes(flip_last(blob)))
        with open(node, 'r+b') as f:
            fill_file(f, total * BS, 0xA5)
        rc, o = run_writer(exe, node, bad)
        assert rc == 1, o
        with open(node, 'rb') as f:
            assert f.read(BS) == b'\xA5' * BS, 'a damaged seed wrote something'
        small = os.path.join(tmp, 'small')                     # a node of another size than the seed's volume: refused
        with open(small, 'wb') as f:
            f.truncate((total + 1) * BS)
        rc, o = run_writer(exe, small, seed)
        assert rc == 1, o
        msg += '; the host writer: written onto a 0xA5 node, fsck OK, left alone, replaced, damage and a wrong size refused'
        print(msg)


def flip_last(blob):
    b = bytearray(blob)
    b[-1] ^= 1
    return b


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[1])
    ap.add_argument('a', nargs='?')
    ap.add_argument('b', nargs='?')
    ap.add_argument('--expand', action='store_true', help='A=seed, B=output file of the volume size')
    ap.add_argument('--verify', action='store_true', help='A=volume, B=seed: fsck an expansion on a 0xA5 copy')
    ap.add_argument('--tmpdir', help='where --verify puts its volume-sized dirty copy (needs ~12 GiB for the real one)')
    ap.add_argument('--selftest', action='store_true')
    args = ap.parse_args()
    if args.selftest:
        selftest()
        return
    if not args.a or not args.b:
        ap.error('two file names needed (or --selftest)')
    if args.expand:
        with open(args.a, 'rb') as f:
            n = expand(f.read(), args.b)
        print(f'{args.b}: {n} blocks, the seed\'s blocks written, the rest a hole')
        return
    if args.verify:
        with open(args.b, 'rb') as f:
            ok, text, total = verify(args.a, f.read(), tmp=args.tmpdir)
        print(text)
        print(f'verify: {"OK" if ok else "FAILED"} (seed expanded onto an all-0xA5 copy of {total} blocks)')
        sys.exit(0 if ok else 1)
    with open(args.a, 'rb') as img:
        blob, exts, total = build_seed(img)
    n = sum(c for _, c, _z in exts)
    nz = sum(c for _, c, z in exts if z)
    with open(args.b, 'wb') as f:
        f.write(blob)
    print(f'{args.b}: {len(blob)} bytes; {len(exts)} extents, {n} blocks ({nz} of them zeros, stored as such) of {total} '
          f'({total * BS >> 20} MiB); belongs at absolute LBA {dv.WINDOW_FIRST_LBA}')
    if total != dv.VOLUME_BLOCKS:
        print(f'mkseed.py: NOTE: {total} blocks is not the phone\'s data node ({dv.VOLUME_BLOCKS}): its writer will refuse it')
    if os.environ.get('MKSEED_NOVERIFY'):
        print('MKSEED_NOVERIFY: not verified')
        return
    ok, text, _ = verify(args.a, blob, tmp=args.tmpdir)
    if not ok:
        os.unlink(args.b)
        sys.exit('mkseed.py: the seed FAILED the dirty-copy fsck, removed:\n' + text)
    print('verified: fsck.hfsplus -fn says OK on the seed expanded onto an all-0xA5 copy')


if __name__ == '__main__':
    main()
