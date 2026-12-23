# Release procedure

Notes for publishing this project as open source. The existing private history contains early commits with game, repacker and
product names (the tracked tree at HEAD does not), so the public repository must start from fresh history.

## 1. Checks on the working tree

1. `scripts/check_names.sh '<pattern>' ...` with the names that must not appear (game, publisher, repacker, product names). It must print
   `no matches`.
2. Build from a clean clone: `git clone <repo> /tmp/x && cd /tmp/x && cmake -S . -B build -G Ninja && cmake --build build`.
3. Tests (vectors are generated into `work/`, never committed; see the generators in `scripts/gen_*_vectors.py` and the specs under
   `docs/specs/`). `ctest --test-dir build` runs every suite (`-L fast` about two minutes, `-L slow` about ten); the individual runners are `build/<codec>_test <cases dir>`.
4. End-to-end: `scripts/bootstrap.sh` in an empty work directory, then `arcthaw install` over all archives; every file must verify.
5. Licence files present and consistent: `LICENSE` (GPL-3.0), `THIRD_PARTY.md`, `third_party/*/` licence files, `docs/provenance.md`.

## 2. Fresh history

Export the tree and start a brand-new repository from it, so that none of the old objects can be in the new `.git`
(an orphan branch inside a clone would keep them on disk):
```
mkdir release-tree && git -C <private repo> archive --format=tar HEAD | tar -x -C release-tree
cd release-tree && git init -b main && git add -A
git config user.name ... && git config user.email ...   # the identity that will be public (a no-reply address if wanted)
git commit -m "Initial public release"                  # signed with your key as usual
```
Checks before publishing anything:
- `test "$(git rev-parse HEAD^{tree})" = "$(git -C <private repo> rev-parse HEAD^{tree})"` (identical content),
- `git log --all` shows exactly one commit, and `git log -1 --show-signature` a good signature,
- `git grep -I -n -i -E '<your user name>|<your home path>|<your email>'` finds nothing,
- `scripts/check_names.sh '<names>'` is clean (it should be clean: the code and docs name no game, publisher or repacker).

Then add the remote of a NEW repository and push `main`. Never push the private repository's branches or tags there, and delete
nothing from the private repository until you are sure the public one is right.

## 3. Decisions that belong to the maintainer

- The project is named `arcthaw`. The docs label the archives arc-01 … arc-06 (their order in the set); no code depends on the file names.
- The identity (name and email) on the commit becomes public: decide it before the commit is made.
- The README states that the Windows codecs are extracted by the user from the user's own installer and never redistributed;
  keep it that way (do not add the executables, the installer, or any game data or vectors derived from the archives).
- Legal advice on interoperability reverse engineering for the jurisdiction concerned (see the licensing notes in
  `docs/provenance.md`); the one closed component whose own usage text forbids reverse engineering (razor) is deliberately **not**
  reimplemented and stays an external Windows tool.
- The FreeArc container reader (`src/freearc.*`) was written after reading an open-source FreeArc extractor. A token-level comparison against
  that upstream is done and its result is in `docs/provenance.md` (item 2): no upstream expression remains. Legal review of the project as a whole is still yours.
- Third-party attribution: keep `THIRD_PARTY.md` and the notices inside `third_party/` intact, and make the corresponding source of this
  project available with any binary you distribute (GPL-3.0).
