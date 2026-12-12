#!/usr/bin/env python3
"""Turn an ftrace events/i2c capture of the Mi 9T's Android playing a sound into fw/tfa9874.seq
(the script board/tfa9874.h reads). The capture holds no vendor data worth keeping, but it is
not committed either: this tool regenerates the script from it.

  tfa-trace2seq.py i2c-trace-play.txt [-o firmware/davinci/fw/tfa9874.seq] [--addr 034] [--gap 1.0]

Capture on the phone (root): echo 1 > /sys/kernel/tracing/events/i2c/enable; play and stop a sound
a few times; cat /sys/kernel/tracing/trace.  A transfer is a 1-byte write [reg] followed by a read
reply (a register read) or a 3-byte write [reg, hi, lo] (a register write, 16 bits big-endian).
Transfers are grouped into bursts (a gap of --gap seconds between them); a burst that writes a
value with bit 0 of register 0x00 clear is a start (the amplifier powered up), the others stops.

The script also has a [setup] section (the chip's set-up after a reset: keys, tuning, the container's register lines, the
slot size, MANSCONF; board/tfa9874.h says where it comes from). No trace holds it -- a trace of Android playing sees only
warm starts -- so it is written by hand, not generated. When -o names a file that already has a [setup] section, that
section is copied into the new file unchanged (between [prepare] and [check]); written to stdout or to a new file, the
output has none and says so: merge it by hand from the committed firmware/davinci/fw/tfa9874.seq.
"""
import argparse, re, sys

LINE = re.compile(r'\s([\d.]+): (i2c_\w+): i2c-(\d+) .*?a=(\w+) .*?l=(\d+)(?: \[([0-9a-f-]*)\])?')


def decode(path, addr):
    ops, pending = [], None
    for line in open(path):
        m = LINE.search(line)
        if not m:
            continue
        t, ev, _bus, a, _n, data = m.groups()
        if a != addr:
            continue
        b = bytes.fromhex(data.replace('-', '')) if data else b''
        if ev == 'i2c_write':
            if len(b) == 1:
                pending = b[0]
            elif len(b) == 3:
                ops.append((float(t), 'w', b[0], b[1] << 8 | b[2]))
        elif ev == 'i2c_reply' and pending is not None and len(b) == 2:
            ops.append((float(t), 'r', pending, b[0] << 8 | b[1]))
            pending = None
    return ops


def bursts(ops, gap):
    out, cur = [], []
    for o in ops:
        if cur and o[0] - cur[-1][0] > gap:
            out.append(cur)
            cur = []
        cur.append(o)
    if cur:
        out.append(cur)
    return out


def is_start(burst):
    return any(o[1] == 'w' and o[2] == 0x00 and not o[3] & 1 for o in burst)


def polled(burst):
    """Registers read again after the burst's first write with a value that changed: what Android waited on."""
    first = next(i for i, o in enumerate(burst) if o[1] == 'w')
    seen = {}
    for o in burst[first:]:
        if o[1] == 'r':
            seen.setdefault(o[2], []).append(o[3])
    return {r: v[-1] for r, v in seen.items() if len(set(v)) > 1}


def before_start(burst, poll):
    """[check]: the registers Android read in the start burst before its first write, with the values they had then.

    Left out: 0x00 (our own [prepare] write decides it), the ones the burst polls (status that changes as the amplifier
    comes up: 0x14), and the ones the burst writes itself (0xee, 0xef: [start] sets them). What remains is set-up the chip
    must already have when [start] powers it up -- after our reset it is in its power-on state, and the vendor
    container's set-up writes were made at Android's boot, not in a trace taken while it played.
    """
    first = next(i for i, o in enumerate(burst) if o[1] == 'w')
    written = {o[2] for o in burst if o[1] == 'w'}
    seen = {}
    for o in burst[:first]:
        if o[1] == 'r' and o[2] != 0x00 and o[2] not in poll and o[2] not in written:
            seen[o[2]] = o[3]
    return seen


def hand_setup(path):
    """The lines of [setup] (header included) in the file `path', if it exists and has one: kept when the file is regenerated."""
    try:
        lines = open(path).read().split('\n')
    except (OSError, TypeError):
        return []
    if '[setup]' not in [l.strip() for l in lines]:
        return []
    first = [l.strip() for l in lines].index('[setup]')
    last = next((i for i in range(first + 1, len(lines)) if lines[i].lstrip().startswith('[')), len(lines))
    section = lines[first:last]
    while section and not section[-1].strip():
        section.pop()
    return section


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('trace')
    ap.add_argument('-o', '--output')
    ap.add_argument('--addr', default='034')
    ap.add_argument('--gap', type=float, default=1.0)
    ap.add_argument('--no-check', action='store_true',
                    help='leave [check] out (the chip powered up without comparing its set-up with Android\'s)')
    args = ap.parse_args()
    bs = [b for b in bursts(decode(args.trace, args.addr), args.gap) if any(o[1] == 'w' for o in b)]
    starts = [b for b in bs if is_start(b)]
    stops = [b for b in bs if not is_start(b)]
    if not starts or not stops:
        sys.exit('need at least one start burst and one stop burst')
    start, stop = starts[0], stops[0]
    poll = polled(start)
    out = ['# tfa9874.seq: generated by tools/tfa-trace2seq.py from %s (%d starts, %d stops seen)' % (args.trace, len(starts), len(stops)),
           '# The DSP (CoolFlux) is not run: register 0x00 bit 2 is never set in the trace. No volume field is known: the',
           '# sound is attenuated in software instead (board/tfa9874.h, board/sound.c).', '',
           '[prepare]', '# the powered-down state the stop sequence ends in']
    last_stop = [o for o in stop if o[1] == 'w'][-1]
    out.append('w 0x%02x 0x%04x' % (last_stop[2], last_stop[3]))
    setup = hand_setup(args.output)
    if setup:
        out += [''] + setup
    else:
        out += ['', '# [setup] (the set-up after a reset: no trace has it) is hand-written: merge it here from the committed',
                '# firmware/davinci/fw/tfa9874.seq, or the amplifier is not set up and [check] stops the run']
    if not args.no_check:
        out += ['', '[check]', '# read only: Android\'s set-up just before it powered the amplifier up; a difference stops here']
        out += ['expect 0x%02x 0xffff 0x%04x' % (r, v) for r, v in sorted(before_start(start, poll).items())]
    out += ['', '[start]']
    first = next(i for i, o in enumerate(start) if o[1] == 'w')
    for o in start[first:]:
        if o[1] == 'w':
            out.append('w 0x%02x 0x%04x' % (o[2], o[3]))
            if o[2] == 0x00 and not o[3] & 1 and not o[3] & 8:
                out.append('wait 5')
            if o[2] == 0x00 and o[3] & 8:           # (one wait after the amplifier's enable, not two)
                out.append('wait 5')
                for r, v in sorted(poll.items()):
                    out.append('expect 0x%02x 0x%04x 0x%04x 200' % (r, v, v))
    out += ['', '[stop]']
    out += ['w 0x%02x 0x%04x' % (o[2], o[3]) for o in stop if o[1] == 'w']
    out += ['', '[ok]']
    out += ['expect 0x%02x 0x%04x 0x%04x' % (r, v, v) for r, v in sorted(poll.items())]
    text = '\n'.join(out) + '\n'
    if args.output:
        open(args.output, 'w').write(text)
    else:
        sys.stdout.write(text)


main()
