#!/usr/bin/env bash
# CRA supply-chain guard: every third-party GitHub Action referenced by a
# workflow must be pinned to an immutable 40-hex commit SHA (a mutable tag
# or branch is rejected). Local actions (./ or ../) are exempt because they
# live in this repo. A trailing "# vX.Y.Z" comment on the pinned line is
# allowed and ignored.
#
# Exit 0 if all refs are pinned; exit 1 (listing offenders) otherwise.
set -uo pipefail

shopt -s nullglob
files=(.github/workflows/*.yml .github/workflows/*.yaml)
status=0

for f in "${files[@]}"; do
  while IFS= read -r line; do
    ref="${line#*uses:}"
    # drop trailing comment, surrounding whitespace, and quotes
    ref="$(printf '%s' "$ref" | sed -E 's/#.*$//; s/^[[:space:]]+//; s/[[:space:]]+$//; s/^["'\'']//; s/["'\'']$//')"
    case "$ref" in
      ./*|../*|"") continue ;;
    esac
    sha="${ref##*@}"
    if [[ "$ref" != *@* ]] || ! [[ "$sha" =~ ^[0-9a-f]{40}$ ]]; then
      echo "UNPINNED: $f: $ref"
      status=1
    fi
  done < <(grep -E '^[[:space:]]*-?[[:space:]]*uses:[[:space:]]' "$f")
done

if [[ $status -eq 0 ]]; then
  echo "OK: all actions pinned to a 40-hex commit SHA."
fi
exit $status
