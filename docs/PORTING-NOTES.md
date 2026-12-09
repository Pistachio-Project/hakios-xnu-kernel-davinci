# Porting notes: lessons from the davinci (Mi 9T, SM7150) bring-up

What we learned bringing iOS 27 (Darwin 27) up on the Xiaomi Mi 9T
(davinci, Snapdragon 730 / SM7150, Adreno 618).

They are written to be reused on the next device. Each item says what went wrong, how it showed up,
and what to check first. Device-specific values are marked as davinci values.
Look the equivalents up for your SoC; don't copy them.

## Process and safety

- **AMOLED burn-in.** Never leave the phone on a static screen: fastboot, the loader, or a frozen UI.
  - Every run script must check that the phone shows up in `fastboot devices` within 30 s of
    `adb reboot bootloader`. If it doesn't, stop and get the phone back to Android at once.
  - Every run must end with the phone confirmed back in Android (`adb devices` shows `device`).
  - See `davinci-data/run-safe.sh` for the pattern: fastboot watchdog, loader check, back-in-Android check.
- **Pin kernels per run.** The shared build output gets overwritten by other worktrees and branches.
  - Copy each build to `kernels/main-<hash>.kernel` and pass it explicitly (`BENCH_KERNEL`).
  - Check it is the right board: `strings K | grep -c "<board name>"` must print 1.
- **One kernel build at a time.**
  - Check with `ps -eo args | grep -E "^(/bin/)?bash kernel/build.sh"`, not `pgrep -f`, which matches itself.
- **Boot-arg line limit.** On davinci the loader takes at most 607 characters. Board defaults eat most of it.
  Keep diagnostics short and drop the ones a run doesn't need.
- **Every run should test a concrete fix.** Use a fixed scripted benchmark (`ui_bench=2`) to compare.
  Hand-driven fps numbers depend on what was on screen and can't be compared run to run.
- **Read the whole log before concluding.** A `grep | head` hid the windows where touch interrupts did
  fire, and "0 interrupts" got misreported as a regression. Count over the full run.

### Hardware safety and bring-up discipline

- **Never repurpose an Android partition as the Darwin one; add a new one.** Rewriting the unused-looking `cust`
  GPT entry (#31) as `darwin` made Android bootloop, even after recovery Format data twice, `fastboot erase
  metadata` and `fastboot -w`. What worked: keep `cust`, shrink userdata, add `darwin` as a new entry (#33, APFS
  type GUID) and grow the GPT entry table from 32 to 64 entries (the first 32 were full). Root cause never found.
  - Before touching a GPT save both copies and a known-good full-GPT image. Rollback is
    `fastboot flash partition:0 <both-gpt.bin>`; the ABL only re-reads the GPT after `fastboot reboot bootloader`.
  - Ask the user first: it wipes data, switches USB debugging off and the KernelSU shell must be re-granted.
  - davinci: backups in `davinci-data/gpt-backup/`. Apollo used the same convention (root partition named
    `darwin`, never `userdata`).
- **Untested drivers say so, and start with a read-only "look" level.** Each new driver gets a mode that writes
  nothing (`touchscreen=-1`, `display_probe`, `adsp_step=N`, `venus=1..7` stepwise, loader `oem peek`), is off
  by default in bring-up kernels, and caps its outputs (torch channel 0 only, never flash mode, at most 300 mA;
  vibrator voltage and on-time caps). The commit says NOT RUN ON A PHONE and which model it was tested against:
  touch_gt9889 passed 22 scenarios on a chip model and the geni/pin problems still appeared only on the phone.
  Step-wise bring-ups (Venus: probe, power, TZ PAS 9, HFI queues, session, decode checked by CRC against ffmpeg)
  show which step fails; shut a block down only when its firmware cannot be running with a clock off.
- **Survey community forks of the same SoC before writing drivers.** A Pixel 4a fork (SM7150, same SoC:
  `lopro104/hakios_kernel_google_sunfish`, branch `sunfish-27`) had a618, WCN3990 Wi-Fi/mpss, rpmh, cmdpanel and
  `vtimer_intid`. Cherry-picking 16 commits (`-x`, e.g. 0aa0ca1c .. d6581ef9 on davinci-sm7150) replaced untested
  agent branches; all 21 A618 bring-up steps then passed on davinci within hours (logs/013009-run.log). Device
  values (zap region 55b6a986, speed bin) still had to be re-derived. Also look at
  phones of neighbouring SoCs (SDM845 audio/Wi-Fi, SM7125 audio board data, SM8150 torch).
- **Reviewing parallel agent work.** When agents write drivers in worktrees and the main session merges, they
  miss `kernel/patches` build.patch hunk counts when adding `.c` files, `include/board/*.h` declarations and
  feature-bit collisions (two branches on bit 24, moved to 25 and `features.md` regenerated, 556a91fe). Review
  caught a wrong GENI I2C clock (agent used `seN` labels, which are chip-wide numbers). Verify clocks from the DT
  node's `clocks` against `include/dt-bindings/clock/qcom,gcc-<soc>.h`.
- **Check that the file you edited is the one that is built.** Touch changes went into `inject26.c`, which is not
  compiled for Darwin 27 (`inj26.sh` builds `inject.c`), so the first measurements tested nothing (8bd53b2f).
  Build the real kernel after touching a driver, not only the host test (59530397). After an edit confirm the
  symbol is in the built binary (`strings`/`ldid`/a log line).
- **Loader `print()` knows few formats.** `%u` was printed as `u` and shifted every later argument; a `%s` then
  read a number as a pointer and the loader faulted, claiming the boot arguments were too long (4f984028).
  Separately, C's `%#0Nx` (any printf) prints a zero without `0x`: write `0x%0Mx` (`tools/lint` rejects it,
  6b44f589). If the loader dies with a misleading error right after a
  new log line, suspect the format string.
- **Workflow/subagent split.** For read-only audits use Sonnet readers and Opus skeptics; decide before
  launching and do not inherit the orchestrator model for a fleet. Sonnet first passes were wrong in ~40
  statements, so keep `audit-results.json` (unchecked) apart from `verify-results.json` (checked) and act only on
  the latter (`davinci-data/fps-audit-2026-12-03/`).

### Run scripts and queues

- **`pgrep -f` / `pkill -f` match your own command line** (the build item above is one case). It also bit run
  scripts: `pgrep -f 'bench run'` inside a command containing that string loops forever and leaves the phone on
  the loader screen (burn-in); `pgrep -f run-safe.sh` in a queue loop waits forever; `pkill -f run-safe.sh` or
  `pkill -f kernel/build.sh` kills the caller's own shell. Match with `ps -eo args | grep '^bash ...'` or marker
  files. End every run script with an unconditional `fastboot reboot`. Stop a background run with the tool's own
  stop (TaskStop), not `pkill -f`, then a separate `fastboot reboot`, and check the phone shows up within 30 s and
  is back in Android (memory notes davinci-runs-no-ask, feedback-fastboot-watchdog).
- **`while read ... done <<LIST` loses the list** because adb and fastboot read stdin. Use fd 3 for the list and
  `</dev/null` for the commands inside.
- **run-safe refuses to run while any build is running** (`kernel/build.sh`, `darwin/userland/*.sh`). A
  background build silently cancels queued runs unless the refusal message is printed, so print it.
- **Patch/diff traps.** Fuzzy `patch` leaves `.orig` files; `git diff` omits untracked files (`git add -N` first).
- **Long unattended queues.** Foreground commands stop at 10 min. Start the
  queue with `setsid nohup ... &` (cool-down wait per run, log file, `.done` marker) and wait in a FOREGROUND
  loop on the marker; never put a long cool-down and a run in one command (`davinci-data/run-cool.sh`,
  `run-queue.sh`, `RUN_SECS`).
  - Gate each run on temperature, not a fixed wait: battery <= 34 C (`dumpsys battery`, tenths) and hottest
    cpu*/gpu* thermal zone < 43 C (davinci values; 32/38 C was too strict, Android idles at ~38 C CPU after 3-4
    runs; ~11 min a run with cooling). Thermal state confounds results: compare runs at similar start temperature.
- **Fail closed on required args and stale state.** Costs of voided runs:
  1. Every iOS run needs `root_apfs=<darwin partition> ufs=2 ufs_write=1 var_store=1`, otherwise init cannot mount
     the system volume and powers off at ~24 s (looks like a loader fault, is not).
  2. The adb server goes stale ("no devices"): `adb kill-server` first.
  3. `arch/arm64/boot/dts/<dev>` in the kernel tree is a COPY: after editing the device repo run
     `tools/device.py update <dev>` and rebuild loader + kernel.
  4. Worktrees for A/B builds lack untracked `firmware/<dev>` and the dts copy: the kernel boots with "board: not
     one of the N this kernel knows", no GPU, void run (134323). Symlink them and make `build-image.sh` refuse
     without them (`davinci-data/tools/build-image.sh`, `davinci-data/tools/ab.sh`).
  5. The root26/small image sent each run holds the Metal plug-in, so plug-in changes need no flash write;
     jobs/daemon policy lives in the flash image and does.
- **A/B discipline.** ui_bench is noisy: the same config gave 30.7-42.4 fps over sessions and +-1-3 fps run to run.
  - Two or more runs per variant, old and new builds interleaved from pinned kernels (not sequentially across
    hours); discard void runs (e.g. frozen-home runs with steady 100 ms frames; unverified figures removed).
  - Confirm the bench opened the app it claims (check `com.apple.Preferences` launched): widgets moved the Settings
    icon to row 4, the old tap hit Games (it crashed) and steps 21-30/49-58 measured Spotlight's caret; runs before
    214930 are not comparable (tap fix a95b754a; settle and 100 ms press cf3879ed). A keep3-vs-keep7 A/B was
    confounded the same way.
  - "Frames in the window" (moving + gaps constant at 86-89 s) is fairer than fps. Press must last 100 ms and wait
    a second after Control Center's dismissal (run 220051 lost the tap). The five-finger exit gesture ended an
    unattended run at 57 s (`touch_exit=1` is opt-in now). Start video tests after 120 s; services are still settling.

## Logging pitfalls

- **printf vs IOLog.** In some kexts (e.g. MiniIOMobileFramebuffer) `printf` never reaches the run log; only
  `IOLog` does. If an expected line never appears, check this before concluding the code didn't run.
- **Periodic stats from a timer.** If a stats line hangs off a code path that only runs when a client
  registers for something, it may never print. Example: vsync stats that only started once a type-5 port
  was registered. Drive diagnostics from a timer (thread_call) of their own.
- **Daemon os_log.** RunningBoard/FrontBoard reasons (e.g. why an app got `0x8badf00d`) are in os_log only.
  Name the job in `OSLOG="com.apple.runningboardd"` (optionally `OSLOG_LEVEL=debug`) for `mkjobs.py`.
  The jobs live in the flash system image, so this needs an image rebuild.
- **Symbolication.** The shipped dyld cache is stripped. Stack dumps (`stacks=` boot-arg) give raw addresses
  plus the slide, so keep an unstripped cache copy or a symbolicator around before you need one.

- **Kernel msgbuf wraps in full Darwin runs.** Early boot lines vanish: use a short `root.img` run
  (`BENCH_RAMDISK=root.img`) for early kernel lines, or `msgbuf=1048576` (loader returns ~2 MB max). Debug os_log
  (runningboardd debug, chronod) floods the 96 KB kept buffer in 40-60 s and lines without `\n` run together;
  waitprof got its own 640 KB buffer (555f6fb3). Stat lines from sandboxed processes need routing (GPU selector
  0x80 into the kernel log). `hakios_tl` cuts a line at 192 characters. Hot-path logging (per-lookup, per-FastRPC
  request) belongs behind a trace flag; polling debug switch files with `fopen` from the draw thread showed up
  as render-thread cost in waitstack (`metal_files=1` now). Panic text can double when console_write and PE_kputc
  both fire (cosmetic).
- **Diagnostics change what they measure.** `display_probe=2`'s table walk made SpringBoard take 77 s instead
  of 32 (do not combine with perf tests). The GPU busy-wait sampler leaked kernel VA and panicked at run end
  (`bindfs_pagein: ubc_upl_map() failed`). Waitprof's first version panicked (mutex under spin lock in the
  sampler thread). Do not wrap hundreds of SpringBoard methods for tracing: it hung SpringBoard at the Apple logo
  (reverted 16ddfa33). Sampler artifacts: "kernel_task 18% of P samples" and waitprof "runnable%" are inflated
  (prof.c, WP_MAXT=2), "GPU busy %" is commit-to-completion sum, not utilisation, and ongoing waits are logged only
  when they END (use the end-of-run stack snapshot). Clocks differ: the `tl:` (touch_lat) clock was uptime +
  24.49 s in run 000800 and + 24.30 s in run 005007, so the offset changes per run; work it out for each run and
  convert before correlating.
