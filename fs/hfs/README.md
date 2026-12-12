# fs/hfs, fs/hfs_encodings: HFS Plus built into the kernel

Apple's HFS Plus (apple-oss-distributions/hfs, tag hfs-627.100.6; its `core/` is here, its `hfs_encodings/` is
`fs/hfs_encodings/`), APSL-2.0, compiled into the kernel as a file system of its own instead of as the kext it is
on a Mac. It is the read/write, journaled file system of the data volume on the phone's flash
(`/dev/ufs_darwin_data`, `var_hfs=` in `Documentation/boot-args.md`): `/private/var` there instead of in memory.

Not Apple's, and not changed from the Apple files, in this directory:

| File | What it is |
| --- | --- |
| `kext-config.h` | The kext's `kext-config.h` rewritten: no quotas, no content protection (AppleKeyStore is not in this kernel), no secluded rename. Included first into every file here by the build (`bsd/conf/Makefile.arm64`). |
| `hfs_builtin.c` | What the kext's C++ part (`hfs_iokit.cpp`) did for IOKit: the questions about ejectable media, the media with a content UUID and the platform serial number, answered "none" (a volume on the phone's own flash needs no more). |

Changes to Apple's files (these three only, they are the same three the munch port made; anything else here is
Apple's text as published):

1. `hfs_iokit.h`: the AppleKeyStore include and the four key functions are inside `#if CONFIG_PROTECT`.
2. `hfs_vfsops.c`, `hfs_init()`: calls `hfs_init_zones()` and `hfs_sysctl_register()` at its end. The kext's
   `start()` did that after `vfs_fsadd()`; built in there is no `start()`.
3. `kext-config.h`: as above.

The file system is registered in `bsd/vfs/vfs_conf.c` (patch 0007) as `hfs`, with its own mount arguments
(`struct hfs_mount_args`), as the kext registered itself. Its files are listed in `bsd/conf/files` and compiled
as the kext was, against the kernel's KPI and not its insides (patch 0001). The option is `HFS`
(`config/MASTER`, `arch/arm64/configs/xnu/MASTER.arm64.bcm2837`); nothing mounts it unless `var_hfs=` is given.
