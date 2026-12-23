# Format notes

Technical findings about the archives this project handles. Names of the game and the repacker are omitted on purpose.

## Container

- The archives (`arc-01.bin` … `arc-06.bin`) are FreeArc ("ArC\1") archives with **no password**. They are produced by a modified Inno Setup 5.5 installer that calls a bundled `unarc.dll`.
- **CRC-32 uses a non-standard polynomial `0x0895171B`** (reflected, init and xorout `0xFFFFFFFF`) instead of `0xEDB88320`. A stock FreeArc reader rejects the footer with "descriptor failed CRC check". `arcthaw` tries both polynomials.
- Footer descriptor: search the last 4096 bytes for `ArC\1`; the archive CRC is the last 4 bytes of the file.
- Control blocks (footer, directory) are raw LZMA1 (`lzma:mfbt4:d1m`, lc=3 lp=0 pb=2). The data block starts at file offset 31 in every archive.
- Variable-length integers use trailing-ones length coding; `0xFF` means a raw 8-byte value follows.

## Codec chains

Listed in encode order; decoding runs right to left.

| Archive | Chain | Notes |
|---|---|---|
| arc-01 | `rpf+xt3azp+srep:m3yf+magic2` | 20 files, one very large container |
| arc-02 | `ttpf+srep:m3yf+magic2` | 57 files |
| arc-03 | `awc+srep:m3yf+magic2` | one large audio container |
| arc-04 | `xt3bk2+srep:m3f:l256` | one large video container, no magic2 |
| arc-05 | `srep:m3yf+dispack070+delta+rzs` | small, 33 files |
| arc-06 | `dispack070+delta+rzs` | small; holds the codec tools the installer unpacks |

- `rpf`, `ttpf`, `awc` are game-specific precompressors (they undo deflate or Opus so the entropy coders see better data; decoding must recreate the original bitstream exactly). `xt3*` is the open-source xtool container; `xt3azp` (arc-01) carries zlib and preflate streams, `xt3bk2` (arc-04) carries a closed video recompressor.
- `srep` is SREP 3.93a (long-range dedup). `magic2` is a closed CLS codec (the "lolz" compressor). `rzs` is Razor 1.03.7 (closed). `delta` is a FreeArc filter. `dispack070` exists only inside `unarc.dll`.
- Native decoders and their behaviour specs: `delta` (`docs/specs/delta.md`), `dispack070` (`dispack070.md`), `srep` (`srep.md`), `xtool` container (`xtool.md`), `rpf` (`rpf.md`), `ttpf` (`ttpf.md` and `ttpf_tables.json`). The decoders run as `arcthaw filter <name>` subprocesses; the originals stay available behind `ARCTHAW_*_WINE` switches.

## magic2 framing

An 11-byte header, then `[u32 size][payload]` blocks in (meta, data) pairs, ending with a `u32 0`. Each pair decodes independently to 512 MiB, so segments can be decoded in parallel and concatenated in order. Truncating the input in the middle of a segment makes magic2 emit nothing. Segment counts: arc-01 406, arc-02 240, arc-03 41. Its output does not depend on thread count or on `MaxMemoryUsage` (1 GiB gives the same bytes as the default of 75% of RAM).

## CLS helper protocol (srep and magic2)

`srep` and `magic2` run as helper executables `<name>_x64.exe d - - -idx=NN`, driven by a 32-bit wrapper DLL through named kernel objects. A host that wants to drive a helper directly must:

1. Create a fixed-name mapping `Init_MapFile_` containing the string `Global\` (the wrapper reads its namespace prefix from it).
2. Create auto-reset events `IOEvent_<name>NN` and `IOCompleteEvent_<name>NN` and a 0x100-byte mapping `IO_MapFile_<name>NN` (`<name>` is the DLL base name, e.g. `cls-srep`).
3. Spawn the helper (working directory = the tools directory, which holds `CLS.ini`).
4. The helper writes `IO = {u32 inbuf_total, u32 readmap_size, u32 writemap_size}`, signals `IOEvent`, and creates `Global\Read_MapFile_<name>NN` and `Global\Write_MapFile_<name>NN` (512 KB each).
5. Pump: wait on `IOEvent`; the shared block holds `{cmd, arg, result}`. Command 1 = helper wants `arg` input bytes (copy to the read view, set `result` to the count; if `arg` exceeds what is left, return 0 the first time and −1 afterwards); command 2 = helper wrote `arg` bytes to the write view (consume them, `result = arg`); command 3 = quit (`arg` is the exit code).

## Final-stage tool notes

- The final tools (`rpf`, `ttpf`, `awc`) take `-t100p -m4g`, read stdin and write stdout, and print no error text; any failure is just exit code 1.
- `awc` creates a dedup scratch directory beside its own executable unless given `--scratch=DIR`. On a read-only location it fails silently (exit 1 after the first block). Pass `--scratch` to a writable directory.
- When their input is truncated they flush the valid prefix and exit 1; stage outputs are therefore usable as prefixes in tests.

## Running the Windows codecs under Wine

- Run them in a network-isolated, host-isolated sandbox (the Flathub Wine with `--unshare=network` and no host filesystem access except explicit directories).
- Windows Python under Wine fails with `init_sys_streams` if stdin/stdout/stderr is a regular file; they must be pipes.
- Two Wine sandboxes sharing one prefix each start a wineserver and corrupt it. Give every concurrent process its own prefix copy.
- The 32-bit Python host cannot satisfy large allocations (`0x60000000`), so `unarc.dll` cannot decode the big archives itself; it is only used for the two small ones.
- `FreeArcExtract` ends the host process itself and returns exit status 120 even on success; judge success by checking file CRCs.

## Verified throughput (32-thread machine)

| Archive | Output | Windows codecs only | With the native stages |
|---|---|---|---|
| arc-01 | 123.9 GB | 1538 s | 1274 s (all native) |
| arc-02 | 62.2 GB | 806 s | 638 s (all native) |
| arc-03 | 28.5 GB | 423 s | 64 s (all native) |
| arc-04 | 8.8 GB | 214 s | 32 s (all native; the video stage restores streams of different chunks in parallel) |
| arc-05 / arc-06 | 0.6 GB / small | seconds | about 10 s (razor on Wine, the rest native) |

All files in all six archives match their directory CRCs. Throughput is bounded by srep (about 250 MB/s of output) and, for
arc-04, by the video stage (about 20 MB/s of output per core, 32 threads busy), not by magic2. The first native version of that stage
processed one chunk of streams at a time and took 208 s: 11 of the 22 chunks hold only one or two large streams, which restore
serially. Peak memory of the srep stage on arc-01 is about 18 GB.