- **Verify the knob you tuned is read and built.** Several experiments were no-ops: `amp_spill/free/wake` (edges
  never set up; `amp_spill` never even parsed), `ca_vbl=1` (inert on iOS 27: no CA_FORCE_TIMER in the cache), touch
  fixes in `inject26.c` (see above), `metal_draw_time` (8 draws, 0 us). A plug-in built without
  `HAKIOS_METAL_CHIP=618` reported "no device: chip ID 0x6010800" and drew everything on the CPU ("lag much
  worse"); the plug-in out dir is shared between CHIP values and make does not notice the flag (since bac86609
  `out/ios/chip` records it; else `rm -rf components/metal/plugin/out/ios`). Rule: every boot-arg logs a line when
  parsed/active; check the built binary before attributing a result.
- **Silent fallbacks hide misconfiguration: every optional path logs why it was skipped, image builds fail
  loudly.** Examples: data-volume template missing so `var_apfs=1` fell back to a memory /var (b20f5b53; the
  template was 8 GiB where the Pixel's window is 12 GiB, `VAR_APFS_BLOCKS`); per-user Metal caches falling back
  to /var/tmp (0e2c3c83); HFS housekeeping that ran only for HFS (3e7282b2); a failed mkapfs not failing the build
  (bcf92ecf). Same for caps: an uber-shader pipeline kept 64 programs and 1472 draws went the slow path (run
  231748); raising it to 1024 gave 1537 -> 189 uber draws. Log fallbacks by reason.

## Debugging methods

- **Film the panel when the recorder cannot show the glitch.** The frame recorder copies the surface after the
  fence, so it never saw writes made after the flip; only a phone-camera video did. Then log each GPU write
  against the display's flip/release times (`MiniIOMobileFramebufferSinceFlipUs`, `MiniIOSurfaceSuspects` in
  `BoardGPU.cpp`; run 152109).
- **Refuted causes, check these first and move on.** Display underrun counter (`TE_INTF_UNDERRUNS` stayed 0);
  CoreAnimation `waitUntilScheduled`/deferred commit as the stutter source (never triggered in the audit; it was
  made to wait later for the tearing fix, `metal_sched_wait`). An xnu 26 kernel under iOS 27 userland is not the
  stutter source either: version-mismatch refusals were boot-only (unverified here: `work_interval_ctl` ops 6-8
  return ENOTSUP to non-CoreAudio clients at ~1 us; public latest xnu is 12377.121.6, no 27 tag).
- **Cheap evidence of a leak is not the cause of the stutter.** Method that found a 1.4 GB leak in ~1 h: memtags
  per VM_KERN_MEMORY tag (IOKIT 68 -> 1684 MB) -> iokit line -> gem ledger (GPU BO frees did not unwire) -> IOLib
  counters -> per-call-site scope (HKAllocScope): IOSurface create netted 639 MB over 946 calls (fix 135e8a4b).
  Fixing it left the benchmark at 26.1 fps. Keep a `mem:` line in every run anyway.
- **Measure which hop.** Hop-by-hop timing localised slow command buffers: 63% waiting before/after the passes,
  RING->CORE START 0-130 ms, IRQ->waiter wake 7-40 ms; GPU busy-wait sampling later showed hitches were real GPU
  work. Refuted (do not retry): lost WPTR kicks, memory cap, tiling off, clear2d for fps, UBWC fp16, split draws,
  `metal_inflight=2`, pass_sync, glass LOD, null textures (glass ALU is the cost, not fetch), forced Reduce
  Transparency, sysmem. Limiters at different times: GPU in Control Center (18-35 ms/frame), SpringBoard CPU
  257-567 ms per CC open, frame-rate requests (`dl_max`).
- **Two profilers can disagree; check with a second tool.** The kernel profiler put 15-25% of backboardd user time
  in dyld text while `dyldcount=1` saw ~0 dladdr calls. Real cause: libEDR's retry loop (~1500 threads in dyld)
  with no EDR service. `edrstub=1` did not help (calls from inside the shared cache are not interposed);
  `edrserver=1` did (6 threads, backboardd CPU halved; bce31d60, 38e15efe, run 194754). Build root26 with
  `EDRSERVER=1` AND set the boot-arg: a mismatch gives 40 s stalls.
- **Waitstack/plug-in traps.** Waitstack counts a thread busy for 25 ticks (~60 ms) after it last ran and cannot
  tell in-kernel work from blocking. Keep the exact plug-in binary with each run (offsets from another build are
  meaningless). The `ios27/dyld` image (not `dyld-strip`) has the `.symbols` file. A sampler must outrank what it
  samples: at priority 31 it ran only once the render thread at 54 stopped (25 hits in 22000 samples while ps
  showed 83% of a core).
- **Cost model for GMEM scenes (A618).** ~0.7 us per draw per tile, so tile count matters (56 tiles at 16 B/px
  memoryless, 28 at 8 B/px; rows aligned down to 32, GMEM 496 KB, binW 832). Plug-in CPU per draw: A76 28-50 us,
  A55 80-285 us (3-6x). Test whether cutting the hypothesised resource moves the headline: clear2d cut GPU pass
  time 40% with unchanged fps.

