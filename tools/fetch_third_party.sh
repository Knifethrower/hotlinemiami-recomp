#!/bin/bash
# fetch_third_party.sh: stb_vorbis (public domain / MIT) at the commit the runtime and splash were made with, plus a
# one-line fix: residue type 0 decodes the whole vector (upstream stops short and some encoders' streams sound muffled).
set -e
X="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"; D="$X/runtime/third_party"
mkdir -p "$D"
curl -fsSL https://raw.githubusercontent.com/nothings/stb/1ee679ca2ef753a528db5ba6801e1067b40481b8/stb_vorbis.c | tr -d '\r' > "$D/stb_vorbis.c"
patch -s -d "$D" -p1 < "$X/tools/stb_vorbis-residue0.patch"
echo "stb_vorbis.c ready in $D"
