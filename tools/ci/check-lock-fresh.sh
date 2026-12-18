#!/usr/bin/env bash
# CRA supply-chain guard: a committed OSV lock must stay in sync with
# conanfile.py so the OSV scan sees the real dependency versions. Regenerate
# the lock from its profile and fail if it differs from the committed one.
#
# The locks live under conan/locks/<platform>/conan.lock, NOT the repo root:
# Conan auto-applies a conan.lock found next to the conanfile, which would pin
# every build to one graph and break platforms whose graph differs. These locks
# are for OSV only. OSV identifies each by its basename (conan.lock).
#
# The dependency graph is OS-dependent for transitive deps (e.g. Boost pulls
# libbacktrace on Linux/macOS but not Windows), so one lock per target OS is
# committed and each is verified against its own profile:
#   CONAN_LOCK_PROFILE / CONAN_LOCK_FILE select which pair to check.
#     windows: conan/profiles/vs64  -> conan/locks/windows/conan.lock
#     linux:   conan/profiles/gcc   -> conan/locks/linux/conan.lock
# Each profile's include(default) resolves only where the host default compiler
# matches, so run each on the matching runner (vs64 on Windows, gcc on Linux).
# The resolved graph is the same for any profile of that OS (settings other than
# os do not change the package set), so an equivalent inline profile reproduces
# the committed lock off-platform.
set -euo pipefail

profile="${CONAN_LOCK_PROFILE:-conan/profiles/vs64}"
lockfile="${CONAN_LOCK_FILE:-conan/locks/windows/conan.lock}"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

# Re-resolve using the committed lock as the BASE (--lockfile), not a fresh
# resolution. This holds the already-locked versions, so the check only fails
# when conanfile.py genuinely drifts from the lock (a dep added, removed, or
# bumped past the locked version). It will NOT fail just because conancenter
# published a newer in-range version or recipe revision — refreshing to newer
# versions is a deliberate `conan lock create --update`, not a CI failure.
# Pin BOTH host and build profiles to the same OS. Some deps add build tools
# only when the BUILD machine is that OS — e.g. OpenSSL on Windows tool_requires
# nasm + strawberryperl (perl) to compile. With a single -pr the build context
# falls back to the host default profile, so off-platform regeneration would
# miss them; -pr:b makes the build context explicit and matches the CI runner.
if ! conan lock create . -pr:h "$profile" -pr:b "$profile" --lockfile "$lockfile" --lockfile-out "$tmp/conan.lock" > "$tmp/conan.out" 2>&1; then
  echo "ERROR: 'conan lock create' failed for profile=$profile lockfile=$lockfile:" >&2
  cat "$tmp/conan.out" >&2
  exit 1
fi

# Conan stamps each recipe revision with a non-deterministic "%<timestamp>"
# (the local export time for recipes not pinned in a remote), so a raw diff is
# falsely "stale". Compare on the stable identity name/version#revision, which
# is also all the OSV scan depends on.
norm() { sed -E 's/%[0-9]+(\.[0-9]+)?//g' "$1"; }

if ! diff -u <(norm "$lockfile") <(norm "$tmp/conan.lock"); then
  echo "ERROR: $lockfile is stale (conanfile.py changed the dependency set). Regenerate with: conan lock create . -pr:h $profile -pr:b $profile --update --lockfile-out $lockfile" >&2
  exit 1
fi
echo "OK: $lockfile matches the $profile dependency graph."