## Bring-up and firmware

- **Early bring-up without a screen.** (1) Timing probe: fastboot-boot -> adb-back time (plain reboot = 15 s) with
  busy-wait probes in shim/SEC/DXE stages shows how far the image gets. (2) Android ramoops/pstore survives
  resets: the kernel copies its console there (`bootlog=`, `bootlog-reset=N`; apollo 0xB0000000, 2 MiB), read
  `/sys/fs/pstore/console-ramoops-0`. (3) A DXE driver stores a marker to a fixed RAM address (0x9FFF7000) in its
  failure branches, read with loader `oem fwlog` (found the UFSDxe failure). Use RELEASE, not DEBUG, UEFI (DEBUG
  crashed in DXE). A watchdog armed at ExitBootServices gives a self-resetting ~45 s cycle. SM7150 has no Gunyah
  watchdog (SMCs return -1), so hangs need a 15 s power hold: check which watchdog the SoC has.
- **Sibling-device firmware choices break the new device.** From phoenix (Poco X2): Silicium's UFSDxe patch hung,
  its HALIOMMU patch left no USB SMMU context, PILDxe reset at end of DXE; stock UFSDxe reached BDS. Later the
  loader saw 0 Block I/O: the sibling's ConfigurationMapLib `EnableUfsIOC=1` (HALIOMMU attach returns 0x18 when
  IOC disagrees with the IORT coherency of `\_SB_.UFS0`). Setting 0 gave 6 units / 101 partitions. Diff the
  sibling's config map against the target's stock `uefiplat.cfg` and bisect each driver patch (hakios-davinci
  make-binaries.py; hakios-davinci 6095e1e).
- **"Hard-coded for the first SoC" constants.** The virtual timer INTID 27 (PPI 11) was wrong for SM7150 (PPI 3 =
  INTID 19): boot ran to bsd_init with not one tick, hung in the first timed wait (root wait). Read the third
  interrupt of the vendor `arm,armv8-timer` node; set `platform { timer-intid }` (c735612f) or `vtimer_intid`
  (0aa0ca1c). "Hangs after the last early print with no tick" = suspect this first. Also check: wdt, pm key PON
  (board tool picked PM6150L 0x408, correct PM6150 SID0 0x008), TLMM base (below), clock tables. Auto-generated
  board data (`boards.py new`) is a first guess only (1069dc73).
- **Check the real bootloader state; get root through Android.** Props said LOCKED (ro.boot.flash.locked=1) but
  the custom ROM spoofs them; check with fastboot, not getprop. Recovery was production (no adb root); KernelSU
  gave `adb shell su` for xbl, GPT and firmware dumps. Harvest traps: `find -xdev` skips /vendor; `fdtoverlay`
  fails BADOVERLAY, so build phone.dts from kernel source and merge base + overlay (dtbo_idx); the live FDT
  confirms board-id.
- **RAM window and payload placement.** The UEFI map split free RAM at the 64 MB XNU payload reserve (0xF0000000),
  leaving a ~4.2 GB window for a 4.29 GB pruned image. Moving `PAYLOAD_BASE` to the top of RAM (0x1F8C00000;
  memory map + shim + loader `-DPAYLOAD_BASE`) gave 5471 MB (hakios-davinci a0bb442). Large payloads fail: 117 MB
  with 91 MB of modem firmware gave "upload failed" (apollo's 119 MB boot image uploaded fine; a 194 MiB ABL stall
  is unverified), so read firmware from the
  phone's own partition (FAT16 modem reader). Kernel RAM must not contain driver-owned fixed addresses: RMTFS
  0xfde01000 was inside it until the loader carved a 128 MB `lowdma` at the window start (09576816).
- **No-PAC iOS 27 kernel on a PAC-less core (apollo; UniXNU-apollo branch `ios27`, d3802fa, 9a3b8b7).**
  - Static rewrite must cover all sections of executable non-`__TEXT` segments and the whole top-level
    `__TEXT_EXEC` (an unflagged `__KLD,__text` was skipped; arm_init hung).
  - Kernel member cpusubtype must equal the collection's 0xC0000002 or DarwinBoot says "Load error".
  - The prelink needs a symbol-bearing reference (macOS KDK `kernel.release.t8142`); Linux-built references leave
    40 missing + 1000 stubbed targets (panic "original component called an unmapped kernel function"); use `--pins`.
  - Boot-args `use_contiguous_hint=0` (assert arm_vm_init.c:1108), `owned_memory_size=0x100000000` (default
    window ~1 GB); `CONFIG_XNU_DT_PANIC_REGION=y` (xnu-8796 PLATFORM_PANIC_LOG_PADDR hung PE_create_console).
  - Shared cache rewrite is code-only (20869 PAC-looking data words sit in exec mappings); the cache pager must
    read only image headers (scanning 5 GB took 140 s).
  - If firmware already maps the UFS SMMU streams (stage 1 off, sctlr=e0), reuse them with no SMMU writes; probe
    read-only first.

## Qualcomm SoC specifics

### Pins, memory and low-level plumbing

- **TLMM can be tiled.** SM7150 keeps GPIOs in three tiles (WEST 0x100000, NORTH 0x500000, SOUTH 0x900000 from
  0x03400000, `pinctrl-sdmmagpie.c`); one base cannot address them and every pin access would hit the wrong
  registers (the board tool picked LPI 0x62b40000). Route all pin access through one helper (`hakios_tlmm_offset`;
  1069dc73, `pins { tlmm-tiles, tlmm-tile-of }`). Check the vendor `pinctrl-<soc>.c` for tile offsets first.
- **Firmware leaves I2C/SPI pins as GPIOs.** The first GENI transfer failed because davinci's firmware leaves
  gpio6/7 at function 0; set the Android active state (qup11 = function 1, 2 mA, no pull) while the engine is the
  bus and give the pins back at power_off/run end. The DT label number (`qupv3_se7`) is the chip-wide engine
  number: derive WRAPPER/ENGINE from the node address and the se-clk name (`GCC_QUPV3_WRAP1_S1_CLK`). Keep a
  bit-bang fallback (`gt9889_geni=0`) to tell bus from chip (d75939f6, 7353719b, 216c2ff9).
- **Memory below 4 GB.** (1) Write-combined maps of SMEM/modem memory came out Device-GRE and bzero's DC ZVA took
  "Unaligned kernel data abort": map low DRAM Normal non-cacheable (f179b3e3; sunfish 5589b72a). (2) On the Pixel
  4a all kernel memory is above 4 GB, so the display pipe's 32-bit fetch could not reach flip buffers or scan-out
  surfaces and every frame was copied (7-12 ms): take them from the loader's `lowdma` pool (c892757f). (3)
  `hakios_lowdma_take` moved its top without a lock while flip buffers, SMMU tables and Venus queues all take from
  it: two takes got the same memory; now CAS and logged (efcf62b9). Check where RAM is, what 32-bit DMA masters
  reach, who draws.
- **Touch controller may need the vendor config package from the Android kernel.** GT9889 answered at I2C 0x5d
  but never scanned: it needed the config built into the vendor kernel
  (`firmware/goodix_gt9886_cfg_f10.bin.ihex`, convert `llvm-objcopy -I ihex -O binary`), not on any filesystem.
  Two packages by sensor_id (chip reports it at 0x4541), 784 cfg bytes; an ESD tick (0x30f3) after reset and
  periodically; optional doze handshake (0x30F0<-0xAA / 0x3100==0xBB). Polling a dozing chip returned NAKs/garbage
  (3b3b.., a4a4..) on both GENI and bit-bang. Ask: where does the vendor kernel get its config blobs and what
  ESD/doze protocol does it run (65093f46, a19135be, d75939f6).

### TLMM GPIO interrupts (touch IRQ)

- **INTR_CFG target field.** It routes a GPIO's interrupt to the apps processor (KPSS), and the value differs
  per SoC. sdmmagpie / SM7150 uses `intr_target_kpss_val = 3` at bit 5, where later SoCs use 4.
  - With the wrong value, edges still latch in INTR_STATUS (raw status works) but no interrupt is
    ever delivered.
  - Take the exact fields from the vendor kernel's `pinctrl-<soc>.c` PINGROUP macro: target bit/value,
    enable, polarity, detection bits, raw status bit, dir_conn.
- **Summary interrupt.** It is level-triggered. In the handler, only mask, count and wake the thread.
  The thread clears the sticky latch before each read and unmasks before it sleeps; that way no edge is
  lost in the window between reading and clearing.
- **Keep a latch-polling fallback.** If an interrupt doesn't come, read anyway, so touch can never be lost.
- **Latency.** Once interrupts work, latency is dominated by the I2C read: about 0.56 ms for a GT9889
  report at 400 kHz. To go lower, read fewer bytes.

### Display (command-mode DSI panel, MDP/DPU)

- **Tear check math.** `vsync_count = vsync_clk / (fps * vtotal)` is clocks **per line**. On davinci that is
  19.2 MHz / (60 × 2488) = 128.
