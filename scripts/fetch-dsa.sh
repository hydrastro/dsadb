#!/bin/sh
set -eu
revision=89d67ce1417fa0e2f115034e9b329c5fc9841486
project=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
destination="$project/deps/dsa"
if [ -e "$destination" ]; then
    actual=$(git -C "$destination" rev-parse HEAD)
    if [ "$actual" != "$revision" ]; then
        printf '%s\n' "Existing deps/dsa has a different revision; leaving it untouched." >&2
        exit 1
    fi
    printf '%s\n' "Using existing DSA checkout at $revision"
    exit 0
fi
mkdir -p "$project/deps"
git clone https://github.com/hydrastro/dsa.git "$destination"
git -C "$destination" checkout --detach "$revision"
