# balrogg (vendored subset)

The part of **balrogg** that is needed to decode Opus archives (`BALROGG` archives of kind Opus) back into the Ogg
streams they were made from, packaged to be linked into another program.

- Origin: balrogg release **1.7**, by Kamila Szewczyk (<https://github.com/iczelia/balrogg>), a copy of the public
  source of that release.
- License: GNU General Public License version 3 (`COPYING`; the author list is in `AUTHORS`). Every source file keeps its
  original copyright header. The Opus parser in `src/opus/parse` derives from libopus (Xiph.Org Foundation, Skype Limited and
  the Opus contributors) and is under the 3-clause BSD license, see `src/opus/parse/COPYING` and `src/opus/parse/README`.
- Use: call `opus_unpack_mem()` and release its result with `opus_unpack_free()` (both declared in `src/opus/opus.h`). The library keeps **process-global state** (model
  tables, the decoder context): never run two decodes at the same time in one process, and after a call that failed do
  not decode again in that process (its global state and heap are abandoned). The program that embeds it runs every
  decode in a worker process.

## Build

Plain C99 (`gcc -std=gnu99 -O2`), include paths `-I<this dir>` (for `config.h`) and `-I<this dir>/src`, and `-DHAVE_CONFIG_H`.
Sources to compile (one object each):

```
src/sys/common.c src/sys/map.c src/sys/file.c src/sys/cpu.c src/sys/crc.c
src/coder/rc.c src/coder/model.c src/coder/cm.c src/coder/cmmix.c src/coder/acm.c
src/fmt/arc.c src/fmt/cmt.c src/fmt/ogg.c
src/opus/opus.c src/opus/acm.c
src/opus/parse/*.c
```

(`src/opus/opus.c` includes the other `src/opus/*.c` files, they are not compiled on their own.)
No SIMD macro is defined (`HAVE_SSE2`, `HAVE_AVX2`, `HAVE_SSE42`, `HAVE_CLMUL`, `HAVE_ARM_CRC32`), so only the portable scalar
kernels are built; the runtime dispatch never selects anything else. (The SIMD kernels were also built and tried in a
separate experiment: the output is identical and the decode is not measurably faster.)

The library defines many generic global symbols (`crc32c`, `xmalloc`, `xfree`, `opus_decode`, `ec_*`, `silk_*`, ...). To
avoid clashes with other code in the final program, link all its objects into one relocatable object and make everything
but the two entry points local, for example
`ld -r -o balrogg.tmp.o <objects> && objcopy --keep-global-symbol=opus_unpack_mem --keep-global-symbol=opus_unpack_free balrogg.tmp.o balrogg.o`
(this is what `work/tmp/awc_impl/build.sh` does).

## Files kept

Unchanged copies of the upstream files, except where "changed" is noted in the list of changes below:

| directory | files |
|---|---|
| `.` | `COPYING`, `AUTHORS` |
| `src/sys` | `common.c` (changed), `common.h` (changed), `cpu.c`, `cpu.h`, `crc.c`, `crc.h`, `file.c` (changed), `file.h` (changed), `map.c`, `map.h`, `prof.h` |
| `src/coder` | `acm.c`, `acm.h`, `cm.c`, `cm.h`, `cmmix.c`, `cmmix.h`, `model.c`, `model.h`, `rc.c`, `rc.h`, `squash.h` |
| `src/fmt` | `arc.c`, `arc.h`, `cmt.c`, `cmt.h`, `ogg.c`, `ogg.h` |
| `src/opus` | `opus.c` (changed), `opus.h` (changed), `pack.c` (changed), `acm.c`, `acm.h`, `cfg.c`, `ctx.c`, `cwrs.h`, `energy.c`, `ent.h`, `fast.c`, `frame.c`, `op.c`, `pvq.c`, `rc.c`, `side.c`, `site.c`, `stream.c` |
| `src/opus/parse` | all files of upstream's `src/opus/parse`: `COPYING`, `README`, `arch.h`, `celt*.c`, `celt.h`, `ecintrin.h`, `entcode.c`, `entcode.h`, `entdec.c`, `entdec.h`, `entenc.c`, `entenc.h`, `mfrngcod.h`, `opus_dec.c`, `opus_defines.h`, `opus_types.h`, `opusdec.h`, `os_support.h`, `silk*.c`, `silk.h` |

New file (not from upstream): `config.h`, a hand-written replacement for the header `./configure` would generate; it
describes a POSIX host (`HAVE_UNISTD_H`, `HAVE_SYS_RESOURCE_H`, `HAVE_SYS_MMAN_H`, `HAVE_MMAP`, `HAVE_MUNMAP`, `HAVE_MSYNC`,
`HAVE_MADVISE`, `HAVE_SYSCONF`, `HAVE_FSYNC`) and defines no SIMD macro.

Not kept (not needed to decode Opus archives): `src/main.c` (the command line program), `src/vorbis`, `src/mp3`, `src/mod`,
`src/it`, `src/sys/{crcx86.c,crcarm.c,crchw.h,prof.c,win32.c,win32.h,wincrt.c,yarg.h}`, `src/fmt/oggclmul.c`,
`src/coder/acmmix.c` (the AVX2 kernels), the build system, tests, fuzzers, contrib files and documentation.

## Changes made to the upstream files (all of them; made on 2026-12-22)

1. `src/sys/common.h`
   - added `#include <setjmp.h>`;
   - declared the "library mode" interface: `extern jmp_buf * blr_fail_jmp;`, `extern char blr_fail_msg[256];` and
     `void blr_errf(const char * fmt, ...)`, with a comment describing it.
2. `src/sys/common.c`
   - defined `blr_fail_jmp` and `blr_fail_msg`;
   - `message()` (the printer behind `FATAL`, `FATAL_CODE`, `FATAL_UNLESS`): while `blr_fail_jmp` is set it formats the
     message into `blr_fail_msg` (without the trailing newline) instead of writing to stderr;
   - new function `blr_errf()`: records a diagnostic message that is followed by a normal error return. In library mode it
     keeps the first one in `blr_fail_msg` (without the `balrogg: ` prefix and the newline), otherwise it prints to
     stderr as before;
   - `die()`: while `blr_fail_jmp` is set it `longjmp()`s there (with the exit code as value) instead of removing the
     "doomed" files and calling `exit()`. With `blr_fail_jmp == NULL` the behaviour is unchanged.
3. `src/sys/file.h`, `src/sys/file.c`
   - new `bf_heap_sized(n)`: like `bf_heap()` (a writable in-memory file) with room for `n` bytes reserved up front;
   - new `bf_heap_detach(f, &len)`: takes the buffer of a heap file out of it (the buffer is released with `xfree`).
4. `src/opus/opus.h`
   - declared `opus_unpack_mem()` and `opus_unpack_free()`.
5. `src/opus/opus.c`
   - added `#include "sys/crc.h"` (used by the CRC check in `pack.c`).
6. `src/opus/pack.c`
   - `opus_unpack()` was split: its body is now `static unpack_archive(in, input, out, mem, expect, mbuf, mlen)`, which
     works on an already opened archive file `input` and, for `mem != 0`, collects the Ogg stream in memory instead of
     writing the file `out`; `opus_unpack(in, out)` is a two-line wrapper with the same behaviour as before;
   - inside it, every `fprintf(stderr, ...)` is now `blr_errf(...)` (same format strings);
   - in memory mode only: the archive must not be a "gaps" archive (not supported), the recorded stream length must equal
     the `expect` argument (checked before anything is allocated), the output file is a `bf_heap_sized()` heap file
     (capacity `min(expect, 32 MiB)`, it grows on demand up to the recorded length), and when the decode is finished its
     CRC-32C is compared with the one recorded in the archive header (the command line program does this check in
     `main.c`, outside the library entry point);
   - new `opus_unpack_mem(data, len, expect, &out, &outlen, err, errcap)`: the library entry point. It decodes the archive
     bytes `data[0..len)` into the Ogg stream and returns it in a heap buffer (release it with `xfree`). It installs a
     `setjmp` handler, so `FATAL*` failures return a non-zero value with the message in `err`. Nothing is written to
     standard output or standard error and `exit()` is never called on this path (the one exception is unchanged
     upstream behaviour: if the region allocator in `src/sys/map.c` finds its own heap corrupted, `rg_fail()` prints a
     message and calls `abort()`; the embedding program treats the resulting death of the worker process as a decode
     failure);
   - new `opus_unpack_free(p)`: releases a buffer returned by `opus_unpack_mem()` (it is `xfree(p)`; the buffer may belong
     to the library's own region allocator, so plain `free()` must not be used).

The encoder half of `pack.c` and the other code of the kept files are unchanged (they are compiled but unused).

## Environment variables read by the library

`BLR_SIMD`, `BLR_REGION` and `BLR_MEMCAP` are read by the unmodified upstream code (`cpu.c`, `map.c`, `common.c`). The embedding
program removes them from the environment of its worker processes before the first decode.