- **Before `set_tear_on`.** The tear-check line counter reads 0 until the panel has been sent `set_tear_on`
  (DCS 0x35), so don't judge TE before that.
- **TE pin.** It needs the `mdp_vsync` pin function. On davinci that is gpio10, function 1.
- **Where the tear check lives (SDE 5.x).** On SDE 5.x (davinci hw rev 0x50020000) the tear check is in the
  **INTF** block, not the ping-pong block. Programming PP0's tear check was why TE "never arrived".
  - On davinci: INTF1 at 0xae6b800, tear check at +0x280 (VSYNC_SEL 0x280, CHECK_EN 0x284,
    SYNC_CONFIG_VSYNC 0x288 with the TE-connect bit 20, HEIGHT 0x28C, LINE_COUNT 0x2B0,
    AUTOREFRESH_CONFIG 0x2B4).
  - The RD_PTR interrupt is in the MDP interrupt block at mdp+0x6e800, bit 2 (SPI 83).
  - Result: 301 interrupts in 5 s, period 16.65 ms.
- **Zero-copy scanout** (the panel fetches the window server's surface directly). Copy Qualcomm's per-frame
  kickoff exactly (sde_encoder_phys_cmd); guessing it gave missed flips and a glitchy screen. The sequence:
  1. Disconnect TE (clear bit 20 of SYNC_CONFIG_VSYNC).
  2. Turn autorefresh off.
  3. Poll LINE_COUNT until it is outside (0, vdisplay).
  4. Reconnect TE and write CTL_FLUSH.
  5. Turn autorefresh back on. No CTL_START.

  Result: 0 missed flips, 2.6 ms from flip to the panel taking it.
  - Release the old surface only once the flush is taken.
  - Drop a frame if the previous flip hasn't settled.
  - Fall back to the copy ring after repeated misses.
- **Display fetch QoS.** The bootloader leaves the splash pipe's QoS settings, sized for an unscaled splash.
  Program them yourself, as `sde_plane.c` does, from the SoC's `-sde.dtsi`:
  - creq LUT, danger/safe LUTs, QOS_CTRL and CDP for the scanout SSPP;
  - the VBIF RT remap levels.

  davinci uses VIG0 at mdp+0x5000 and VBIF at mdp+0xb0000 (adreno.c `scanout_qos_program`, `fb_qos=0`
  turns it off). Untested on the phone at the time of writing.
- **iOS 27 backboardd and vsync.** It does not ask IOMobileFramebuffer for vsync (type 5). CoreAnimation
  runs its own display timer. backboardd registers notification ports for:
  - type 7: `IOMobileFramebufferRelbufInfo`, a display id and two mach timestamps, consumed by a
    condition-variable waiter in QuartzCore;
  - type 9: ReqDCPReset.

  The driver must accept type numbers up to at least 9. It used to refuse 9 with `kIOReturnBadArgument`.
  The Enable*Notifications type map from the iOS 27 IOMobileFramebuffer:
  HotPlug 0, Power 1, CRC 4, VSync 5, NeedSwap 6, ReqDCPReset 9, GenlockError 11.

- **Correction to "Display fetch QoS" above: it was tested and gave garbage.** Programming the dtsi QoS values
  (creq/danger/safe LUTs, VBIF remap) put garbage on the panel; `fb_qos=0` (off) is the default (6c9c3670,
  programming added in 1b8fb22b). Copy-pasted dtsi QoS tables are unverified: compare with the registers the
  bootloader left (`display_probe`) and A/B with a person watching.
- **Scaler (QSEED3) must be programmed fully or the screen is black.** Giving it only the step values and enable
  bit gave black; program as Linux `dpu_hw_setup_scaler3` (in/out sizes, preload 0x03040304, phases 0, op =
  1|3<<16|1<<14 bilinear; edge filter without LUT = black) (463606b1).
- **Direct scanout needs client GPU writes ordered after the panel releases the buffer.** With `fb_scanout=2`
  backboardd submitted GPU work drawing into the surface still on the panel (or the previous one) 12-54 ms after
  its flip, mostly in app launch and the app switcher: torn frames, black stair-step bands, black area with
  `metal_gmem_clear2d=1`. The scripted bench showed 0 hits; only hands-on bursts did. Rule: make the driver hold
  a submission that writes a held surface until the display releases it, with timeout and counter.
  - davinci: `gpu_scanout_wait=2`, 50 ms limit; 13-65 waits per 5 s, 3-6 ms average, 23 ms max, 0 timeouts;
    wait-only run 152846 51.8 fps against a best of 52.8 (noise). Default since run 152109 (also 152846); counters
    in the 5 s `HakiosGPU: scanout:` line; `drivers/iokit/BoardGPU.cpp` (comment near line 89,
    `MiniIOMobileFramebufferScanoutHolds`).
  - Do NOT hold swap completion until release: it deadlocked CoreAnimation pacing (CA waits the latest swap
    completion); use an IOSurface use-count (0faea420, reverted 0c67270b). Ring-copy mode (3 kernel buffers, ~3 ms
    memcpy) was the glitch-free fallback.
- **Contiguous scan-out memory must be reserved up front.** Surfaces must be physically contiguous below 4 GB
  (display SMMU context SCTLR 0xe0 = stage 1 off). Asking per surface failed: a third came in pieces and frames
  alternated fetch/copy (afa0d568); the wallpaper poster took the pieces (9a0deff4); six and then ten pieces were
  needed because backboardd makes more display-sized surfaces than its swap chain (6e608419, 3a904db1). Take the
  pieces (6 MB each) at start, give them only to the window server, size from a measured run, print a line when
  none is left. Gate scan-out on the display registers being up, not a "display-scan" feature (INTF counters stand
  still on a command-mode panel, 3086c621).
- **DPU 5: autorefresh belongs to the INTF; a dark panel in autorefresh burns 600 mA overnight.** With brightness 0
  the INTF kept reading the framebuffer (Pixel 4a: 600 mA, DDR 59 C). `panel_sleep=1` stops autorefresh (the INTF's
  from DPU 5 on, not the pingpong's) and sends display-off/enter-sleep; wake: exit sleep, 120 ms, display on,
  autorefresh, brightness (100-150 mA less on the 16.5 port). Wake the panel at run end for the loader. At
  EARLY_BOOT pingpongs can read "no tear check"; look again once clocks run (eda690cc, 3d795cc9, 7881a256).
- **Per-device UEFI leaves TE off and autorefresh unset; read the pipeline before writing it.** The Mi 9T's UEFI
  never turned TE on (line counter stood still): `set_tear_on` (DCS 0x35) had to go via a word-level DCS path from
  a stage after the DSI path is up (cmdpanel's early check ran too soon and said STILL; 932bca06, 167e3f0b), then
  mux the TE pin. Read-only probes first: `display_probe=2` walks SSPP/CTL/LM/PP/INTF/QSEED and the SMMU context;
  loader `oem peek ADDR` found the Pixel's scan-out pipe (VIG0 0xae05000, CTL_0 0xae02000) without starting a
  kernel. Pipe addresses differ per board.
- **Command-mode brightness.** Backlight is a DCS brightness write over DSI v2.3 command mode (level 300 dimmer
  than 600: msb-first byte order confirmed visually). The iOS slider appears only when the framebuffer service
  answers `copyPropertyForKey` `CBBrightnessControlAvailable` = true; Darwin 27 sets `DisplayBrightness` as a
  dictionary (`Brightness`, else its first number) (d6581ef9).

### Wi-Fi (WCN3990), RMTFS

- **RMTFS memory.** It needs a low DMA carve-out (the loader carves 128 MB: `lowdma`, `lowdma_mb`).
  Without it, the remote filesystem panics.
- **VHT80 rates.** Set up VHT80 and the rates properly. A wrong setup gave about 50 Mbit/s instead of the
  expected ~140+.

- **WLAN stack ordering and Darwin 27 request layouts.**
  1. `en0` and its registry entries must exist as the driver starts (link down), not when the firmware is ready
     90 s later: configd's namer and wifid look once; with en0 late no DHCP ran (78aba7c8).
  2. Darwin 27's ASSOCIATE request is 656 bytes (16.5: 592); fields from the key block on moved 4 bytes (version
     0x3c, length 0x40, kind 0x44, key 0x4c; ssid length 0x10 / bytes 0x14; auth kind 0xc, 8 = WPA2 passphrase),
     chosen by request size; a join at 16.5 offsets saw a 1-byte key of kind 32. Find moved fields with
     `assoc_map=1` (no SSID/key logged); `a80211_log=1` logs every request/answer.
  3. wifid takes the join result from ASSOC_DONE itself (540 bytes, ten 52-byte records, reason 0x210, result
     0x214), not from ASSOCIATE_RESULT; AUTH_TYPE WPA2 personal = 0x10.
  4. A pending join must break the station loop's 5 s pause or Settings reports failure. Scan results need the
     timestamp IO80211's ioctl path omits, else auto-join fails.
- **TZ PAS calls and DSP start-up (SM7150).** No IPCC: the ADSP is rung through the APCS mailbox (0x17c0000c;
  GLINK bit 24, SMP2P bit 26), nothing read back. The modem's PAS_MEM_SETUP failed until crypto-engine and memory
  bandwidth votes were sent between PAS calls (Linux `qcom_scm_bw_enable`). The PAS shutdown call never returns
  here (`mpss_no_shutdown=1`; `mpss_shutdown_after=40` did not help). Firmware, TFTP and board data come from the
  phone's modem partition (read-only FAT) with a per-board board-id name (`wlan_bdf`). Start the DSP on the event
  "modem started" (+5 s), not a fixed delay (d62f52b1, c3457abc, bc8d5531).
- **Bluetooth service must be published at the start of bring-up.** bluetoothd left with "No bluetooth on this
  device" because the WCN3990 was handed over a minute late; SpringBoard's BluetoothManager kept state 0 all boot
  (CC button greyed). Publish `bluetooth` when bring-up starts (withdraw if not handed over) and leave BlueTool's
  boot unanswered, not refused, until the kernel control exists (1510a128).

### CPU, caches (SM7150 / OSM SoCs)

- **Check the cache code runs on your SoC.** Our L3 and LLCC code was written for SC7280 (EPSS) and silently
  did nothing on SM7150 (OSM). If a feature is gated on the SoC, log a line when it is skipped.
- **The L3 clock on OSM SoCs.** It has its own OSM block 0x2000 before the cores' (davinci 0x18321000;
  `osm_l3_base` in `<soc>.dtsi`), with the same layout as the core groups: table at 0x110, 32 bytes a row,
  the wanted row at 0x920. `l3=1 l3_probe=1` raises it and measures a 2 MB pointer chase before and after.
  davinci: the bootloader leaves row 7 (1190 MHz). The top row (1459 MHz) cut the chase from 97.1 to 89.8 ns,
  so davinci raises it by default (`l3=0` leaves it alone).
- **LLCC slice IDs per SoC.** Take them from `llcc-<soc>.c`. sdmmagpie: cpuss 1 (512 KB), gpuhtw 11, gpu 12.
  - On the GPU side, A618 takes kgsl's CX_MISC path: SYSTEM_CACHE_CNTL_1 gets five 5-bit GPU SCIDs, with the
    HTW SCID at bit 25, and SYSTEM_CACHE_CNTL_0 = 3.
  - Off by default (`llcc=2` turns it on). On SM7325 the CPU slice made the pointer chase faster with no UI change.
    davinci (LLCC v1.1.2, 2 banks): 2 MB chase 93.5 -> 82.2 ns, nothing measurable from 3 MB up. Left off.
- **Governor (davinci).** `pm_gov=1` turns it on; it is OFF by default:
  - a 250 ms top-speed boost on touch;
  - otherwise 1.5x headroom over load, fast up and slow down;
  - a soft thermal cap from 60 C down to 75% of top (big cores) at the 70 C trip, combined with
    thermal.c's limiter by MIN.

  Measured with ui_bench, two pairs in both orders: on 36.7 / 38.7 fps with 101 / 79 frames over 100 ms;
  off 41.1 / 42.6 fps with 71 / 63; peak 66-69 C either way. It drops the small cores when the load falls,
  and the next animation starts on slow cores, which feels like lag. The heat is held by thermal.c's
  limiter, not by running slower. A load-only governor needs a frame signal (a boost on the start of
  an animation or a render-server wake) before it can match a fixed top frequency.

- **Thermal limiter must take the governor's top row, not the row read at init.** `thermal.c` read the group's
  perf_state at init after the governor had stepped it down, so limiting was broken or capped low forever. With
  `bootcpu=7` the loader keeps core 0 (spinning, serving flash reads); the 6-core little group has 5 kernel cores
  and is not governed by default (`gov_loader_group=1` with `gov_thermal=1` enables it). Check "asked" and "top
  row" in the thermal line once the governor is on (`thermal.c:232,275`, `cpufreq.c:546,583`; ported from sunfish
  f6577d24, not re-checked here).
