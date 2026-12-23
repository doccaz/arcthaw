# Third-party components

This project is licensed under GPL-3.0 (see `LICENSE`). It contains, links against or builds on the following components.

## Vendored in this repository

| Component | Where | Licence | Notes |
|---|---|---|---|
| **balrogg** 1.7 (Kamila Szewczyk), Opus decoder subset | `third_party/balrogg/` | GPL-3.0 (`third_party/balrogg/COPYING`) | Six files were changed to use it as a library; every change is listed in `third_party/balrogg/README.md`. Source files keep their original copyright headers. |
| Opus parser derived from **libopus** (Xiph.Org Foundation, Skype Limited, Octasic, Jean-Marc Valin, Timothy B. Terriberry, CSIRO, Gregory Maxwell, Mark Borgerding, Erik de Castro Lopo, Mozilla, Amazon) | `third_party/balrogg/src/opus/parse/` | 3-clause BSD (`third_party/balrogg/src/opus/parse/COPYING`) | Part of the balrogg tree, under its own notice. |
| **preflate** (Dirk Steinke, copyright 2018) | `third_party/preflate/` | Apache-2.0 (`third_party/preflate/LICENSE`) | Unmodified library sources; only the Windows-specific precompiled header was replaced by a portable one (`third_party/preflate/pch.h`). Taken from the copy in the open-source xtool repository (MIT). |

Apache-2.0 and 3-clause BSD code can be combined into a GPL-3.0 work; the combined work is distributed under GPL-3.0.

## Linked libraries

Not part of this repository. A source build links the system's copies; the release binary links them statically, together with
glibc (LGPL-2.1) and libstdc++ (GPL-3.0 with the GCC runtime library exception). The release tarball carries their licence texts.

| Component | Licence | Used by |
|---|---|---|
| **libdeflate** | MIT | `rpf`, `ttpf` (level-12 zlib compression, which must match the original tools bit for bit) |
| **zlib** | zlib licence | `xtool` (plain zlib records), CRC-32 |
| **libzstd** | BSD-3-Clause (dual with GPL-2.0) | `xtool` variant for the video archive (patch decoding) |

## Used at run time, never redistributed

The Windows codecs that the installer of the archives ships (razor, the video recompressor, and the original helper executables
used by the optional fallbacks) are extracted by the user from their own copy of the installer with `scripts/bootstrap.sh`, and run
in a sandboxed Wine. They are not part of this repository and are not covered by its licence. Wine itself (LGPL) is installed
by the user from Flathub.

## Reverse-engineering provenance

How each native codec was produced, and which parts rest on public code, is recorded in `docs/provenance.md`.
