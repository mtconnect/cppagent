# CRA Supply-Chain Hardening (PR A) — Design

**Date:** 2026-12-18
**Status:** Draft, pending approval
**Scope:** This is PR A of a three-PR effort to begin EU Cyber Resilience Act (CRA) compliance for the MTConnect C++ Agent. PR A covers the supply-chain gaps (SBOM, artifact provenance, CI hardening). PR B (SECURITY.md policy content) and PR C (hardening guide) are separate and out of scope here.

## Intent and why

The agent is distributed as source, a GitHub release (Windows `.zip`, Linux `.deb`), and Docker Hub images. Under the CRA, products with digital elements need a bill of materials, tamper-evident release artifacts, and a secured build/release pipeline. Today none of the published artifacts carries an SBOM, a checksum, a signature, or provenance, and the CI pipeline pins third-party actions by mutable tags (one by `@master`). PR A closes those gaps using the lowest-friction mechanisms available to a GitHub-hosted OSS project, so that every future tagged release is independently verifiable and its dependency set is machine-readable.

## Goals

- Every release build emits a CycloneDX SBOM derived from the Conan dependency graph, attached to the GitHub release and to the Docker image.
- Every published artifact (zip, `.deb`, Docker image) carries GitHub build-provenance attestation and a SHA-256 checksum.
- All GitHub Actions are pinned to immutable commit SHAs, with a comment recording the upstream tag each SHA corresponds to.
- Dependency vulnerabilities are surfaced continuously: Dependabot for the `github-actions` and `docker` ecosystems; OSV-Scanner for the Conan dependencies (which Dependabot cannot scan).

## Non-goals / anti-goals

- **Non-goal:** changing the release trigger, versioning, or packaging logic. The agent's own release tag convention is four-part `vX.Y.Z.B` and stays as-is.
- **Non-goal:** SECURITY.md content and the operator hardening guide (PR B / PR C).
- **Non-goal:** keyless signing with cosign/sigstore. GitHub attestations were chosen explicitly (see Approaches).
- **Anti-goal:** introducing a build step that can silently fail-open — SBOM/attestation steps on a tagged release must fail the release if they cannot produce their output, not skip quietly.
- **Anti-goal:** blocking normal PR CI on newly-discovered upstream CVEs in a way that halts unrelated development — OSV findings should be visible on PRs and on release tags, with the draft release + manual publish as the human gate, without wedging every PR. (Exact gating left to the builder; see Open questions.)

## Constraints

- Build is Conan 2 + CMake; dependencies are declared in `conanfile.py` (boost, libxml2, openssl, date, nlohmann_json, rapidjson, mqtt_cpp, bzip2, optional mruby; gtest is test-only).
- There is no `conan.lock` in the repo today; OSV-Scanner's Conan support reads a lockfile, so one must be generated and committed.
- Release artifacts are produced in GitHub Actions (`.github/workflows/build.yml`): Windows `.zip` and Linux `.deb`, attached to a **draft** release on `v*` tags, shared=False only.
- Docker images **are built and pushed in CI** (`.github/workflows/build-docker-image.yml`) on `v*.*.*` tags, despite a stale comment in that file claiming the build is done locally. Confirmed Dec 2026.
- GitHub attestation actions require job permissions `id-token: write` and `attestations: write` (plus `contents: write` for the release upload), and only work for artifacts built within the same workflow run.
- `gha-setup-vsdevenv` is currently `@master`; its repo must be pinned to a specific commit SHA.

## Approaches considered

### SBOM generation
1. **conan-extensions CycloneDX (chosen).** Install the official `conan-extensions` and emit CycloneDX from the resolved graph during the release build. Graph-accurate, maintained alongside Conan, matches exactly what is linked. *Trade-off:* adds a `conan config install` step; the exact subcommand/hook name must be verified against the installed Conan version at build time.
2. **`conan graph info --format=json` + third-party converter (`cyclonedx-conan`).** Works without extensions but relies on a less-maintained PyPI converter and a second data transformation. Rejected: more moving parts, weaker provenance.
3. **Syft against the built image/filesystem.** Scans installed files rather than the dependency graph; good for the Docker image but misses the precise Conan versions and would diverge from the zip/`.deb` SBOM. Rejected as the primary source; may still be used as the Docker `sbom: true` path which uses BuildKit's own generator.

### Artifact provenance
1. **GitHub build attestations (chosen).** `actions/attest-build-provenance` for files and image digest, `actions/attest-sbom` for the CycloneDX docs. OIDC-based, no key management, verifiable with `gh attestation verify`. This is the mechanism the gap analysis named as "the easiest fix."
2. **cosign keyless (sigstore).** More portable off-GitHub but adds Fulcio/Rekor concepts and verification tooling for consumers. Rejected for now; can be layered later if a non-GitHub consumer needs it.

### Conan dependency scanning
1. **OSV-Scanner against a committed `conan.lock` (chosen).** OSV has first-class Conan lockfile support; runs as a reusable workflow on PRs and a weekly schedule. Dependabot has no Conan ecosystem, so this is the only maintained option that covers boost/openssl/libxml2/etc.
2. **Trivy filesystem/image scan.** Overlaps with OSV but is image-centric and noisier for a source dependency graph. Rejected as redundant with OSV + Docker SBOM.

## The how, as decided