- **Per-domain thermal (SM7150).** `thermal=2`: sensors A55 0x7e, A76 0x1f00, GPU 0x6000 (davinci ids); GPU capped
  at runtime through GMU DCVS steps 565->430->355->267->180 MHz (seen in a test with `th_gpu_trip=450`; board
  default trip 70 C) while the A76 was held back at 70.3 C (logs/121024-run.log, d160e5e7; the 59-72 C benchmark
  peaks are unverified). `park_busy=101` (small cores never return) gave 3-9 fps: two A76
  cores are too few. Per-core OSM DCVS (0xbc) needs every core's register voted; log the enable/control words.
  `batt_live=1` reads PM6150 QGauge.
- **Fuel-gauge coulomb count can drift to a dead battery.** On the Pixel 4a the count was corrected towards the
  open-circuit-voltage estimate only below 50 mA, never reached (650-800 mA all night): it said 20-26% at
  2.85-3.07 V and power cut with no warning. Pull towards the voltage estimate at every reading (1/48 under load,
  1/16 at rest, 1/4 under 10%) so iOS shuts down itself (f5f2d961, 4c9f57c5). After a long discharge compare iOS's
  percent with the voltage curve. Log the status byte of spurious power-key "presses".
- **System sleep (`syssleep=1`).** A core going to sleep must not disable all drivers' interrupts in the
  distributor (storage, screen, touch dead after wake, reset seconds later); acknowledge the timer interrupt in the
  sleep loop (under a hypervisor it stays pending, WFI ended ~10 million times a second); a woken core needs its GIC
  setup again; set processors' IOCPU state before registering and call `ml_cpu_init_completed()` once all run.
  Verified on redwood (not davinci): seven 60 s sleeps, no panic, clock within a second (8637bd1a, 299eb9c9,
  c1b05450).
- **Clock starting in 1970.** The network moved it 56 years at once and dasd kept a big core busy all boot. Start
  at the kernel's build time, raise in init to the newest time the volumes know (root, image, var_store save), never
  backwards or more than ten years past the build; read the PMIC RTC where present (5cfba6b0, 6d5139e9).
- **Video and sensors.**
  - VideoToolbox decoder: list `UsingHardwareAcceleratedVideoDecoder` in `copySupportedPropertyDictionary`;
    `VTRegisterVideoDecoderWithInfo` is (codec, info, create) (swapped args crashed videocodecd); follow iOS 27's
    object layout (base class version 1, decoder class version 4, pointers signed with address diversity and field
    discriminators); without temporal processing emit each frame before the decode call returns, in decode order
    (`HFI_PROPERTY_PARAM_VDEC_OUTPUT_ORDER 0x1203005` = DECODE; display order gave -12911 for B-frame streams).
  - The DSP streams a sensor only while a client asks (`MOTION_GET_WANT`): backboardd's services must tell the
    kernel which exist and their ReportInterval; restart `hakios-sensors` when its run ends; sensors arrive 99-140 s
    after boot (the DSP start is the long part). IOReportHub must exist or analyticsd crashes at rollover.

### GPU and Metal plug-in (Adreno 6xx)

- **Bring-up facts (A618).** Firmware (`a630_sqe.fw`, `a618_gmu.bin`, `a615_zap.*`) comes from the phone's
  vendor/modem partitions. TrustZone accepts the zap shader only with the device's own signature at the device's
  gpu_region (davinci 0x97f15000, Pixel 4a 0x98f95000; `adreno_zap_memory`; the Pixel default applies silently if
  forgotten). Speed bin (fuse 0x80) limits the clock (610 MHz, not 825; bin 146 up to 700). Replace completion
  polling with the fence IRQ (SPI 300): late-noticed fences gave 0.1-2 s commit->completion stalls; a per-fence
  waiter wake took IRQ->waiter from 3.7 s to 0.15 s. `gpu_prio=30` best; `metal_inflight=2` worse (21.9 fps). The
  plug-in must link arm64 (not arm64e) `IOS_ARCH` when only `ld64.lld` exists. LLVM 23 bitcode is refused by the
  AIR reader ("unsupported module record 20"): use LLVM 20's `llvm-as`.
- **GMU bring-up is not re-entrant.** A second GPU run in the same resident loader session fails at GMU boot
  (`fw_init_result` stays 0xbabeface): the first run left RSCC and PDC programmed (seq_busy 1, control_ack 1). It
  looked like a kernel-version difference. Reset the phone between GPU bring-up tests (674141b0).
- **Pre-A650 GMEM base is 1 MiB.** Framebuffer fetch reads via a TILE6_2 descriptor at GMEM base + bin place; base
  is 0 on A650-family and 1 MiB earlier (UCHE_GMEM_RANGE_MIN). Missing: black Liquid Glass (dock, search, folders)
  and the framebuffer-fetch probe checks failed (279 of 283 passed with it; 7c48c186 `kGmemBase`). Take chip tables
  (magic regs, icache, CCU count, GMEM, LPAC, tile alignment) from Mesa `freedreno_devices.h` for the chip id, not
  the previous chip.
