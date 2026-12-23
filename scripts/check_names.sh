#!/bin/bash
# usage: check_names.sh PATTERN...   Fails (exit 1) if any tracked file, or the file name itself, matches any pattern (case-insensitive,
# extended regex). Used before a release to make sure product, publisher or repacker names are not in the tree; the patterns are
# passed in on the command line so that this script does not itself contain them.
[ $# -gt 0 ] || { echo "usage: $0 PATTERN..." >&2; exit 2; }
cd "$(dirname "$0")/.." || exit 2
bad=0
for p in "$@"; do
  if git ls-files -z | xargs -0 grep -I -n -i -E -- "$p" 2>/dev/null | head -20 | grep .; then bad=1; fi
  if git ls-files | grep -i -E -- "$p" | grep .; then bad=1; fi
done
[ $bad = 0 ] && echo "no matches" || echo "MATCHES FOUND" >&2
exit $bad
