#!/usr/bin/env python3
"""The data volume of iOS for davinci: an empty, journaled HFS Plus volume sized to the data window of the partition
darwin, as an Android sparse image that writes that window and nothing else (or as a raw image and its exact offset).

    tools/mkdatavol.py OUT.simg                    sparse image of the whole of darwin (see below), for fastboot
    tools/mkdatavol.py --raw OUT.img               the volume alone, a plain file; prints where it goes
    tools/mkdatavol.py --selftest                  no mkfs needed: tests the writer of the sparse image and its bounds

options   --mkfs PROGRAM     mkfs.hfsplus (hfsprogs) if not the one in $PATH
          --whole-window     the volume takes the whole window; by default it stops before the 64 MiB scratch area
          --name NAME        volume name (default Data)

The numbers (hakios-davinci/board.dts, drivers/board/ufs.c, Documentation/ufs-native.md), all in blocks of 4096 bytes:

    darwin          GPT entry 33 of LUN 0, absolute LBA 9013248..15304698      6,291,451 blocks (24 GiB)
    system volume   darwin blocks 0..2042367 and what follows to 2097151       never written by this tool
    var_store       darwin block 2091520 and 2097152..3145727                  never written by this tool
    DATA WINDOW     darwin blocks 3145728..6291450 = absolute 12158976..15304698   3,145,723 blocks (~12 GiB)
    scratch         the last 16384 blocks of the window, absolute 15288315..15304698 (64 MiB): ufshc's write tests

The volume (default) is the window less the scratch area: 3,129,339 blocks, so that a volume in use and the scratch
writer (ufs_scratch_test, only with ufs_native_write=1) can never be at the same blocks. --whole-window gives the volume
the scratch area too: for a phone that no longer runs those tests.

Two ways to put it on the phone, and why the sparse one is the default:

  1. SPARSE (default): OUT.simg is a sparse image of the whole of darwin whose first 3145728 blocks are DONT_CARE (the
     bootloader skips them: the system volume, the cryptexes and var_store's slots are left exactly as they are), then
     the volume, then DONT_CARE for every block the new volume does not use (free space need not be zeros: HFS Plus
     never reads it) and, with the default size, for the scratch area. `fastboot flash darwin OUT.simg` therefore writes
     the volume's metadata blocks and nothing else: a few hundred KiB over USB. Flashing it again empties the volume.
     It is checked before it is written: the tool decodes its own chunk list and refuses to write a file in which any
     block that is not the volume's is written (and the volume must lie inside the window).
     Not run by this tool and never by the build: flashing the partition is for a person, with the phone in fastboot.
  2. RAW (--raw): OUT.img is the volume alone, a sparse file of 3,129,339 (or 3,145,723) blocks. It belongs at darwin
     block 3145728 = byte 12884901888 of darwin = absolute LBA 12158976 of LUN 0 (byte 49803165696 of the LUN,
     12158976 * 4096; the tool prints both). Only for a host that can write at that offset to the right partition (dd
     with seek= on the darwin partition's device: conv=notrunc oflag=seek_bytes). Prefer 1.

The volume is made by mkfs.hfsplus of hfsprogs (the port of Apple's newfs_hfs; Debian/Ubuntu `hfsprogs`, Arch AUR
`hfsprogs`), which is not part of this repository and was not on the machine this file was written on (so only the
--selftest and the sparse writer, not the mkfs call, have run). The flags, each needed:

    -s          case sensitive (HFSX): iOS's own data volume is
    -J          journaled (the kernel's hfs replays the journal at mount: a reset in the middle of a write is safe)
    -b 4096     allocation blocks of 4096 bytes: the window's blocks, so that block numbers need no translation
    -U 0 -G 0   the root directory belongs to root:wheel
    -M 755      and is mode 755: iOS takes a data volume whose root is anything else for one to migrate and hangs at
                the progress bar (the same finding as the munch port's)
    -v NAME     volume name

After mkfs the tool sets the one flag the Linux mkfs leaves out (kHFSHasFolderCountMask on the root folder's catalog
record), checks the root folder is uid 0, gid 0, mode 040755, and runs `fsck.hfsplus -fn` (never -y), refusing to go on
unless that says OK. tools/mkseed.py turns the --raw volume into the compact seed the kernel writes at first boot.

The tool reads the volume's header and allocation bitmap back and refuses a volume that is not HFS Plus/HFSX, not
4096-byte blocks, not the size asked for, or not journaled (the header's journaled attribute, bit 13).
"""
import argparse
import os
import struct
import subprocess
import sys
import tempfile