- **Plug-in build flag was not a dependency.** A635 objects reused for CHIP=618: the phone refused them and drew in
  software with no obvious error (bac86609). Check which chip the objects are for and that the log says
  the device was accepted.
- **Appending to a clock table can change the default.** Adding 610 MHz as the last row made it the default (the
  default was "last row"); now index 5 (565 MHz), 610 on `adreno_speed=6` (b82b7ac7). Default by explicit
  index/name. On a bin-146 Pixel 4a a measured 699.996 MHz core changed no frame time (GPU wait ~12 ms at 565 and 700;
  7d349fdc).
- **Reference-driver comparison (KGSL/turnip/Mesa) before inventing tweaks.** Turnip has no WFI after each GMEM
  tile's stores: `metal_gmem_tile_wfi=0` +1.2 fps. Skipping loads/stores of bins with no primitive
  (VSC_STATE + CP_COND_REG_EXEC, `metal_gmem_skip_empty=1`) +2.4 fps, the largest in the table. The A6xx colour CCU
  is NOT coherent across attachment states (turnip `tu_cmd_buffer.h`), so per-pass CCU flushes cannot be dropped.
  No gain: GPU LLCC slice (`llcc=2`, slice 11, 256 KB), the a615 HWCG table on a618 (`gpu_hwcg`), GPU NAP via OOB
  DCVS (wakes 0.13-0.34 ms, `gpu_nap_ms`). Code: `components/metal/plugin/include/hakios-metal/command.hpp:244,250`,
  `drivers/board/adreno_a618.c:2134,2707`.
- **GMEM/pass tuning forms.** The no-wait fetch barrier (CACHE_INVALIDATE alone, Mesa `fd6_draw.cc`) gave 41.2 ->
  45.5 fps glitch-free (user watched; 65761d9c); dropping the in-stream invalidate too (`metal_gmem_off=64`)
  glitched home icons. Dirty-state encoding that skipped state looked right on the host (1795 -> 722 ns/draw) but
  glitched on the A618: group writes must follow HLSQ invalidate, in order, re-emitted at pass/bin boundaries.
  8-bit stand-ins for fp16 memoryless attachments (`metal_rt8=2`) gave +3 fps but a broken bottom half of blurred
  items, also in sysmem mode, so it is the format. clear2d (skip fill of clear-only DontCare attachments) cuts GPU
  pass time 40% with unchanged fps; the black-area glitch needed `pendingFill_` fixes.
  **GPU changes need a person watching** app switcher, Control Center open, Settings launch, home icons.
- **A "static group" optimisation lost draws; keep kill switches.** State-group caching made WidgetRenderer text
  vanish and the first app launch zoom from a corner; `metal_gmem_off` NoStatics fixed it every time. The model/host
  GPU drew identically both ways, so a passing fake GPU is no proof. Keep per-feature kill switches in
  boot-args/files, bisect on the phone, ship the feature off for the processes it breaks and say so (044aa095,
  a84c96de, 0cd34060).
- **Helper threads at default QoS starve.** The fence-waiter `std::thread` got no core for up to 350 ms in the CC
  close and delivered completions in a lump. Making it user-interactive: CC open 47.9 -> 57.7 fps, close 47.2 ->
  50.3, late completions 20 -> 0 (529d602e, 7a68b358 `metal_wprio`). Every frame-path thread (waiter,
  recorder, input, sampler) needs explicit QoS/priority.
- **Shader specialisation: compile in the draw.** `metal_specsync=3` (compile new content in the draw from the
  stage cache) cut uber draws 148 -> 6 and slow passes 12 -> 3 (run 010531, cd55ac36); folding at the first draw
  instead of at every pipeline's creation fixed its light-scene loss (41.9-44.5 vs 46.6 fps with specsync=0;
  81851d0f). See also the persistent shader cache below.
- **The window server never calls `presentDrawable`.** CoreAnimation renders to IOSurface-backed targets; fps lines
  show "0 presented". Plug-in hooks for counting or pacing must key on IOSurface-backed render targets.

## iOS userland on foreign hardware

- **EDR.** backboardd looks up `com.apple.libEDR.Notification`. If launchd holds the name but nobody
  serves it, CoreAnimation waits out libEDR's timeout (about 40 s) while holding the display lock.
  The result is one frame in 40 s. Either run a stub EDR server (`EDRSERVER=1`) or don't publish the name.
- **IOSurface memory.** Take surface memory only while a surface is in use and release it when unheld,
  or IOKit memory leaks steadily.
- **Flashlight.** Control Center needs `isAvailable` forced YES once the torch driver works.
- **Accessibility.** Reduce Transparency/Motion needed an AXS interpose and a local `notify_post`
  before they applied.
- **Touch input thread.** Real-time priority, about 62, plus a 2 ms poll while a finger is down.
  This made the biggest felt difference before interrupts worked.
- **Scheduling.** Use AMP with QoS-based placement (Edge-style `amp=1`). Pinning the render thread to the
  big cores was rejected; `amp_ui` was worse.
- **Settings white screen** (open, davinci). RunningBoard kills Preferences with `0x8badf00d`, and only
  Preferences. The main thread is idle in its runloop at the time, which suggests a missed scene or
  RunningBoard handshake. Still being diagnosed with runningboardd's os_log.
- **Icons rebuilt every boot** (open). The icon caches are saved and restored, yet the graphic icons are
  still re-rendered. The bursts of rendering from iconservicesagent line up with frame hitches.

- **Haptics and flashlight: hook at the engine level.** Flashlight: `deviceSupportsFlashlight` goes
  `+[AVFlashlight hasFlashlight]` -> `MGGetBoolAnswer('camera-flash')`, and `-[AVFlashlight init]` returns nil if
  false, so no client exists in cameracaptured (8002ee61: `libhakios-flash.dylib` interposes camera-flash when
  `/dev/hakios-torch` exists). Haptics: hooking public `UIImpactFeedbackGenerator` methods saw 0 pulses; hooking
  `_UIFeedback*Engine` works (SpringBoard `_UIFeedbackSystemSoundEngine`, Preferences
  `_UIFeedbackCoreHapticsHapticsOnlyEngine`). Perceived delay was UI hitches; kernel write->motor is 0.2 ms.
- **Scripted boots after a flash image change.** The first-boot Wallet alert blocks scripted taps; the code route is
  a SpringBoard hook answering `UNSAuthorizationAlertController` (`notif_ask=1`). Widgets arriving after first boot
  move icons, so fixed-coordinate taps change target between images: use a settle wait and a recorded check. An
  all-black window after resuming a backgrounded app (free memory 170 -> 63 MB) was seen once, unexplained (221137).

## iOS 27 userland expectations of the kernel

- **IOSurface protocol differs from 16.5.** Value headers are 12 bytes (was 8); with the 16.5 layout every
  `IOSurfaceSetValue` is refused and copies end in "IOCFUnserialize: syntax error". Bulk attachments: 22 fields in
  0x84 bytes at 0x34 of the shared page, request 0xa0 bytes (size/mask/surface at 0x88/0x90/0x98), trap 9 removes
  them; selector 54 / trap 8 = CoreVideo bridged keys; selector 58 and traps 11/12 = transactions, whose list must
  answer empty or the window server logs two faults a frame (~110/s with state dumps). `useCount` stays at 0x18.
  Detect the layout from the client's `structureOutputSize` (`returnSurface26`). A "w30r" surface made BGRA must
  keep the asked FourCC in `HakiosAskedPixelFormat` or VideoToolbox reads alpha from padding (transparent
  pictures). Plane extended pixels order: right, bottom, left, top. Implemented as `surf_ios27` (off by default
  until its own A/B: 52.3 vs 51.5-51.9, noise; `MiniIOSurface.cpp:118-120`; a1818701, 6d8bd80c, 62ea1ba8).
- **Report the volume attributes user space trims its requests to; give every volume its own `st_dev`.**
  CoreServicesInternal trims `getattrlist` to the root volume's `ATTR_VOL_ATTRIBUTES`; the read-only APFS volume
  omitted CRTIME/ACCTIME though getattr returned them: every NSURL resource flag read 0, no boot volume, Files
  crashed (0db9caf3). `/` and `/hakios/fw` shared st_dev 0x200000f and coreservicesd's FileIDTree aborted ("volume
  for device id already exists"): no LaunchServices, no wallpaper (0d4f8d19). Check getattrlist capabilities and
  fsid uniqueness when LaunchServices/Files/coreservicesd misbehave.
- **Properties/services iOS 27 waits for forever.** Haptics: audiomxd starts its haptic server only if an IOKit
  service of class `AHSFirmwareReadyNotifier` exists (CoreHaptics error 4099 otherwise) and needs the IPSW's audio
  tunings (`Library/Audio/Tunings/N104`, `n104_actuator_general`) kept in the pruned image. Orientation: the HID
  event alone rotated nothing; tell BKOrientationManager directly (a virtual HID service crashed backboardd via
  CoreMotion on one device, a sensor-page HID service on another). `MobileTimerFlags/core_data` must be ON
  (MTTimerStorage error 4). Find what a daemon waits on with hakios-oslog / waitprof (9030262f, 3ea20b0b, ef63ddb8).
