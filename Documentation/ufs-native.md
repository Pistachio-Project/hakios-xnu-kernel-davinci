# Writing the phone's flash from the kernel's own UFS driver

Status: design and test tools. `ufs_native_write` defaults to 2 (the data volume) since 2026-12-12: the gate still opens only after the GPT identity check passes, so a phone with another layout stays at 0; `ufs_native_write=0` turns writes off. `ufs_native_write=1` (scratch) stays opt-in. Completion is by interrupt by default (`ufs_native_irq=1`; `ufs_native_irq=0` polls; `ufs_native_spin_us` default 50).

Until now `board/ufshc.c` only read: its whitelist let through READ, TEST UNIT READY, SENSE, INQUIRY and READ CAPACITY of
LUN 0 and nothing else, and every write of Darwin went to the loader's mailbox (`/dev/rufs_darwin`, `board/ufs.c`). This
page is the plan for the driver to write too, the one place where a mistake can brick the phone, so it is written down
before the code is trusted.

## Where writes may land

The Darwin partition is GPT entry 33 of UFS LUN 0: absolute blocks 9013248..15304698 (4 KiB blocks, `hakios-davinci/board.dts`).
Block numbers below are relative to its start unless they say "absolute".

| Area | Relative blocks | Absolute blocks | Written by |
|---|---|---|---|
| system volume, cryptexes | 0..2042367 | 9013248..11055615 | nobody (read-only) |
| `var_store` | 2091520 and 2097152..3145727 | 11104768 and 11111424..12158975 | the loader's mailbox path (`init/var_store.c`) |
| DATA VOLUME (gate 2; `/dev/ufs_darwin_data`, exactly 3129339 blocks) | 3145728..6275066 | 12158976..15288314 (~11.9 GiB) | the data volume, phase P3 (HFS+, `ufs_native_write=2`) |
| SCRATCH (the last 16384 blocks of darwin, past the data node's end) | 6275067..6291450 | 15288315..15304698 (64 MiB) | the scratch test, phase P1 (`ufs_native_write=1`) only: gate 2 refuses it |

Never written, at any gate: the GPT (primary and backup), every other partition, every other LUN, the well-known LUs, RPMB,
attributes and flags, the boot chain, firmware and calibration. The driver's whitelist keeps refusing everything it refused
(UNMAP, FORMAT, START STOP, WRITE BUFFER, SECURITY PROTOCOL, MODE SELECT, query requests that write) and adds only
WRITE(10)/WRITE(16) and SYNCHRONIZE CACHE, on LUN 0, with data to the device, inside the window the gate names.

## The gate: `ufs_native_write=0|1|2`

| Value | Meaning |
|---|---|
| 0 (default, also any other value) | no write passes `ufshc_write_allowed()`; the driver is read-only as before |
| 1 | writes only inside SCRATCH |
| 2 | writes only inside the DATA VOLUME (3129339 blocks; SCRATCH is not in it, and the data node ends before it) |

Interface (`board/ufshc.h`): `ufshc_write(lba, nblocks, buf, fua)`, `ufshc_sync()`, `ufshc_write_allowed(lba, nblocks)`,
`ufshc_write_gate()`; each returns 0 or an errno. A write is checked in three places that do not trust each other: the caller
(the scratch writer checks its own window, `us_in_window()`), `ufshc_write_allowed()`, and the whitelist when the command is
placed in a slot (`hc_refusal()`: type, flags, data direction, LUN, length against the CDB, and the window again).

## Shared state with the loader

The loader (`arch/arm64/boot/src/ufs_block.c`, `hc_take_back`) takes the controller back at the end of the run (or for a
fastboot-style return). With writes in flight that must not happen mid-command. The shared struct in `block_page.h` has
`volatile uint32_t quiet`: when the kernel sees `take_back` it drains its slots, sends SYNCHRONIZE CACHE, then sets
`quiet = 1`; the loader waits for it (3 s at most) before UTRLCLR and clears it to 0 when it hands the list to the kernel again.
The SYNCHRONIZE CACHE is the one command the kernel may still ring after `take_back` is set, and only while it is 1: once the
loader stops waiting for quiet it sets `take_back = 2` and gives the kernel 50 ms before it swaps the list, so that no doorbell
can be rung on UEFI's list. The kernel's watcher thread (`ufs_native_watch_ms`) runs only when writes were asked for.

## Phases

Each phase ends with a run whose log goes through `davinci-data/tools/ufs-check.sh`; the next starts only on PASS.

| Phase | What | Writes flash? | Boot-args |
|---|---|---|---|
| P0 | host tests: the allow-list, the scratch writer over a model of the disk (`workbench/make`: `ufs_write_gate_test`, `ufs_scratch_test`, `ufs_whitelist_test`). Read-only look on the phone: probe, GPT CRCs, self-tests | no | `ufs_native=1 ufs_native_gpt=1 ufs_scratch_verify=1` (the GPT check with the gate left at 0, the scratch window looked at) |
| P1 | the scratch writer: self-describing blocks over the last 64 MiB, 4 KiB..1 MiB, queue depth 1..31, read back through the driver; guard blocks and the GPT's CRCs before and after | yes, SCRATCH only | `ufs_native_write=1 ufs_scratch_test=1` |
| P1b | the same after a forced reset (watchdog or power cut during a P1 run): nothing may be torn, misplaced or foreign, the guard CRCs the same as in the log of the run before | no (reads) | `ufs_scratch_verify=1` |
| P2 | the loader's hand-over with writes: `quiet` handshake, take-back under load, a run that ends with the loader taking the controller back and booting on | yes, SCRATCH only | `ufs_native_write=1` plus a load |
| P3 | the data volume: HFS+ (`bsd/hfs` from Apple's hfs-627.100.6, APSL-2.0, as in the munch fork) mounted at /private/var through `var_hfs=`, volume root 0:0 mode 755, WRITE_FAST and flush on DKIOCSYNCHRONIZE | yes, the DATA WINDOW | `ufs_native_write=2 var_hfs=...` |
| P4 | the data volume as the default and the mailbox write path kept only as a fallback | yes | as P3 |

The steps that write the flash are P1, P2, P3 and P4 and only with a non-zero `ufs_native_write` (the default is 2). P0 and P1b never do.

## The scratch test

`drivers/board/ufs_scratch.h` (boot-args `ufs_scratch_test=1`, `ufs_scratch_verify=1`; see `boot-args.md`). It refuses, saying
why, and writes nothing, when: the gate is not 1; the GPT is not good before the first write; any block of the window is not
all zero and not a whole block of ours written for that place. Block layout: magic, absolute LBA, generation, sequence,
block size, CRC-32 of the block, then a pattern from (LBA, generation). Each write is read back and compared byte for
byte; at the end the whole window is scanned again and the guard (the two blocks before and the two after the window,
the GPT header and entry-array CRCs) compared with the one taken before. A single difference is a FAIL.

### Wiring it in (the kernel side; `drivers/board/ufs.c`, beside `ufs_native_bench`)

The header uses only an ops table; the kernel's is

```c
static int sr_read(uint64_t lba, uint32_t n, void *b) { return ufshc_read(0, lba * 4096, b, (uint64_t)n * 4096); }
/* write = ufshc_write, sync = ufshc_sync, write_allowed = ufshc_write_allowed, gate = ufshc_write_gate(),
   slots = the driver's, alloc/release = page-aligned kernel memory, parallel = n kernel threads and a join,
   log = the driver's hc_say */
... if (ufs_scratch_boot(&ops) != 0) { /* say it, stop: do not go on to boot with a failed flash test */ }
```

It is wired in `drivers/board/ufs.c` (`ufs_scratch_run`, right after the data window node is made): QD 1..31 with kernel threads, then on to boot; a failure goes back to the loader.

## The first volume: the seed (`var_hfs_format=1|2`)

The kernel can mount HFS Plus but not make it, so the empty volume is made on the host and written by the phone itself
at its first boot with gate 2:

1. `tools/mkdatavol.py --raw vol/data.raw`: mkfs.hfsplus (HFSX, journaled, 4 KiB blocks, root 0:0 755) of exactly the
   data node's 3,129,339 blocks; the tool sets the root folder's HasFolderCount flag the Linux mkfs leaves out and
   refuses unless `fsck.hfsplus -fn` says OK (never `-y`: it damaged a journaled volume). The journal info block says
   "needs init", so the kernel makes the journal at the first mount.
2. `tools/mkseed.py vol/data.raw datavol.seed` (at the top of this tree, where `darwin/userland/root26-darwin.sh` takes it
   from; `DATAVOL_SEED=` names another): every block the allocation bitmap marks used, plus the last block (the
   alternate volume header). Runs of zero blocks are stored as ZERO extents -- written as zeros, not left out: the
   flash under them holds old data, and a bitmap block of old bytes would mark random blocks used. ~56 KiB for an
   empty volume (9,059 blocks, 13 of them not zero). Before it keeps the file it expands it onto a copy of the volume
   whose every byte is 0xA5 and runs `fsck.hfsplus -fn` on that; `--selftest` also runs the writer below, built for the
   host, over a 0xA5 file.
3. The image carries it as `/hakios/share/hakios/datavol.seed` and the writer as `/hakios/bin/datavol_seed`
   (`init/datavol_seed.c`, its header has the file format). With `var_hfs=ufs_darwin_data var_hfs_format=1` init runs
   the writer before the mount: it checks the seed (sha256, sizes, the volume exactly the node's size), and if block 0
   of `/dev/rufs_darwin_data` already has an HFS Plus signature it writes nothing (exit 3: mount it). Otherwise it
   writes every extent but block 0, DKIOCSYNCHRONIZE, then block 0 (the volume header: the volume exists only once
   the rest is on the flash), DKIOCSYNCHRONIZE, and reads every block back. `var_hfs_format=2` first zeroes block 0
   (durably) and replaces the volume -- at every boot that has it: one run only.
4. Any failure (no seed, gate not 2 so the node does not open for writing, a write refused, a read-back difference)
   skips the HFS mount: /private/var is the memory filesystem with var_store as before. `var_hfs_format` absent or 0:
   init never runs the writer. Seeding a window that has no volume yet needs `var_hfs=ufs_darwin_data` given explicitly (the default below
   only picks the window when a volume is already there, so it never reaches the writer).

The first HFS boot moves the memory-filesystem era's data over once if `var_store=1` is set at that boot (init/init.c
`restore_var`: the newest good slot is unpacked into the empty volume and the marker `.hakios_migrated` written);
without it the marker says "not migrated" and the store is never unpacked into this volume.

## The run's end with the data volume on HFS Plus

What has to be true when the loader takes the controller back: no HFS Plus metadata in memory, no write in the flash's cache.

- While the run goes on: init (`start_hfs_syncer`, `init/init.c`) leaves a child that calls `sync()` every `var_hfs_sync=SECS`
  seconds (default 5; 0 off) once `var_hfs=` has mounted. `hfs_sync` writes the volume header and flushes the journal, and
  the driver makes the controller's cache durable on the journal's flushes (DKIOCSYNCHRONIZE). A forced reset loses at most
  about that long of writes (and what the journal can replay). It is its own process: a stuck sync holds only it.
- At the orderly end (`loader_return_after` expired, or "bench stop"): `hakios_var_save_on_return()` (`drivers/board/ufs.c`)
  first runs `ufs_hfs_sync_on_return()`: `sync_internal()` in a thread of its own, waited for at most `var_hfs_sync_ms`
  (default 5000; 0 off), then `ufs_data_sync()` (`ufshc_sync()`), unless the VFS sync is still stuck (it might hold the
  data mutex: that is said in the log and not waited for). The log lines start `var_hfs: run end:`. This happens before the
  saver is asked, and whether or not one registered.
- The halt/reboot way (`reboot(RB_HALT)` at the end of init, `halt_all_cpus`) goes through the BSD `boot()`, which syncs and
  unmounts file systems before `loader_return()`; the driver's own `hakios_ufs_quiesce()` follows. This path has no extra
  hook of ours.
- `var_store_backup=0` with HFS: `var_store watch` returns before it registers as the saver (`init/var_store.c`), so nothing
  is asked at the end and the mailbox write path, which takes this kernel's transfer list out (and with it the data
  node, writes to which return EIO meanwhile), is never used. The kernel's sync above is the whole end of run.
- `var_store_backup=1` with HFS: the kernel's sync comes first and the saver is asked only after it; `save_once()` also calls
  `sync()` first (periodic saves, `var_store_every`). The save itself still takes the list out, so HFS writes made by
  other processes during it get EIO; keep `var_store_every` unset with HFS, and prefer `var_store_backup=0` for runs that
  need the volume to be sound.

## Defaults: the data volume is the boot setup (davinci)

No boot-arg is needed any more (the kernel command line has no room): `ufs_native` defaults to 1 (drivers/board/ufs.c;
`ufs_native=0` gives the storage back to the loader), `ufs_native_write` defaults to 2 in drivers/board/ufshc.c (the
ufs-defaults job; if it is still 0 there, the node does not open for writing, the HFS mount fails and init falls back to
the memory filesystem with var_store, as before), `var_hfs` defaults to `ufs_darwin_data` when that node exists and its
block 0 holds an HFS Plus or HFSX header (`H+`/`HX` at byte 1024; init/init.c `mount_data_volume`), otherwise the memory
filesystem and var_store as before; `var_hfs=0` or `var_hfs=none` forces the memory filesystem. `var_store_backup`
defaults to 0 with HFS (`var_store_backup=1` keeps the old backup save into the slots). `ufs_write` defaults to 1 too (since 2026-12-15; `ufs_write=0` turns it off), so it is not needed on the line.
The loader (arch/arm64/boot/src/run.c) keeps UEFI's transfer list unless `ufs_native=0` is on the command line (default 1
since 2026-12-15; before, `ufs_native=` had to be there or the kernel's probe failed and the storage was read through the
loader, with no HFS writes). It needs a rebuilt loader-davinci.efi and resident.img.

