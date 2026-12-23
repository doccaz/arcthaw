// Decode pipeline: parallel magic2 segments -> srep -> final stage(s) -> files with CRC verification.
// The codecs are the repack's original Windows tools, run in a sandboxed Wine (see scripts/bootstrap.sh).
#pragma once
#include <string>

namespace arcthaw {

struct DecodeOptions {
    std::string work;         // ARCTHAW_WORK (tools/, codecs/, winpy/, wine/prefix, tmp/)
    std::string repo;         // repo root (for tools/clsbridge.py)
    std::string archive;      // path of the archive
    std::string outdir;
    int block = -1;           // data block index (-1: first block with data)
    int jobs = 0;             // parallel magic2 segment decoders (0 = auto: 8 native, 4 with the Windows helper)
    int window = 8;           // decoded segments buffered ahead of srep
    std::string tee_dir;      // debugging: keep a copy of every intermediate stage output here
    int max_segments = 0;     // debugging: only feed the first N magic2 segments (0 = all); disables CRC verdicts
};

int verify_tree(const std::string& archive, const std::string& dir, bool quiet = false);   // size + CRC of every extracted file; returns 0 if all match
int decode_archive(const DecodeOptions& o);   // returns 0 on success (all CRCs match)

}  // namespace arcthaw
