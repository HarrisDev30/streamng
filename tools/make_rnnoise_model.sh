#!/bin/sh
# Rebuild third_party/rnnoise-model/ from Xiph's published RNNoise model.
# Not needed for a normal build (the result is committed). Needs the RNNoise
# source from tools/fetch-deps.sh, cc, curl and python3. Downloads about 58 MB,
# checked against the hash in third_party/rnnoise/model_version.
# MODEL_TGZ=/path/to/rnnoise_data-<hash>.tar.gz uses a copy you already have.
set -e
root=$(cd "$(dirname "$0")/.." && pwd)
src="$root/third_party/rnnoise"
out="$root/third_party/rnnoise-model"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

h=$(cat "$src/model_version")
tgz=${MODEL_TGZ:-$work/rnnoise_data-$h.tar.gz}
[ -f "$tgz" ] || curl -fL -o "$tgz" "https://media.xiph.org/rnnoise/models/rnnoise_data-$h.tar.gz"
echo "$h  $tgz" | sha256sum -c -
tar -xzf "$tgz" -C "$work" src/rnnoise_data_little.c src/rnnoise_data_little.h

# the small ("little") model: write its weights as a blob
cp "$work/src/rnnoise_data_little.c" "$work/rnnoise_data.c"
cp "$work/src/rnnoise_data_little.h" "$work/rnnoise_data.h"
cp "$src/src/write_weights.c" "$work/"
cc -O1 -w -DDUMP_BINARY_WEIGHTS -I"$work" -I"$src/src" -I"$src/include" "$work/write_weights.c" -o "$work/write_weights"
(cd "$work" && ./write_weights)

mkdir -p "$out"
python3 "$root/tools/rnnoise_model.py" "$work/weights_blob.bin" "$work/rnnoise_data.c" "$out"
cp "$work/rnnoise_data.h" "$out/rnnoise_data.h"
(cd "$out" && sha256sum rnnoise_small.bin)
