/* Hand-written replacement for the config.h that balrogg's ./configure would generate.
   It describes a POSIX host (Linux).  No SIMD macros (HAVE_SSE2, HAVE_AVX2, HAVE_SSE42, HAVE_CLMUL,
   HAVE_ARM_CRC32) are defined, so only the portable scalar kernels are built.  See README.md. */
#ifndef BLR_CONFIG_H
#define BLR_CONFIG_H

#define HAVE_UNISTD_H 1
#define HAVE_SYS_RESOURCE_H 1
#define HAVE_SYS_MMAN_H 1
#define HAVE_MMAP 1
#define HAVE_MUNMAP 1
#define HAVE_MSYNC 1
#define HAVE_MADVISE 1
#define HAVE_SYSCONF 1
#define HAVE_FSYNC 1

#endif
