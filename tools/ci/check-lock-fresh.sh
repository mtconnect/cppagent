#!/usr/bin/env bash
# CRA supply-chain guard: conan/conan.lock must stay in sync with conanfile.py
# so the OSV scan sees the real dependency versions. Regenerate the lock from
# the representative profile and fail if it differs from the committed one.
#
# The lock lives at conan/conan.lock, NOT the repo root, on purpose: Conan
# auto-applies a conan.lock found next to the conanfile, which would pin every
# build to this one graph and break platforms whose graph differs (e.g. Boost
# pulls libbacktrace on Linux/macOS but not Windows). This lock is for OSV only.
#
# CI (Windows) uses conan/profiles/vs64. On a host whose default profile is not
# MSVC (vs64 does include(default)), set CONAN_LOCK_PROFILE to an equivalent
# MSVC/Windows profile. The resolved graph is the same for any Windows/MSVC
# profile, so an equivalent one reproduces the real vs64 lock; a different OS
# (e.g. gcc/Linux) would resolve a different graph.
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

if ! diff -u <(norm conan/conan.lock) <(norm "$tmp/conan.lock"); then
  echo "ERROR: conan/conan.lock is stale (dependency set changed). Regenerate with: conan lock create . -pr $profile --lockfile-out conan/conan.lock" >&2
  exit 1
fi
echo "OK: conan/conan.lock matches the $profile dependency graph."