BS = 4096
DARWIN_FIRST_LBA = 9013248                  # board.dts storage { first-lba }
DARWIN_LAST_LBA = 15304698                  # board.dts storage { last-lba }
DARWIN_BLOCKS = DARWIN_LAST_LBA - DARWIN_FIRST_LBA + 1          # 6291451
WINDOW_FIRST = 3145728                      # darwin block where the data window begins (var_store ends at 3145727)
WINDOW_BLOCKS = DARWIN_BLOCKS - WINDOW_FIRST                    # 3145723
SCRATCH_BLOCKS = 16384                      # 64 MiB: the last blocks of the window, ufshc's scratch writer
VOLUME_BLOCKS = WINDOW_BLOCKS - SCRATCH_BLOCKS                  # 3129339
WINDOW_FIRST_LBA = DARWIN_FIRST_LBA + WINDOW_FIRST              # 12158976
JOURNALED = 1 << 13                         # kHFSVolumeJournaledBit

# Android sparse image (system/core/libsparse/sparse_format.h)
SPARSE_MAGIC = 0xED26FF3A
RAW, FILL, DONT_CARE, CRC32 = 0xCAC1, 0xCAC2, 0xCAC3, 0xCAC4

assert DARWIN_BLOCKS == 6291451 and WINDOW_BLOCKS == 3145723 and WINDOW_FIRST_LBA == 12158976
assert DARWIN_FIRST_LBA + WINDOW_FIRST + WINDOW_BLOCKS - 1 == DARWIN_LAST_LBA


def chunk_header(kind, blocks, payload):
    return struct.pack('<HHII', kind, 0, blocks, 12 + payload)


def volume_header(img):
    """(allocation block size, total blocks, attributes, bitmap function) of the volume in the open file IMG."""
    img.seek(1024)
    vh = img.read(512)
    sig, = struct.unpack('>H', vh[0:2])
    if sig not in (0x482B, 0x4858):                     # 'H+', 'HX'
        sys.exit('mkdatavol.py: what mkfs made has no HFS Plus volume header')
    attributes, = struct.unpack('>I', vh[4:8])
    block_size, total = struct.unpack('>II', vh[40:48])
    fork = vh[112:192]                                  # allocationFile: HFSPlusForkData (size, clump, count, 8 extents)
    extents = [struct.unpack('>II', fork[16 + 8 * i:24 + 8 * i]) for i in range(8)]
    bitmap = bytearray()
    for start, count in extents:
        if count:
            img.seek(start * block_size)
            bitmap += img.read(count * block_size)
    if len(bitmap) * 8 < total:
        sys.exit('mkdatavol.py: the allocation file is in more pieces than the header says')
    return block_size, total, attributes, (lambda b: bool(bitmap[b >> 3] & (0x80 >> (b & 7))))


def build_chunks(img, volume_blocks):
    """The sparse image's chunks for the whole of darwin, and the first/last darwin block each written run covers.
    IMG is the volume, a file of VOLUME_BLOCKS blocks. Blocks the volume does not use are not written."""
    block_size, total, attributes, used = volume_header(img)
    if block_size != BS:
        sys.exit(f'mkdatavol.py: the volume has blocks of {block_size}, not {BS}')
    if total != volume_blocks:
        sys.exit(f'mkdatavol.py: the volume has {total} blocks, the window has room for {volume_blocks}')
    if not attributes & JOURNALED:
        sys.exit('mkdatavol.py: the volume is not journaled (mkfs.hfsplus needs -J)')
    runs = []                                           # [used?, first, count] over the volume's blocks
    for b in range(total):
        u = used(b)
        if runs and runs[-1][0] == u and runs[-1][1] + runs[-1][2] == b:
            runs[-1][2] += 1
        else:
            runs.append([u, b, 1])
    chunks = [chunk_header(DONT_CARE, WINDOW_FIRST, 0)]
    written = 0
    for u, first, count in runs:
        if not u:
            chunks.append(chunk_header(DONT_CARE, count, 0))
            continue
        img.seek(first * BS)
        data = img.read(count * BS)
        at = 0
        while at < count:                               # zeros go as FILL (free to send), the rest as RAW
            zero = data[at * BS:(at + 1) * BS] == bytes(BS)
            end = at
            while end < count and (data[end * BS:(end + 1) * BS] == bytes(BS)) == zero:
                end += 1
            if zero:
                chunks.append(chunk_header(FILL, end - at, 4) + bytes(4))
            else:
                chunks.append(chunk_header(RAW, end - at, (end - at) * BS) + data[at * BS:end * BS])
            written += end - at
            at = end
    tail = DARWIN_BLOCKS - WINDOW_FIRST - total         # the scratch area (or nothing): left as it is
    if tail:
        chunks.append(chunk_header(DONT_CARE, tail, 0))
    return chunks, written


