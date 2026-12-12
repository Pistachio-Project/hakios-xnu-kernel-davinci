#!/usr/bin/env python3
"""tools/logmerge.py: snapshots of a kernel log that keeps its first HEAD bytes and a ring of RING bytes (as
arch/arm64/kernel/loader_return.c does, and the loader hands over in the order the host reads it), joined into the whole log."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import logmerge  # noqa: E402

HEAD, RING = 4096, 16384
NOTE = b'\n\n[... the log between the first 256 KB and the last 768 KB was dropped ...]\n\n'


def full_log(lines):
    return b''.join(b'line %06d: %s\n' % (i, b'x' * (i % 37)) for i in range(lines))


def snapshot(whole, loader=b'loader says hi\n', end=b'', separator=b'\n== KERNEL LOG (the kernel is still running) ==\n'):
    """What the loader hands over of a log of which `whole` has been written: the head, then the ring from its oldest
    character. During a run (arch/arm64/boot/src/othercore.c compose_live_log) the ring follows the head with nothing
    between; at the end (loader_log_linearize, `end` given) the kernel's note takes the place of the ring's oldest characters."""
    if len(whole) <= HEAD + RING:
        kernel = whole
    else:
        ring = whole[HEAD:][-RING:]
        kernel = whole[:HEAD] + (NOTE + ring[len(NOTE):] if end else ring)
    return loader + separator + kernel + end


def merge(*args):
    subprocess.run([sys.executable, '-I', str(ROOT / 'tools/logmerge.py'), '--head', str(HEAD), '--ring', str(RING)] +
                   [str(a) for a in args], check=True)


class MergeTest(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.path = Path(self.dir.name)

    def tearDown(self):
        self.dir.cleanup()

    def add(self, live, data):
        snap = self.path / 'snap'
        snap.write_bytes(data)
        merge(live, snap)

    def test_snapshots_of_a_growing_log_make_the_whole_one(self):
        whole = full_log(3000)
        live = self.path / 'live'
        for at in range(0, len(whole), 5000):
            self.add(live, snapshot(whole[:at + 5000]))
        kernel = logmerge.split(live.read_bytes())[1]
        self.assertEqual(kernel, whole[:len(kernel)])
        self.assertEqual(kernel[:len(whole)], whole)
        self.assertNotIn(b'was dropped', kernel)
        self.assertNotIn(b'NOT FETCHED', kernel)

    def test_a_fetch_between_that_misses_the_ring_is_said(self):
        whole = full_log(3000)
        live = self.path / 'live'
        self.add(live, snapshot(whole[:6000]))
        self.add(live, snapshot(whole[:6000 + 4 * RING]))
        kernel = logmerge.split(live.read_bytes())[1]
        self.assertIn(b'NOT FETCHED', kernel)
        self.assertTrue(kernel.startswith(whole[:6000]))
        self.assertTrue(kernel.endswith(whole[:6000 + 4 * RING][-RING + 100:]))

    def test_a_first_fetch_that_has_wrapped_is_not_passed_off_as_whole(self):
        # (the ring follows the head with nothing in the text to show it: the hole is said)
        whole = full_log(3000)
        live = self.path / 'live'
        self.add(live, snapshot(whole[:HEAD + 3 * RING]))
        kernel = logmerge.split(live.read_bytes())[1]
        self.assertTrue(kernel.startswith(whole[:HEAD]))
        self.assertIn(b'NOT FETCHED', kernel)
        self.assertTrue(kernel.endswith(whole[:HEAD + 3 * RING][-RING:]))

    def test_a_live_log_kept_whole_past_many_wraps(self):
        whole = full_log(6000)
        live = self.path / 'live'
        for at in range(3000, len(whole), 3000):
            self.add(live, snapshot(whole[:at]))
        self.add(live, snapshot(whole))
        kernel = logmerge.split(live.read_bytes())[1]
        self.assertGreater(len(whole), HEAD + 4 * RING)
        self.assertEqual(kernel, whole)

    def test_the_final_log_gets_its_hole_filled_and_keeps_the_loaders_part_and_end(self):
        whole = full_log(3000)
        live = self.path / 'live'
        for at in range(5000, len(whole), 9000):
            self.add(live, snapshot(whole[:at]))
        final = snapshot(whole, loader=b'the loader at the end\n', separator=b'\n== KERNEL LOG ==\n', end=b'\n== END OF LOG ==\n')
        log = self.path / 'run.log'
        log.write_bytes(final)
        merge('--final', log, live)
        out = log.read_bytes()
        self.assertEqual(Path(str(log) + '.cut').read_bytes(), final)
        self.assertTrue(out.startswith(b'the loader at the end\n\n== KERNEL LOG ==\n'))
        self.assertTrue(out.endswith(b'\n== END OF LOG ==\n'))
        self.assertEqual(logmerge.split(out)[1], whole)
        self.assertNotIn(b'was dropped', out)

    def test_a_final_log_with_no_hole_is_left_alone(self):
        log = self.path / 'run.log'
        log.write_bytes(snapshot(full_log(50), separator=b'\n== KERNEL LOG ==\n', end=b'\n== END OF LOG ==\n'))
        before = log.read_bytes()
        merge('--final', log, self.path / 'nothing')
        self.assertEqual(log.read_bytes(), before)
        self.assertFalse(Path(str(log) + '.cut').exists())

    def test_repeating_lines_are_not_joined_in_the_wrong_place(self):
        # a log that says the same 100 lines over and over, with a counter now and then
        unit = b''.join(b'same %d\n' % i for i in range(100))
        whole = b''.join(unit + b'tick %d\n' % n for n in range(400))
        live = self.path / 'live'
        for at in range(8000, len(whole), 6000):
            self.add(live, snapshot(whole[:at]))
        kernel = logmerge.split(live.read_bytes())[1]
        self.assertEqual(kernel[:len(whole)], whole[:len(kernel)])
        self.assertNotIn(b'NOT FETCHED', kernel)


if __name__ == '__main__':
    unittest.main()
