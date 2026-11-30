#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "${BASH_SOURCE[0]}")"
here=$PWD
n=100000
for name in revised/width1 revised/width8; do
    if [[ -e "$name" || -L "$name" ]]; then
        printf 'Refusing to overwrite %s\n' "$name" >&2
        exit 1
    fi
done
for bin in build/hybrid_seed build/engine/zyx-scan-convert; do
    [[ -x "$bin" ]] || { printf 'Build %s first\n' "$bin" >&2; exit 1; }
done
scratch=$(mktemp -d "$here/fixture-build.XXXXXXXX")
trap 'rm -rf -- "$scratch"' EXIT
build/hybrid_seed seed "$scratch/base.db" "$n"
for width in 1 8; do
    mkdir -p "$scratch/width$width"
    sample="$scratch/width$width/stripe.db"
    build/engine/zyx-scan-convert "$scratch/base.db" "$sample" --field-cohort "$width"
    build/hybrid_seed stripe "$sample" "$n"
    cp -- "$sample" "$scratch/check.db"
    build/hybrid_seed verify-stripe "$scratch/check.db" "$n"
    rm -- "$scratch/check.db"
done
mkdir -p revised
for width in 1 8; do
    mkdir -- "revised/width$width"
    mv -- "$scratch/width$width/stripe.db" "revised/width$width/stripe.db"
done