def decode(path):
    """The sparse image's chunk list as (kind, first block, blocks) and its total blocks; any malformation is fatal."""
    with open(path, 'rb') as f:
        magic, major, minor, fhs, chs, bs, total, count, _ = struct.unpack('<IHHHHIIII', f.read(28))
        if magic != SPARSE_MAGIC or major != 1 or fhs != 28 or chs != 12 or bs != BS:
            sys.exit('mkdatavol.py: the sparse image header is wrong')
        at, out = 0, []
        for _ in range(count):
            kind, _, blocks, size = struct.unpack('<HHII', f.read(12))
            payload = size - 12
            if kind == RAW and payload != blocks * BS or kind == FILL and payload != 4 or kind == DONT_CARE and payload:
                sys.exit('mkdatavol.py: a chunk of the sparse image has the wrong size')
            f.seek(payload, 1)
            out.append((kind, at, blocks))
            at += blocks
        if at != total or f.read(1):
            sys.exit('mkdatavol.py: the sparse image does not add up')
    return out, total


def check_bounds(path, volume_blocks):
    """The safety check: decode PATH and fail unless it is for darwin whole and every written block (RAW or FILL) is
    inside the volume, which is inside the data window. Returns the number of blocks written."""
    chunks, total = decode(path)
    if total != DARWIN_BLOCKS:
        sys.exit(f'mkdatavol.py: the image is for {total} blocks, darwin has {DARWIN_BLOCKS}')
    first_ok, last_ok = WINDOW_FIRST, WINDOW_FIRST + volume_blocks - 1
    assert last_ok <= DARWIN_BLOCKS - 1
    written = 0
    for kind, first, blocks in chunks:
        if kind in (RAW, FILL):
            if blocks and (first < first_ok or first + blocks - 1 > last_ok):
                sys.exit(f'mkdatavol.py: REFUSED: a chunk writes darwin blocks {first}..{first + blocks - 1}, outside '
                         f'the volume {first_ok}..{last_ok}')
            written += blocks
        elif kind != DONT_CARE:
            sys.exit('mkdatavol.py: REFUSED: a chunk of a kind this tool does not write')
    return written


def write_sparse(path, chunks):
    with open(path, 'wb') as f:
        f.write(struct.pack('<IHHHHIIII', SPARSE_MAGIC, 1, 0, 28, 12, BS, DARWIN_BLOCKS, len(chunks), 0))
        for c in chunks:
            f.write(c)


HAS_FOLDER_COUNT = 0x10                     # kHFSHasFolderCountMask, in the flags of a catalog folder record
ROOT_MODE = 0o040755                        # S_IFDIR | 755


def _catalog_nodes(img):
    """(file offsets of the catalog's extents as (start byte, byte count) list, node size) of the volume in IMG."""
    img.seek(1024)
    vh = img.read(512)
    block_size, = struct.unpack('>I', vh[40:44])
    fork = vh[272:352]                                  # catalogFile: HFSPlusForkData
    extents = []
    for i in range(8):
        start, count = struct.unpack('>II', fork[16 + 8 * i:24 + 8 * i])
        if count:
            extents.append((start * block_size, count * block_size))
    img.seek(extents[0][0])
    node_size, = struct.unpack('>H', img.read(512)[14 + 18:14 + 20])    # header record: nodeSize
    return extents, node_size