- **Firmware paths differ on 27.** The firmware container is mounted over `/hakios/fw` before the amplifiers
  start, so the 16.5 path never reached the RAM disk and cs35l41 ran unprotected at lowest gain; read from the boot
  image's `fw/` (53d977bd). Ask which mount is visible at that boot time on 27.
- **Hardware-less and crash-looping daemons: deny by whole label.** mediaanalysisd, SafariBookmarksSyncAgent
  (thermal hold, 15-process crash loop), sharingd, Find My, nearbyd, vmd, WirelessRadioManager, wirelessinsightsd,
  fileindexerd, icloudmailagent, searchpartyd, audioaccessoryd, carkitd are cut in `userland/userland/mkjobs.py`
  DENY (davinci; ranked by CPU/min, logs/124355-run.log per the mkjobs.py comment: backboardd 79 s, SpringBoard 52,
  iconservicesagent ~45, chronod 24).
  - A bare `sharingd` also took activitysharingd/devicesharingd (7bc0a30a). The list did not apply to Darwin 27
    images because `DARWIN_FW` is unset there (7f19ecf6). Unverified: `jetsamproperties` denied makes runningboardd
    report "Unable to load jetsam database". Respawn throttles for bluetoothd/spaceattributiond were reverted
    (2ad620b0; reason unverified: holding callers' messages reproduces the freeze). Quiet_background
    Nice/LowPriorityIO for biomed, healthd, dasd.
  - Jobs live in the FLASH image (rebuild + darwin write, ask the user); run `mkjobs` from bash (`$JOBS` splitting
    fails in zsh); `root26-darwin.sh` post-processes jobs (removes ScreenTimeAgent/airplayd/PerfPowerServices):
    derive new sets from `ios27/jobs26`.
  - Sandbox: a process with no container must get ENOENT, not success with an untouched buffer (SafariBookmarks
    aborted on a nil path); an extension with no container gets its HOME (PlugInKit, document picker). lsd,
    installd, pkd, fileproviderd, containermanagerd have 12-16 MB jetsam limits and die building the LaunchServices
    DB: apply a 128 MB floor (167fb480, 932918cb).
- **Image pruning removes things apps abort without.** Missing `.mlmodelc` files made Spotlight's ranker abort on a
  nil path (kept, 75 MB; 4bb0d615); `/Library/Ringtones` needed a copy on the data volume (3ef2c5cf);
  AppPlaceholders must go to flash or gallery posters show "Get". After pruning open home search, wallpaper
  gallery, Files, Settings and a widget.
- **Hooks that wait on a daemon that never answers must fail fast.** App Store "Loading..." took 30 s (AMS wants a
  Private Access Token, networkserviceproxy never answers): fail the fetcher at once (ea3a10b7). locationd waited
  on a fairplayd that never answered and every client hung: fail like Apple's own failure path (a8cd36cf). A hook
  in dyld's add-image callback must not look up Swift classes (a miss scans every image's type records under
  dyld's loader lock; with a second thread in libsystem_trace setup it deadlocked jetpackassetd before main(),
  705f1f1e). A hook calling AMS's lookup recursively killed appstored at the stack guard (3b43821d). Read stuck
  daemons' thread stacks at run end.
- **Idle display links defeat measurement and smoothness.** SpringBoard's AnimationKit spring link requests 20..120
  Hz preferring 30 (`setPreferredFrameRateRange`, AnimationKit+0x1d3b8/+0x2b21c): swipes settled at 30 Hz with the
  GPU idle (113 of 156 late frames, run 000800). `dl_max=2` (inject_sb.c `set_range`) drops ranges that prefer <60
  with max >=60: ui_bench 48.6 -> 52.8 fps, swipes 56.5/54.4, 1% low 11.3 (run 005007, 9aa12b86). iOS 27 assumes
  ProMotion-style negotiation on a 60 Hz panel: clamp requests rather than blaming the renderer; `frame_rates.c`
  logs requested rates per step. A hardware keyboard (BT controller) makes UIKit's focus system move focus through
  the home screen and stall it (`sb_focus`, e85a4a8b).
- **Correction to "Remaining stutter" below: the 100 ms multiples were idle 10 Hz commits, not a timed wait.** The
  read-only audit refuted the type-7 waiter theory: ui_bench counted idle commits at exactly 10 Hz (every 6th tick
  of CA's 60.000 Hz clock) as moving 100 ms frames, deflating fps by ~4. Source: SpringBoard's Clock icon seconds
  hand (`-[SBHClockApplicationIconImageView _resetDisplayLink]`); `sb_sweep=0` left 1 tick instead of 95 (905ad85e;
  `fps-audit-2026-12-03/verify-results.json`). Count idle-tick sources in the app layer before chasing a periodic
  hitch and exclude them in the metric.

## Storage and /var

- **Kernel-mapped writable pages look dirty forever.** `buf_map()` maps a UPL writable and the arm pmap marks every
  kernel-mapped writable page modified, so pages of a push/pageout came back dirty from their own I/O and were
  rewritten at every 1 s commit: 450 MB/min idle (LaunchServices, icon and Metal caches), SQLite checkpoints of 3-7
  s, widget extensions killed by RunningBoard. Fix: map read-only for writes (`buf_map_range_with_prot`
  VM_PROT_READ): 35 MB/min (f9f5e890). Found with per-file write counters (`kern.apfs_rw`). Also: a push at close
  cost ~87 ms per close (938af035; counters b6697245); loader writes without flush/read-back (`BLOCK_OP_WRITE_FAST`
  + FLUSH on `DKIOCSYNCHRONIZE`) saved ~4 ms a request (4817985e, sunfish). Check idle write MB/s on any new
  storage driver.
- **var_store: what to keep and skip, and wait by progress.**
  - Keep: launch closures (`db/dyld`, `Caches/com.apple.dyld`) and SplashBoard snapshots (else white-screen
    launches, f7f8f760); ACLs, saved as `com.hakios.acl` and restored by `chmod_extended` (installcoordinationd
    aborted EACCES, 3c32b48c); LaunchServices store and icon caches only while the image id matches (f29a7bf1). An
    image without an id is identified by inode/size/time of `SystemVersion.plist` and `/Applications`, else
    LaunchServices rebuilds and icons stay blank (59c8fd0d).
  - Skip: dirs_cleaner temp roots (random name per boot; 23 kept = 485 MB), `mobile/tmp`, chronod's state
    (restored, it left SpringBoard at the boot logo; found by halves with `var_store_skip`), the keychain unless
    asked. The dirs_cleaner skip took the save from 627 MB / 37 s to 409 MB / 22.7 s (c58dff83). /var is a ~800 MB
    wired ramfs, so its content costs RAM (free 70-170 MB).
  - Saver: a 322 MB volume takes 15-20 s via the loader and a fixed 20 s timeout gave up mid-write, so generation
    4 was restored at every boot ("saver did not answer in 20000 ms", run 142858). Wait by progress (idle
    limit 20 s, total 70 s; c3d64a90). Check the save result in every run log.
- **The shader cache must persist per user and survive rebuilds.** Only root's backboardd had a persistent cache;
  SpringBoard/iconservicesagent (mobile) fell back to /var/tmp and recompiled every boot (~45 s CPU). Init creates
  `/private/var/db/hakios-metal-caches` (01777) with a per-uid subdir (0e2c3c83). The key hashed the whole
  `compiler.cpp` + headers, so any plug-in rebuild wiped it (280 stages = 103 s CPU, slowest pipeline 17.5 s): use an
  explicit `kCompilerVersion` (8b5b6ae3). It helps only if the var_store save succeeds, from the second boot.
- **chronod crashes on a fresh /var.** It aborted in `query_displays` before backboardd enabled out-of-process
  display observation; `libhakios-chronod.dylib` waits for the notify key `com.hakios.windowserver.displays-open`
  (9b2b90d4). Widgets stayed white because `getTimelines` was watchdogged (CHSErrorDomain 1001, extension SIGKILLed,
  28-31 kills/boot) with CPU-starved main threads; scheduler edges fixed most.

## Performance: where the time went (davinci)

- **Not the bottlenecks** (all measured):
  - memory bandwidth (~11 GB/s);
  - swap: already asynchronous, with a two-slot queue and a presenter thread;
  - GPU clock knobs;
  - the uber shader size.
- **What raised the scripted benchmark:**
  - input-thread fixes: real-time priority, the 2 ms poll, then interrupt-driven touch;
  - removing the EDR stall;
  - the IOSurface leak fix.

  The scripted benchmark (`ui_bench=2`) went from about 27–32 fps to 40 fps.
- **Remaining stutter.** It is in long frames, not the average: the 1% low is about 6 fps.
  - The hitch durations cluster at exact multiples of 100 ms, both with and without the TE changes.
    That points at a 100 ms timed wait somewhere in CA or its clients.
  - No such wait exists in our kernel or Metal plug-in. The GPU fence waits are 2 ms or 200 µs; the swap
    queue wait is 700 ms.
  - First suspect: the type-7 RelbufInfo condition-variable waiter in QuartzCore.
- **Read the pauses, not just the fps.** The ui_bench fps figure leaves out every gap of 250 ms or more.
  Two variants that looked best (8-bit render targets, GPU 610 MHz) had 11-13 s freezes hidden from the
  average. Always report the "gaps of 250 ms or more" total and the longest gap next to the fps.
- **Per step, and without the idle 10 Hz commits.** The ui_bench window also prints "ui_bench step N: ..."
  (N is rwtouch's "ui_bench: step N", passed as the state of the notification com.hakios.ui_bench.step), a
  "frame pacing (ui_bench window, ticks left out)" line (a tick is a frame 100 ms +-1.5 ms after the one
  before: the idle display link, which the older pacing line counts as a moving frame) and the frames one
  by one in 0.1 ms ("ui_bench frames, step N" lines, at most 6000). Hitches are frames of 100.0 ms or more.
- **Visual checks for "free" GPU savings.** 8-bit stand-ins for 16-bit float render targets (`metal_rt8=2`)
  and a coarser glass blur level (`metal_glass_lod=4`) together gave Liquid Glass a black backdrop. The
  benchmark can't see that: have a person look before you make any rendering change the default.
- **HITCH verdicts.** The Metal plug-in's "HITCH breakdown" lines label each long frame. Most of davinci's are
  BLOCKED: in a 200 ms frame backboardd used about 10 ms of CPU, so it is waiting, not working.
- **Off-CPU profiling with symbols.** Run `waitprof=<process>[,<process>]`. From the start of the ui_bench
  window each long wait gets a short `wpw` line in the profiler's own buffer (640 KB, appended to the returned
  log as "--- wait profile ---"), with the trap, the message id, 4 user return addresses, the kernel frames and
  the destination process; a `wpc` line gives the slides. `tools/waitprof.py LOG --cache DIR --kernel FILE`
  groups the waits by thread and place and names the addresses. (Before 2026-11-28 the lines went to the log's
  ring only and had no line ends: nothing of the benchmark window survived a run.)
  - Subtract the slide and find the image from the cache header's image list (offset 0x1c0).
  - Local names are `<redacted>` in the main cache. Read them from `dyld_shared_cache_<arch>.symbols`: the
    local symbols info at header 0x48, its entries keyed by the image's offset from 0x180000000.
  - davinci finding: CA's render server (`CA::Render::Server::server_thread`) waits long only right after
    unlock. During the benchmark's pauses it is idle, waiting for app commits, so look at the clients.
- **The Edge scheduler's edges are never set up (`amp=1`).** Apple's kernels call `sched_edge_cpu_init_completed()`
  through `ml_cpu_init_completed()` from AppleARMSMP; the processors here are registered by GenericARMPE, which
  doesn't. Every edge stays zero: nothing migrates from the P cluster to E, no idle E core steals, `amp_spill` is
  never read. waitprof showed it: user-initiated and default threads of SpringBoard and backboardd sat 100 ms to
  seconds on the A76 queue beside idle A55 cores (40-75 s of thread time per ui_bench window), and widget
  extensions were killed by chronod's 10 s watchdog having had no CPU (white widgets: `getTimelines` watchdogged,
  28-31 kills a boot). The edges are now set up at `amp=1` (only them: the rest of `sched_cpu_init_completed()`
  wants every core online; `amp_edges=0` for the old state). Two more things were needed for the frame rate: an
  idle E cluster is taken at wake before any edge weight is looked at, and an idle E core steals whenever more
  than two threads are runnable on P, so the frames were being made on A55 cores (31 fps for 37). `amp_keep`
  (default 7: fixed priority, FG, IN) places those buckets on P at wake and exempts them from the steal.
  davinci, ui_bench, two runs each: no edges 37.5 fps / 2610 frames / 17.3 s of pauses / 30 widget kills;
  edges + keep 7: 37.6 / 2836 / 12.6 s / 14; edges + keep 3: 34.5 / 2690 / 8.8 s / 20.
