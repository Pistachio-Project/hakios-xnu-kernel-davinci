# iOS 27 on the Xiaomi Mi 9T (davinci)

Linux host, a Mi 9T with an unlocked bootloader. One script does the steps; `scripts/davinci.sh check` says
what is missing.

**Read first.** This needs a partition of its own on the phone, and making it can lose Android's data or
leave the phone unable to boot. Nothing here makes it for you. Never write the boot chain or firmware.
Keep the phone away from a cellular network (no SIM) until you have checked what that means for its IMEI.
Do not leave it on a still screen (AMOLED burn-in).

## 1. What you bring yourself

None of these are in the repository, and nobody else's copy will do.

| What | Where it goes |
|---|---|
| clang, lld, python3, make, adb, fastboot, unzip, 7z (23+), [ipsw](https://github.com/blacktop/ipsw), bison, flex, ldid | `PATH` |
| [theos](https://theos.dev) with `iPhoneOS16.5.sdk` | `~/theos`, or `THEOS=` / `DARWIN_SDK=` |
| the iOS 27.2 (24B119) IPSW of an iPhone 11 | unpacked in step 2 |
| your phone's GPU firmware (`a630_sqe.fw`, `a618_gmu.bin`, `a615_zap.mdt`, `a615_zap.b00`..`b02`, from `/vendor/firmware`) and the other firmware of `drivers.md` | `firmware/davinci/fw/` |
| the UEFI built for davinci (the board package's `BUILDING.md`) | `firmware/davinci/uefi/` |
| a `darwin` partition (24 GiB; the board package's `board.dts`, `storage { }`) and its identity (`darwin/tools/darwin-write.py`) | the phone, and `firmware/davinci/darwin.json` |

## 2. Run it

```sh
git clone https://github.com/Pistachio-Project/hakios-xnu-kernel-davinci
cd hakios-xnu-kernel-davinci
# Ubuntu or Debian: installs some of the programs of step 1 (not 7z, ipsw, ldid or theos)
scripts/setup-ubuntu.sh kernel loader phone
export XNU_CLANG_DIR=/usr/lib/llvm-20/bin
# the IPSW, from Apple
curl -LO https://updates.cdn-apple.com/2026FallFCS/22a2de9b-5ef9-44b7-9ace-62f861167fd8/iPhone12,1_27.2_24B119_Restore.ipsw
scripts/davinci.sh check
scripts/davinci.sh unpack PATH/TO/IPSW     # once
scripts/davinci.sh build                   # fetches the board package; the first time takes long
scripts/davinci.sh system                  # once: makes the system image and prints how to write it
scripts/davinci.sh run                     # phone in Android or fastboot, on a USB 2.0 port
```

A run boots from RAM and returns to Android after 900 s (`RUN_SECS=`). Extra boot arguments follow `run`
(`boot-args.md`). With several phones plugged in, set `ANDROID_SERIAL`. A hang needs the power key held for
about 15 s. Logs are in `logs/`.
