# Plan: native Linux decompressor for the archives (option 2)

Goal: one 64-bit Linux binary, multi-threaded, no Wine, that unpacks all six archives and passes every CRC.
Base: the patched unarc container reader (custom CRC polynomial 0x0895171B) plus a new block pipeline.

What the codecs are: not all plain compression.
Entropy and LZ coders: razor (rz), magic2 and lollypop, lzma.
Long-range dedup: srep, which copies far-back matches from earlier output.
Reversible filters: delta and dispack070, which only reshuffle bytes for the next stage.
Precompressors: xtool and three game-specific tools (rpf, ttpf, awc). They undo deflate or Opus in the game files so the coders can squeeze them; decoding must re-create the original bitstream bit-for-bit.

Phase 0 - test vectors (Wine as oracle)
Run each Windows stage alone in stdin/stdout mode on arc-06 and arc-05 and on slices of arc-01 to arc-04.
Save every stage's input and output hashes so each native stage is checked in isolation.

Phase 1 - the cheap stages (DONE: delta and dispack070 are native and wired into arcthaw; only razor remains under Wine for the small archives)
delta and lzma are already open in the unarc tree; port them to x86-64 and add threads.
dispack070: reverse the decoder from unarc.dll with REA, then verify on arc-06 (14 files, known CRCs).
rz (razor): only arc-05 and arc-06, about 650 MB; keep under Wine until the end.

Phase 2 - srep decode (needed by arc-01 to arc-05) (DONE: native, verified on arc-02/04/05 in full)
Reverse the SREP 3.93a stream format from cls-srep_x64.exe; the decoder is mostly match copying.
Plan for its memory model and temp files; check small inputs first.

Phase 3 - the precompressors
rpf tool: preflate plus libdeflate reconstruction of RPF9PC streams; recover the container format with REA, reuse the open libraries.
awc tool: DONE, native (see docs/provenance.md): not libopus re-encoding but a lossless Opus recompressor built on the public balrogg project, vendored (GPL-3.0); our own code reads the container (layout, dedup, checksums).
xtool (xt3azp, xt3bk2): triage done (see below). The container is open source (MIT); the codecs behind it differ a lot in difficulty.
  - Container: header (magic, depth, method string, resources), then chunks of [resources][u32 stream count][u64 block size][18-byte stream headers][stream payloads][per-stream raw gap + gap bytes][tail]. Parses correctly on a real sample. A single extra zero byte follows the header in the shipped build; the upstream source does not show it.
  - xt3bk2 (video archive): every stream is flagged extended and carries an external codec ('bink') plus a zstd patch against the codec output. The codec is a closed 32-bit CLS module (about 230 KB, 476 functions, no strings, no public source found). It is the real work: a bitstream-aware video recompressor. Wine throughput on it is about 40 MB/s.
  - xt3azp (arc-01): DONE, native. Census over 88% of the stream: 26,235 records, 25,816 preflate and 419 plain zlib, 23,920 nested. The vendored preflate library and system zlib reproduce the originals exactly; verified byte for byte over the 314 GB sample (see docs/provenance.md). The Windows tool remains available with ARCTHAW_XTOOL_WINE=1.
ttpf tool: DONE, native (see docs/provenance.md). Original triage notes:  Records of literal runs, zero runs, zlib streams and a custom texture codec. Zlib records are restored by libdeflate level 12 and checked against a stored CRC32, with no correction data. The texture codec is a static-model rANS coder. Medium for the subset seen in a real sample, larger if the full archive uses more texture modes.
rpf tool: DONE, native (see docs/provenance.md). Original triage notes:  Framed records with stored CRC32s; the plain records are restored by libdeflate level 12. Preflate recipes and a per-record cipher exist in the format but were not seen in the sample. Small if the data is all plain libdeflate, medium otherwise.
razor (rzs): triaged. Closed, adaptive, single-threaded (ROLZ + LZ77 + rANS), the vendor's usage text forbids reverse engineering, and only about 650 MB depend on it. Decision: keep it on Wine.

Phase 4 - magic2 (about 150 GB, the biggest risk)
Triage cls-magic2_x64.exe with REA: it mentions ldmf1 and mtt1 and shares ideas with lollypop (rolz, fcm).
Decision gate: if the algorithm is not tractable in a few days of work, keep Wine for this stage only.
Triage result (static analysis, see the analyst's notes kept outside the repository): a closed "lolz" compressor, no public source, no licence or "do not reverse engineer" text in the binary. Container and the small control block (a rANS-coded command list) are fully understood and verified on all 687 segments of arc-01..03; segments are independent; the data block is an LZ coder (16-state machine, rep distances) with adaptive-CDF rANS, two-model literal mixing and nine typed record-field predictors (about 122 KB of live code). Estimate: 15-30 analyst days for a bit-exact spec plus 5-8 days to implement, high risk. magic2 is not the speed bottleneck (srep is), so this is for removing the Wine dependency, not for speed.
DONE (see docs/provenance.md): native magic2 verified on full runs of arc-01, arc-02 and arc-03. Decision (user): go ahead after awc is finished, as a staged effort with checkpoints:
  M0  container, header and the control-list decoder as a spec with vectors (understood already);
  M1  the literal/match core and the verbatim-copy op, checked chunk by chunk against real segments;
  M2  the typed predictors, one type at a time;
  M3  assembly, threading (one segment per worker) and a full-archive run.
Ground truth is plentiful: any real segment can be decoded by the Windows helper in about 2 s, so every chunk of every stage can be compared byte for byte. Stop and re-decide at the end of M1 if the core turns out to be harder than estimated.

Verification
Every file must match its directory CRC; the whole tree must match the repack's published checksum list; keep intermediate-stage hashes from phase 0.

Design notes
Per-block parallelism where the format allows it; one process per stage is only a fallback.
Single static binary, CLI like: fgunpack x arc-01.bin -o out/ --threads N.

Open questions for you
Preferred language (C++ is closest to the existing code, Rust is safer)?
Where should the repo live (a new directory outside the Downloads folder)?
How much of the work should wait until option 1 (Wine-driven orchestrator) is working?
