#!/usr/bin/env bash
# CRA supply-chain guard: conan.lock must stay in sync with conanfile.py so
# the OSV scan sees the real dependency versions. Regenerate the lock from the
# representative profile and fail if it differs from the committed one.
#
# CI (Windows) uses conan/profiles/vs64. On a host whose default profile is not
# MSVC (vs64 does include(default)), set CONAN_LOCK_PROFILE to an equivalent
# MSVC/Windows profile. The lockfile content is profile-independent (it records
# the resolved graph, not settings), so any such profile yields the same lock.
set -euo pipefail

profile="${CONAN_LOCK_PROFILE:-conan/profiles/vs64}"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

conan lock create . -pr "$profile" --lockfile-out "$tmp/conan.lock" >/dev/null 2>&1

# Conan stamps each recipe revision with a non-deterministic "%<timestamp>"
# (the local export time for recipes not pinned in a remote), so a raw diff is
# falsely "stale". Compare on the stable identity name/version#revision, which
# is also all the OSV scan depends on.
norm() { sed -E 's/%[0-9]+(\.[0-9]+)?//g' "$1"; }

if ! diff -u <(norm conan.lock) <(norm "$tmp/conan.lock"); then
  echo "ERROR: conan.lock is stale (dependency set changed). Regenerate with: conan lock create . -pr $profile" >&2
  exit 1
fi
echo "OK: conan.lock matches the $profile dependency graph."
