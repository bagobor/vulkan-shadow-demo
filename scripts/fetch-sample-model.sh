#!/usr/bin/env bash
# Fetch Khronos glTF sample models that ship as a .gltf with separate textures
# (FlightHelmet, Sponza), which the single-file download in CMakeLists.txt does
# not cover. Each lands in assets/models/gltf/<Name>/, where the scene files
# look for it. Pinned to the same upstream commit as -DVSD_SAMPLE_MODELS, so
# git's own object hashes are the integrity check.
#
#   scripts/fetch-sample-model.sh FlightHelmet Sponza
set -euo pipefail

COMMIT=90d7ede14c7e280af263824604b427a1ca02cb66
REPO=https://github.com/KhronosGroup/glTF-Sample-Assets.git

if [ "$#" -eq 0 ]; then
    echo "usage: $0 MODEL [MODEL...]   (for example: FlightHelmet Sponza)" >&2
    exit 2
fi

root="$(cd "$(dirname "$0")/.." && pwd)"
dest="$root/assets/models/gltf"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

git -C "$work" init -q
git -C "$work" remote add origin "$REPO"
git -C "$work" sparse-checkout set --no-cone $(printf '/Models/%s/glTF/ ' "$@")
git -C "$work" fetch -q --depth 1 --filter=blob:none origin "$COMMIT"
git -C "$work" checkout -q FETCH_HEAD

mkdir -p "$dest"
for model in "$@"; do
    src="$work/Models/$model/glTF"
    if [ ! -d "$src" ]; then
        echo "error: no glTF folder for '$model' at $COMMIT" >&2
        exit 1
    fi
    rm -rf "${dest:?}/$model"
    cp -R "$src" "$dest/$model"
    echo "$model -> assets/models/gltf/$model ($(ls "$dest/$model" | wc -l | tr -d ' ') files)"
done
