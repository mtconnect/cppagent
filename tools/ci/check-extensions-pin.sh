#!/usr/bin/env bash
# CRA supply-chain guard: conan-extensions must be installed from a
# commit-pinned local checkout, never floating at the remote default branch —
# its sbom:cyclonedx hook runs inside the signing/release path (id-token +
# attestations write), so unpinned remote code there is a supply-chain hole.
#
# Fails if any workflow or Dockerfile does `conan config install <remote .git url>`.
# The pinned form is: git clone <url> <dir>; git -C <dir> checkout <sha>; conan config install <dir>
set -uo pipefail

status=0
while IFS= read -r m; do
  echo "UNPINNED conan-extensions install: $m"
  status=1
done < <(grep -rnE 'conan config install[[:space:]]+https?://[^[:space:]]+\.git' .github/workflows docker 2>/dev/null)

[[ $status -eq 0 ]] && echo "OK: no floating (unpinned) conan-extensions installs."
exit $status