## Rollback and what stays available

- `ufs_native_write=0`: the driver is exactly the read-only driver of before 2026-12-12 (writes are on by default now).
- `ufs_native_irq=0`: every wait polls, as before the interrupt became the default.
- The mailbox write path (`/dev/rufs_darwin`, `ufs_write` default 1, the loader's own driver) is not touched by any phase and remains
  the way to write; `ufs_native=0` returns the storage to the loader wholly.
- Fastboot and Android stay bootable: nothing here writes the boot chain, so a bad run is recovered by rebooting into
  fastboot and flashing the Darwin partition as before. If scratch data is wrong, it is only ever in SCRATCH, which no
  volume uses; it can be zeroed from the mailbox path (`dd` of zeros over absolute 15288315..15304698) and the next test starts clean.
- A forced reset during P1: run `ufs_scratch_verify=1`; torn blocks in SCRATCH are the expected worst case and are harmless; the
  GPT and the guard blocks must match the earlier log.

## Test and check

- Host: `workbench/run.sh` runs `ufs_write_gate_test` (the gate and every window edge), `ufs_scratch_test` (faults injected)
  and the existing `ufs_whitelist_test`.
- Log: `davinci-data/tools/ufs-check.sh LOG [LOG-BEFORE]` prints PASS or FAIL per part (probe, gpt, selftest, scratch, guard,
  verify) and exits non-zero on any FAIL.

## Credit

The command and write logic follows UniXNU's ShengUfs (BSD-2-Clause, (c) 2026 blu-sharky: NativeUfs.cpp, RootCommands.h,
CompletionWait.h, RootLayout.h). The HFS+ work of P3 follows the Akhdaa munch fork (hfs from Apple's hfs-627.100.6, APSL-2.0).
The test tools here are our own and use none of their code.