- **A one-time job that never gets saved runs on every boot.** After a new system image (new image id) the
  LaunchServices store is rebuilt and BackgroundShortcutRunner rebuilds the Shortcuts database: 2 min 10 s of
  CPU on up to two cores. Runs without `ufs_write=1` threw that away each time, and every benchmark of that
  afternoon was 3-5 fps low. After a new image, do one run with `ufs_write=1` before measuring.
- **Report flash as flash (`DKIOCISSOLIDSTATE`).** This was the post-unlock freeze, and it was ours. A block
  driver that doesn't answer this ioctl makes spec_vnops.c treat the device as a spinning disk, so low-priority I/O
  is throttled with the slow-disk periods (40-200 ms, windows up to 500 ms) instead of the flash ones (5-25 ms).
  At boot the disk is always busy: geod (a `LowPriorityIO` job) spent about 40 s in 600 ms page faults inside
  `throttle_lowpri_io`. audiomxd waited on geod before checking in its media services, and SpringBoard waited
  20+ s on audiomxd. With the ioctl answered, the longest pause in the benchmark went from 9-13 s to 1.3-1.6 s,
  and fps from 37-40 to 37.6/43.9. **Answer it in every block driver of a new port.**
- **Finding a chain like that:** `waitprof=<process>` on the stuck client, then on each service it names. `t1`
  in a `wpw` line's destination (`d PID NAME t1 SVC`) means the port is in transit, queued on launchd's port for a service that hasn't
  checked in; `svc` names it. The kernel stack frames (`k:`) symbolize against the unstripped kernel (slide 0).
- **Unlock right after boot.** SpringBoard's threads wait in synchronous XPC calls
  (`_dispatch_mach_send_and_wait_for_reply`) for up to 47 s. The callees are runningboardd, backboardd, biomed,
  iconservicesagent, MTLCompilerService and misd, plus one port no process owned at that moment (probably a service
  still being started on demand). That is the 10-20 s freeze at the start of the benchmark: every service starting
  cold at once. `wpm` lines name the receiving process (`to PID NAME`).
- **Old frames flashing in zero-copy mode.** When a frame can't be shown zero-copy, the panel must not go back to the
  copy framebuffer before the new frame has been copied into it. That buffer still holds whatever was copied
  before zero-copy began. Fixed by deferring the switch (`fb_restore_late`).
- **Every-boot permission alerts block scripted runs.** Example: Wallet's "allow notifications" alert. Answer it
  once with `/var` saved (`var_store=1`) so it isn't asked again.
- **Wrong earlier hypotheses, so you don't retry them:**
  - memory exhaustion;
  - the 56k uber shader;
  - synchronous swap;
  - "0 half registers" for fp16 (a stats artifact);
  - a memory cap (it regressed fps from 31 to 26);
  - dropped writes to the GPU's ring write pointer (the watchdog that repairs them counted 0 in three runs);
  - a CPU governor holding the big cores low (both groups were at their top rows; check the cpufreq lines).

## Measurement

- **Idle tails and run-to-run variance distort frame statistics.** The plug-in's hitch scorer counted an idle
  tail (a gap under 250 ms at the end of an animation: one commit with quiet on both sides) as a 230-250 ms frame,
  distorting worst frame and 1% low; `frame_score.h` (`fs_tails`, `fs_tail_sum`) now reports "idle tails out". A
  single ui_bench run varies ~1-2 fps: repeat before concluding.
- **Parse the whole-run summary ("the run so far"), not the last 5 s window:** a 59-frame window was misread as a
  breakthrough.
- **davinci A/B with `gpu_scanout_wait=2` (2026-12-09), one ui_bench run per variant, all inside the noise except
  skip_empty:** base 51.9 / 51.5 (runs 154154, 175459); clear2d 51.4 (155446); tile_wfi=0 52.6 (160548);
  skip_empty=1 53.8 (162721; repeat 181415: 53.0); fetch_barrier 51.6 (161636); llcc=2 51.7 (163737); sb_pages
  51.4 (164753); ca_warm_bg 50.5 (165737); surf_ios27=1 52.3 (170724); gpu_hwcg 51.5 (171708); gov_thermal 51.8
  (172626); gpu_nap_ms=8 51.9 (173612); cooling trio 52.2 (180347). Whole-run "frame pacing (the run so far)" fps,
  re-read from logs/; from 175459 on the logs also print an "idle tails out" figure (53.3 base, 53.6 trio, 54.6
  skip_empty), which is not comparable with these (davinci values).

Updated 2026-12-09: merged lessons from the davinci run logs, session memory and commit history (hardware safety,
run queues, debugging methods, bring-up/firmware, SoC plumbing, GPU/Metal, iOS 27 kernel expectations, storage,
measurement); corrected the QoS and 100 ms-hitch items. Commit hashes are in this repository unless a repo is
named; many are on `origin/common` or the Pixel 4a fork `sunfish/sunfish-27` rather than davinci-sm7150. Claims
were checked against the code, logs/, git history and the session notes; what could not be checked says so.
