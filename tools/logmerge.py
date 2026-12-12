#!/usr/bin/env python3
"""Join the snapshots of a run's kernel log into one log with nothing dropped.

The kernel keeps the first 256 KB of its log and then a ring of 768 KB (arch/arm64/kernel/loader_return.c), and the loader stages
2 MB for the host: a log fetched once, at the end, of a run longer than a few minutes has a hole ("[... the log between the first
256 KB and the last 768 KB was dropped ...]"). ./bench fetches the log every BENCH_FOLLOW seconds during a run (default 10),
and each fetch is a snapshot: the head, then the ring from its oldest character. Snapshots overlap (the ring outlasts the
gap between two fetches), so they are joined by the overlap: the oldest line of the ring is looked for in what is kept, and
everything from there on is taken from the newer snapshot.

  tools/logmerge.py LIVE SNAPSHOT        add SNAPSHOT to LIVE (made if it is not there); LIVE is then the whole log so far
  tools/logmerge.py --final LOG LIVE     LOG is the log of the end of the run: if it has the hole, it is replaced by LOG joined with
                                         LIVE (the log as the loader fetched it stays beside it as LOG.cut)
  --head BYTES --ring BYTES              (before the rest; for the tests) the kernel's head and ring, if not 256 KB and 768 KB

Where the ring starts: in the final log, after the kernel's note ("[... the log between ... was dropped ...]", which takes
the place of the ring's oldest characters: loader_log_linearize). A fetch DURING a run has no note: the loader puts the ring
right after the head as it stands (arch/arm64/boot/src/othercore.c compose_live_log), so a kernel's log of head + ring bytes
is a wrapped one whose ring starts at byte HEAD -- with nothing in the text to say so.

A fetched file is the loader's own log, a separator line ("== KERNEL LOG ==", or "== KERNEL LOG (the kernel is still running)
==" during a run), the kernel's log, and for the final one "== END OF LOG ==". The loader's part and the end are the
newer file's, the kernel's part is joined. When two snapshots do not overlap (a fetch that failed for longer than the ring
holds) the join says so in the log, with a line that has "NOT FETCHED" in it, and goes on.
"""
import os
import re
import sys

SEPARATOR = re.compile(rb'\n== KERNEL LOG[^\n]*\n')
END = b'\n== END OF LOG ==\n'
NOTE = re.compile(rb'\n\n\[\.\.\. the log between the first \d+ KB and the last \d+ KB was dropped \.\.\.\]\n\n')
ANCHOR = 8192           # how much of the ring's oldest lines is looked for in the log kept
HEAD, RING = 256 * 1024, 768 * 1024     # arch/arm64/kernel/loader_return.c LOADER_LOG_HEAD, LOADER_LOG_RING
GAP = (b'\n\n[... NOT FETCHED: the log between two fetches did not overlap (the host did not fetch in time); '
       b'what follows is the next fetch ...]\n\n')


def split(data):
    """(the loader's part with its separator line, the kernel's log, the end marker and what follows it)"""
    m = SEPARATOR.search(data)
    if m is None:
        return b'', data, b''
    head, rest = data[:m.end()], data[m.end():]
    at = rest.rfind(END)
    if at < 0:
        return head, rest, b''
    return head, rest[:at], rest[at:]


def join(kept, snapshot, head=HEAD, ring_size=RING):
    """The kernel's log `kept` so far and a newer snapshot of it (the head, then perhaps the dropped note, then the ring)."""
    note = NOTE.search(snapshot)
    if note is not None:
        ring = snapshot[note.end():]
        if not kept:
            return snapshot
    elif len(snapshot) >= head + ring_size - min(4096, ring_size // 8):
        # a fetch during the run of a log that has wrapped: the ring follows the head with no note (the few bytes short of the
        # full size: tr -d '\0' in ./bench's fetch). (One that is merely full is joined the same way, as it goes on.)
        ring = snapshot[head:]
        if not kept:
            return snapshot[:head] + GAP + ring
    else:
        # not wrapped yet: the snapshot is the whole log from the first character (and so is `kept`, as far as it goes)
        return snapshot
    # the note took the place of the oldest characters of the ring: its first line is cut. Look from the next one.
    start = ring.find(b'\n', 0, 1 << 16) + 1
    if len(ring) - start < 64:
        start = 0
    # (the whole of the ring's oldest 8 KB, then less of it: two fetches that overlap by 3 KB are joined as well)
    for size in (ANCHOR, 1024, 128):
        anchor = ring[start:start + size]
        at = kept.rfind(anchor)
        while at >= 0:
            # the log only grows at its end, so what the two have in common must be the same all the way
            common = min(len(kept) - at, len(ring) - start)
            if kept[at:at + common] == ring[start:start + common]:
                return kept[:at] + ring[start:]
            at = kept.rfind(anchor, 0, at + len(anchor) - 1)
    return kept + GAP + ring


def atomic_write(path, data):
    temporary = path + '.new'
    with open(temporary, 'wb') as f:
        f.write(data)
    os.replace(temporary, path)


def merged(kept_file, snapshot_file, sizes=(HEAD, RING)):
    """The text of a fetched file joined with the kernel's log of an earlier one (`kept_file`, if it is there)."""
    with open(snapshot_file, 'rb') as f:
        head, kernel, end = split(f.read())
    kept = b''
    if os.path.exists(kept_file):
        with open(kept_file, 'rb') as f:
            kept = split(f.read())[1]
    return head + join(kept, kernel, *sizes) + end


def main(argv):
    sizes = [HEAD, RING]
    while len(argv) > 2 and argv[1] in ('--head', '--ring'):
        sizes[argv[1] == '--ring'] = int(argv[2])
        argv = argv[:1] + argv[3:]
    if len(argv) == 4 and argv[1] == '--final':
        log, live = argv[2], argv[3]
        with open(log, 'rb') as f:
            data = f.read()
        if NOTE.search(split(data)[1]) is None or not os.path.exists(live):
            return 0
        full = merged(live, log, sizes)
        atomic_write(log + '.cut', data)
        atomic_write(log, full)
        return 0
    if len(argv) == 3:
        atomic_write(argv[1], merged(argv[1], argv[2], sizes))
        return 0
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == '__main__':
    sys.exit(main(sys.argv))
