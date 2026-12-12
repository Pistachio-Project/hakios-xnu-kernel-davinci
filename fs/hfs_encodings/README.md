# fs/hfs_encodings

The two headers of Apple's `hfs_encodings` (hfs-627.100.6), which `fs/hfs/hfs.h` includes. Its sources
(`hfs_encodings.c`, `hfs_encodinghint.c`) are not here and not built: they were the separate "HFS encodings" kext
(converters for the legacy Mac name encodings), no code of `fs/hfs/` calls them (checked: the file system links
without), and a volume made today (`tools/mkdatavol.py`) holds only UTF-16 names.
