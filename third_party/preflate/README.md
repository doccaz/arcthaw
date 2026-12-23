# Vendored: preflate

Lossless re-creation of a deflate stream from its decompressed data plus a small correction ("diff") stream.

- **Origin:** the `contrib/preflate` directory of the open-source `xtool` repository (MIT licensed), commit `9a1d5fafcfd93be25967e6e20734ee05fed07b72` (2023-09-18). That code is a copy of the Apache-2.0 library "preflate" by Dirk Steinke (upstream project `deus-libri/preflate`).
- **Licence:** Apache License 2.0, text in `LICENSE`. Every source file keeps its original copyright header ("Copyright 2018 Dirk Steinke").
- **Changes:** none to the library sources. Only the Windows precompiled header `pch.h` was replaced by a portable one (standard headers, `std::min`/`std::max` imports, and 64-bit `ftell`/`fseek` names). The Windows-only DLL wrapper, project files and the original `pch`/`framework` files were not copied.
- **Not written under the spec/implementation split.** This is third-party code used as is, with its licence kept. See `docs/provenance.md`.
- **Compatibility caveat:** the format of the correction stream depends on the library version. The data in the archives was produced by a newer build than this snapshot. Whether the two agree is checked against real streams (see the xtool tests), not assumed.