- **SBOM:** generate one Conan-graph CycloneDX JSON per release artifact build in `build.yml`, name it to match the artifact and agent version (`vX.Y.Z.B`), upload it to the draft release, and attest it. For the `mtconnect/agent` Docker image: generate the Conan-graph CycloneDX inside the Alpine Dockerfile and export it from the build for `attest-sbom`, **and** enable BuildKit `sbom: true` + `provenance: true` on `build-push-action` for the Alpine OS layer; attest the pushed digest. The `mtconnect/demo` image is out of scope.
- **Provenance + checksums:** add `actions/attest-build-provenance` and `actions/attest-sbom` to the release jobs in both workflows; generate a per-artifact `.sha256` file alongside each published asset in the job that produces it, and attach it to the release (my call — see Decisions; avoids a cross-job aggregation step and keeps attestation local to where each file exists). Add the required `permissions:` blocks.
- **CI hardening:** replace every `uses:` tag reference with `owner/repo@<sha> # vX.Y.Z` across both workflows, including `seanmiddleditch/gha-setup-vsdevenv@master` → a pinned SHA. Add `.github/dependabot.yml` (`github-actions`, `docker`, weekly). Add an OSV-Scanner workflow and a committed `conan.lock` generated from `conanfile.py`.

## Decisions from builder-check (2026-12-18)

A fresh reviewer read this doc against the workflows and Dockerfiles. Settled here (my calls):

- **Checksums:** per-artifact `.sha256` files in each producing job, not one aggregated `SHA256SUMS` — no extra cross-job aggregation, attestation stays where the file is built.
- **macOS:** stays build-and-test only; PR A does not add macOS packaging. SBOM/attestation cover published artifacts only.
- **conan.lock for OSV:** generate one lock from the `vs64` (Windows 64-bit) profile as the representative graph (maintainer's choice). Lock generation is graph resolution only (no build); run it where the `vs64`/MSVC graph resolves if a Linux runner cannot.
  - **Correction (2026-12-18, during execution):** two refinements the original ruling missed.
    1. **The lock must NOT sit at the repo root.** Conan auto-applies a `conan.lock` found next to the `conanfile.py`, so a committed root lock pins *every* build to that one graph and fails any job whose graph differs — e.g. Boost pulls `libbacktrace/cci.20210118` on macOS/Linux/Docker but not on Windows, so a `vs64` root lock breaks all non-Windows jobs with `Requirement 'libbacktrace/...' not in lockfile`. The lock therefore lives at **`conan/conan.lock`** (OSV identifies it by basename regardless of directory) and the build is left to resolve freely, as it did before PR A.
    2. **The graph is NOT profile-independent across OS.** Direct `requires()` in `conanfile.py` are unconditional, but transitive deps are not (`libbacktrace` above). So the `vs64` lock is faithful to the Windows artifact but *undercounts* the Linux `.deb`/Docker/Pi artifacts that actually ship `libbacktrace`.
  - **Resolution (2026-12-18, maintainer):** commit and scan **two** locks, one per target OS, rather than pick a single representative profile:
    - `conan/locks/windows/conan.lock` (profile `vs64`, 15 packages)
    - `conan/locks/linux/conan.lock` (profile `gcc`, 16 packages — adds `libbacktrace/cci.20210118`)
    They differ by exactly that one package today. OSV's `scan` and `scan-pr` jobs pass `--lockfile` for both; `lock-fresh` runs a per-OS matrix (vs64 on `windows-latest`, gcc on `ubuntu-latest`) because each profile's `include(default)` resolves only where the host default compiler matches. `check-lock-fresh.sh` takes `CONAN_LOCK_PROFILE` + `CONAN_LOCK_FILE` to verify either.
  - **Freshness check is drift-proof (base-lock).** The check re-resolves with the committed lock as the `--lockfile` base, not a fresh resolution, so it fails only when `conanfile.py` genuinely drifts (a dep added/removed/bumped past the lock) — not when conancenter merely publishes a newer in-range version or recipe revision. Refreshing to newer versions is a deliberate `conan lock create --update`. Both profiles also use `[platform_tool_requires]` (and vs64 `[replace_tool_requires]`) for cmake, so each lock records `cmake/>…#platform`, not a cmake package; the off-platform equivalent profiles used to reproduce the locks must mirror those sections.

Resolved by the maintainer (2026-12-18):

- **Docker-image SBOM:** **both** — generate the Conan-graph CycloneDX inside the Alpine Dockerfile build and export it for `attest-sbom`, *and* enable BuildKit `sbom: true` + `provenance: true` on `build-push-action` for the OS-package layer.
- **demo image:** **out of scope for PR A.** Only `mtconnect/agent` (docker/alpine/Dockerfile) receives provenance + SBOM; `mtconnect/demo` is left unchanged.
- **OIDC / artifact-attestations:** assumed **enabled** at the org/repo level; proceed with `actions/attest-*` as the mechanism.

**Static-linking note (affects the Docker-image SBOM decision):** the agent's C++ dependencies (boost, openssl, libxml2, …) are linked into the binary, so a filesystem/image scan (BuildKit `sbom: true`, Syft) will *not* detect them as components. Only the Conan-graph CycloneDX captures the real dependency set; BuildKit's SBOM adds the Alpine OS-package layer the Conan graph omits.

## Left to the builder

- Verify the exact conan-extensions CycloneDX command/hook for the Conan 2 version used in CI, and wire it so a failure fails the release.
- Decide OSV gating: advisory-only on PRs vs. release-gating, and how to keep `conan.lock` in sync with `conanfile.py` (regeneration step or CI check).
- Confirm each **published** artifact attaches its own SBOM and that attestation runs once per artifact with the correct subject. macOS is build-and-test only today and PR A does not add macOS packaging (my call — see Decisions); SBOM/attestation therefore apply to the Windows `.zip`(s), Linux `.deb`(s), and the Docker image(s) only.
- Pick concrete pinned SHAs for every action at implementation time (current tags recorded in the comments).
- Leave the 90-day `RELEASE_GITHUB_TOKEN` note in `build.yml` untouched unless attestation permissions require a change.