def root_folder(img, fix=False):
    """Find the root folder's (folderID 2) record in the catalog B-tree of the volume in the open file IMG (opened
    'r+b' when FIX). Returns (flags, uid, gid, mode). With FIX the kHFSHasFolderCountMask bit is set in it and written
    back: the Linux mkfs.hfsplus leaves it clear and fsck.hfsplus reports that, the only thing it finds wrong. (Written
    straight into the catalog node: fine before the first mount, because the journal is still to be initialised and
    holds nothing; the node's own checksum does not exist in HFS Plus.)"""
    extents, node_size = _catalog_nodes(img)
    for base, size in extents:
        for n in range(size // node_size):
            at = base + n * node_size
            img.seek(at)
            node = bytearray(img.read(node_size))
            if node[8] != 0xFF:                         # leaf nodes have kind -1
                continue
            nrec, = struct.unpack('>H', node[10:12])
            for r in range(nrec):
                off, = struct.unpack('>H', node[node_size - 2 * (r + 1):node_size - 2 * r])
                klen, = struct.unpack('>H', node[off:off + 2])
                rec = off + 2 + klen
                rtype, = struct.unpack('>h', node[rec:rec + 2])
                if rtype != 1:                          # 1 = folder record
                    continue
                flags, _valence, fid = struct.unpack('>HII', node[rec + 2:rec + 12])
                if fid != 2:
                    continue
                if fix and not flags & HAS_FOLDER_COUNT:
                    flags |= HAS_FOLDER_COUNT
                    struct.pack_into('>H', node, rec + 2, flags)
                    img.seek(at)
                    img.write(node)
                uid, gid = struct.unpack('>II', node[rec + 32:rec + 40])
                mode, = struct.unpack('>H', node[rec + 42:rec + 44])
                return flags, uid, gid, mode
    sys.exit('mkdatavol.py: no root folder record (folderID 2) in the catalog')


def fsck_ok(path):
    """Run 'fsck.hfsplus -fn' (read only, forced) on PATH; True if it says the volume appears to be OK. (Never -y:
    on a journaled volume it damaged the volume.)"""
    try:
        r = subprocess.run(['fsck.hfsplus', '-fn', path], capture_output=True, text=True)
    except FileNotFoundError:
        sys.exit('mkdatavol.py: fsck.hfsplus not found: install hfsprogs')
    out = r.stdout + r.stderr
    return r.returncode == 0 and 'appears to be OK' in out, out


def finish_volume(path):
    """After mkfs: set the root folder's HasFolderCount flag, check root is uid 0, gid 0, mode 040755, and refuse
    (exit) unless fsck.hfsplus -fn says OK. Nothing is flashed or written to the phone by any of this."""
    with open(path, 'r+b') as img:
        flags, uid, gid, mode = root_folder(img, fix=True)
    if (uid, gid, mode) != (0, 0, ROOT_MODE):
        sys.exit(f'mkdatavol.py: the root folder is uid {uid} gid {gid} mode {mode:o}, not 0 0 {ROOT_MODE:o}')
    ok, out = fsck_ok(path)
    if not ok:
        sys.exit('mkdatavol.py: REFUSED: fsck.hfsplus -fn does not say OK:\n' + out)
    print(f'{path}: root folder uid 0 gid 0 mode 040755, HasFolderCount set; fsck.hfsplus -fn: OK')


def make_volume(path, mkfs, volume_blocks, name):
    with open(path, 'wb') as f:
        f.truncate(volume_blocks * BS)
    # (-s case sensitive, -J journaled, root:wheel 755: see the header)
    subprocess.run([mkfs, '-s', '-J', '-b', str(BS), '-U', '0', '-G', '0', '-M', '755', '-v', name, path], check=True)
    finish_volume(path)


def selftest():
    """The sparse writer on a made-up volume (a header and a bitmap, no mkfs): the image decodes, its bounds hold,
    simg2img (if there) gives back the volume's blocks at the window's place, and a chunk outside is refused."""
    blocks = VOLUME_BLOCKS
    with tempfile.TemporaryDirectory() as tmp:
        vol = os.path.join(tmp, 'vol')
        with open(vol, 'wb') as f:
            f.truncate(blocks * BS)
            vh = bytearray(512)
            vh[0:2] = b'H+'
            struct.pack_into('>I', vh, 4, JOURNALED)
            struct.pack_into('>II', vh, 40, BS, blocks)
            bitmap_blocks = (blocks + BS * 8 - 1) // (BS * 8)
            struct.pack_into('>II', vh, 112 + 16, 1, bitmap_blocks)      # allocation file: block 1, 1 or more blocks
            f.seek(1024)
            f.write(vh)
            bitmap = bytearray(bitmap_blocks * BS)
            for b in (0, 1, 2, 3, 100, 101, blocks - 1):                 # a few used blocks, the last one too
                bitmap[b >> 3] |= 0x80 >> (b & 7)
            f.seek(BS)
            f.write(bitmap)
            f.seek(100 * BS)
            f.write(b'\xA5' * BS)
            f.seek(101 * BS)
            f.write(b'\x5A' * BS)
        with open(vol, 'rb') as img:
            chunks, written = build_chunks(img, blocks)
        out = os.path.join(tmp, 'out.simg')
        write_sparse(out, chunks)
        n = check_bounds(out, blocks)
        assert n == written, (n, written)
        # a chunk that writes block 0 of darwin must be refused
        bad = os.path.join(tmp, 'bad.simg')
        write_sparse(bad, [chunk_header(FILL, 1, 4) + bytes(4), chunk_header(DONT_CARE, DARWIN_BLOCKS - 1, 0)])
        try:
            check_bounds(bad, blocks)
        except SystemExit as e:
            assert 'REFUSED' in str(e)
        else:
            sys.exit('selftest: an image that writes block 0 of darwin was not refused')
        msg = f'selftest: ok: {len(chunks)} chunks, {written} blocks written of {DARWIN_BLOCKS}'
        if subprocess.run(['sh', '-c', 'command -v simg2img'], capture_output=True).returncode == 0:
            raw = os.path.join(tmp, 'out.raw')
            subprocess.run(['simg2img', out, raw], check=True)
            with open(raw, 'rb') as f:
                f.seek((WINDOW_FIRST + 100) * BS)
                assert f.read(BS) == b'\xA5' * BS
                f.seek((WINDOW_FIRST + 101) * BS)
                assert f.read(BS) == b'\x5A' * BS
                f.seek(0)
                assert f.read(BS) == bytes(BS)                         # (unwritten: reads as zeros in the raw file)
            msg += '; simg2img agrees'
        print(msg)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[1], add_help=True)
    ap.add_argument('out', nargs='?')
    ap.add_argument('--raw', action='store_true', help='write the volume alone, a plain file, and print its offset')
    ap.add_argument('--mkfs', default='mkfs.hfsplus')
    ap.add_argument('--whole-window', action='store_true', help='the volume takes the scratch area too')
    ap.add_argument('--name', default='Data')
    ap.add_argument('--selftest', action='store_true')
    args = ap.parse_args()
    if args.selftest:
        selftest()
        return
    if not args.out:
        ap.error('OUT is needed (or --selftest)')
    blocks = WINDOW_BLOCKS if args.whole_window else VOLUME_BLOCKS
    with tempfile.TemporaryDirectory() as tmp:
        vol = os.path.join(tmp, 'data.hfs')
        try:
            make_volume(vol, args.mkfs, blocks, args.name)
        except FileNotFoundError:
            sys.exit(f'mkdatavol.py: {args.mkfs} not found: install hfsprogs (mkfs.hfsplus) or give --mkfs')
        with open(vol, 'rb') as img:
            chunks, written = build_chunks(img, blocks)
            if args.raw:
                img.seek(0)
                with open(args.out, 'wb') as f:
                    f.truncate(blocks * BS)
                    # (only the used blocks are copied: the rest of the file is a hole)
                    _, _, _, used = volume_header(img)
                    for b in range(blocks):
                        if used(b):
                            img.seek(b * BS)
                            f.seek(b * BS)
                            f.write(img.read(BS))
    if args.raw:
        print(f'{args.out}: the volume alone, {blocks} blocks ({blocks * BS >> 20} MiB). It belongs at darwin block '
              f'{WINDOW_FIRST} = byte {WINDOW_FIRST * BS} of darwin = absolute LBA {WINDOW_FIRST_LBA} of LUN 0 '
              f'(byte {WINDOW_FIRST_LBA * BS}); nothing else of the disk may be written.')
        return
    write_sparse(args.out, chunks)
    n = check_bounds(args.out, blocks)
    print(f'{args.out}: {os.path.getsize(args.out)} bytes; the volume: {blocks} blocks ({blocks * BS >> 20} MiB) from darwin '
          f'block {WINDOW_FIRST} (absolute LBA {WINDOW_FIRST_LBA}), {n} of them written, the rest of darwin left as it is '
          f'(checked: no block outside the volume is written)')


if __name__ == '__main__':
    main()
