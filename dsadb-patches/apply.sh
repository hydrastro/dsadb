#!/bin/sh
# Applies every NNNN-*.patch beside this script to a checkout, in order, one
# commit per patch, made as you (your git user.name and user.email). Each
# commit's message is the patch's .msg file (first line: the subject).
#
#   sh apply.sh [REPO]               apply and commit (REPO: the checkout, default .)
#   sh apply.sh --no-commit [REPO]   apply and stage only, for review
#
# Nothing changes unless the whole series applies: it is tried first on a
# scratch index, each patch on top of the ones before it. A patch whose
# context moved is merged three ways; a conflict stops the script with the
# files marked.
set -eu

commit=1
if [ "${1:-}" = "--no-commit" ]; then commit=0; shift; fi
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
cd "${1:-.}"
git rev-parse --is-inside-work-tree >/dev/null 2>&1 || { echo "apply.sh: not a git checkout" >&2; exit 1; }
cd "$(git rev-parse --show-toplevel)"
if [ -n "$(git status --porcelain --untracked-files=no)" ]; then
    echo "apply.sh: commit or stash your changes first (git status)" >&2
    exit 1
fi

patches=$(ls "$here"/[0-9][0-9][0-9][0-9]-*.patch 2>/dev/null) || true
[ -n "$patches" ] || { echo "apply.sh: no patches beside this script" >&2; exit 1; }

scratch=$(mktemp)
trap 'rm -f "$scratch"' EXIT
GIT_INDEX_FILE=$scratch git read-tree HEAD
for p in $patches; do
    if ! GIT_INDEX_FILE=$scratch git apply --cached "$p" 2>/dev/null &&
       ! GIT_INDEX_FILE=$scratch git apply --cached --3way "$p" >/dev/null 2>&1; then
        echo "apply.sh: $(basename "$p") does not apply here; nothing was changed" >&2
        GIT_INDEX_FILE=$scratch git apply --cached --3way "$p" || true
        exit 1
    fi
done

for p in $patches; do
    if ! git apply --index "$p" 2>/dev/null && ! git apply --index --3way "$p"; then
        echo "apply.sh: $(basename "$p") left conflicts; resolve them, then commit" >&2
        exit 1
    fi
    if [ "$commit" = 1 ]; then
        msg=${p%.patch}.msg
        if [ -f "$msg" ]; then git commit -q -F "$msg"; else git commit -q -m "$(basename "$p" .patch)"; fi
        echo "committed: $(git log -1 --format=%s)"
    else
        echo "staged: $(basename "$p")"
    fi
done
