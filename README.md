# arcthaw

A native Linux 64-bit, multi-threaded extractor for a family of large FreeArc-based game repack archives
(`*.bin`, no password, custom CRC-32 polynomial `0x0895171B`). In this documentation the six archives of the set are called
arc-01 … arc-06, in the order of their file names; the program itself does not depend on any file name.

`arcthaw` reads the archives natively, runs every codec stage as a separate process, streams the data between them through
pipes, and verifies every extracted file's CRC. Every codec stage but one is **native Linux code, written spec-first**; the
remaining one (razor) still runs its original Windows executable under a sandboxed Wine. See `docs/plan-native-codecs.md`.

No game data, installer binaries or Windows codecs are stored in this repository.

## Status

Every archive decodes with every file CRC verified.

| Stage | Used by | Implementation |
|---|---|---|
| FreeArc container, CRC polynomial, raw LZMA control blocks | all | native |
| `delta`, `dispack070` | arc-05, arc-06 | native |
| `srep` (format v3) | arc-01 .. arc-05 | native |
| `xtool` (zlib + preflate subset) | arc-01 | native |
| `rpf` | arc-01 | native |
| `ttpf` | arc-02 | native |
| `awc` | arc-03 | native (vendored balrogg Opus decoder, GPL-3.0) |
| `magic2` | arc-01 .. arc-03 | native (segments decoded in parallel) |
| `xtool` (video recompressor: container and stream decoder) | arc-04 | native |
| `razor` (`rzs`) | arc-05, arc-06 | Windows executable under Wine |

Measured full runs, no Windows tool involved: arc-01 123.9 GB in 21 min, arc-02 62.2 GB in 10.6 min, arc-03 28.5 GB in 64 s,
arc-04 8.8 GB in 32 s; arc-05 in about 10 s (razor). The native stages can be switched back to the original executables for comparison:
`ARCTHAW_SREP_WINE=1`, `ARCTHAW_XTOOL_WINE=1`, `ARCTHAW_RPF_WINE=1`, `ARCTHAW_TTPF_WINE=1`, `ARCTHAW_AWC_WINE=1`, `ARCTHAW_MAGIC2_WINE=1`, `ARCTHAW_XTOOL_BINK_WINE=1`.

## Requirements

Linux x86-64 with a C++20 compiler, CMake, `libdeflate`, `zlib`, `libzstd` (development packages), and for the stages that still use
Windows codecs (now only razor, used by arc-05/06): flatpak Wine (`org.winehq.Wine`), `innoextract` and the repack's own installer (the Windows tools are
extracted from your copy; they are never redistributed here). Memory: the srep stage needs up to about 18 GB for the
largest archive, plus a few GB for the rest of the pipeline; set `ARCTHAW_SREP_MAX_PENDING_GB` to change its budget
(default 75% of RAM) and `ARCTHAW_SREP_STATS=1` to print its peak.
The video stage of arc-04 reads ahead and restores many streams at once; its memory budget is 40% of the available memory
(between 1 and 16 GiB), which is what makes it fast: with 16 GiB it decodes arc-04 in about 30 s using up to about 10 GB,
with 2 GiB it takes about two minutes using under 4 GB.

## Install from a release

Unpack the tarball (a single statically linked x86-64 binary plus the setup scripts) and run it from that directory:

    sha256sum -c arcthaw-<version>-linux-x86_64.tar.gz.sha256
    tar xzf arcthaw-<version>-linux-x86_64.tar.gz && cd arcthaw-<version>-linux-x86_64
    ./arcthaw --version

For archives that use razor, first run `ARCTHAW_SRC=<directory> scripts/bootstrap.sh` (needs flatpak Wine and `innoextract`).
To build the tarball yourself, see `scripts/package.sh`.

## Build

    cmake -S . -B build -G Ninja && cmake --build build
    export ARCTHAW_SRC=<directory holding the installer and the archives>
    scripts/bootstrap.sh      # prepares work/: the installer's tools and the codec executables (BOOTSTRAP_FALLBACKS=1 also fetches the Windows-fallback host)

## Use

    export ARCTHAW_ROOT=$PWD ARCTHAW_WORK=$PWD/work
    build/arcthaw install <dir with the archives> <outdir> [-j N] [--force] [--with-tools]
    build/arcthaw decode  <archive> <outdir> [-j N] [--max-segments N] [--tee-dir DIR]
    build/arcthaw list    <archive>           # native directory reader
    build/arcthaw scan    <archive>           # magic2 segment chain
    build/arcthaw verify  <archive> <dir>  # re-check size and CRC of an extracted tree

`install` decodes every archive in the directory (`*.bin` and `*.arc` files, in name order; anything that is not a FreeArc
archive is skipped) into one tree. An archive that carries the codec tools (arc-06 here, recognised by its contents) is only
extracted with `--with-tools`. It checks free
disk space first, skips archives whose files already verify (so it is resumable), and verifies every file.
Paths may be relative.

## Tests

    ctest --test-dir build -L fast      # about two minutes: every codec suite on its real and crafted vectors
    ctest --test-dir build -L slow      # about ten minutes: the multi-track video streams (up to 374 MB each) and the magic2 suite
    ctest --test-dir build              # both

Each codec has its own runner (`build/<codec>_test <cases dir> [name filter]`); CTest runs them on the vectors under
`work/` (set `-DARCTHAW_VECTORS=<dir>` to use another directory). The vectors are generated, not stored in the repository: the
specs in `docs/specs/` describe them and `scripts/gen_*_vectors.py` and the oracle runners produce them from your own
archives and the original Windows tools. A suite whose vectors are missing is not registered (CMake says which), and a runner
that finds no case to run fails, so an empty directory cannot pass by accident.

## How it is built

Each native codec was produced with a strict specification / implementation split: one session studies the original and
writes a behaviour-only spec plus test vectors (`docs/specs/`, `scripts/gen_*_vectors.py`); a separate session sees only
that spec and the vectors and writes the decoder (`src/codecs/`, `tests/`). `docs/provenance.md` records where every part of
this repository comes from and how it was produced, and lists the licensing questions to resolve before a release. The
project is **not** claimed to be clean-room.

## Licence

GPL-3.0 (see `LICENSE`). The project vendors the public GPL-3.0 project balrogg (its Opus decoder, for the `awc` stage) under
`third_party/balrogg`, which makes the combined work GPL-3.0; the other vendored and linked libraries are compatible
(preflate: Apache-2.0, libdeflate: MIT, zlib).

## Layout

- `src/` orchestrator (`pipeline`, `process`, `main`), container reader (`freearc`, `lzma_raw`), `codecs/` native stages
- `tests/` per-codec test runners over the vector sets (vectors are generated into `work/`, never committed)
- `third_party/preflate` vendored Apache-2.0 library (unmodified, with its licence)
- `docs/` format notes, plan, specs, provenance; `scripts/` bootstrap, vector generators, oracle runners; `tools/` Wine bridge helpers
