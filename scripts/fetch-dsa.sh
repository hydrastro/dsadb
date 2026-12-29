#!/bin/sh
set -eu
revision=e1997569bf7670a950acea1415c8b65407bbd77e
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
