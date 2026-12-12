/*
 * HakiOS: HFS Plus built into the kernel (bsd/hfs, from Apple's hfs-627.100.6) rather than a kext, for the data
 * volume on the phone's flash.  FIFO, CONFIG_PROTECT and NAMEDSTREAMS are the kernel's own options (config/MASTER);
 * what is HFS's alone is decided here.
 */
#ifndef _hfs_config_
#define _hfs_config_
#define HFS_COMPRESSION 1       /* (the code does not build without it; decmpfs is the kernel's) */
#ifndef QUOTA
#define QUOTA 0
#endif
#define CONFIG_SECLUDED_RENAME 0
/* content protection's keys are AppleKeyStore's, which this kernel does not have (bsd/hfs/hfs_builtin.c) */
#undef CONFIG_PROTECT
#define CONFIG_PROTECT 0

/*
 * The namespace-handler (dataless files) calls Apple's HFS makes: this release's kernel no longer has them (it
 * materializes dataless files through the vfs_materialize_* KPI, which HFS does not use). They are no-ops in
 * hfs_builtin.c: nothing on this volume is ever dataless and nothing is a namespace handler, so there is no event
 * to report. Declared here, which every file of this directory includes first, so that no file has to change.
 */
#include <sys/types.h>
#include <sys/vnode.h>
extern int nspace_snapshot_event(vnode_t vp, time_t ctime, uint64_t op_type, void *arg);
extern int resolve_nspace_item(vnode_t vp, uint64_t op);
#endif /* defined(_hfs_config_) */
