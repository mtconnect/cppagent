# CRA Supply-Chain Hardening (PR A) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Give every published MTConnect Agent release artifact a CycloneDX SBOM, build-provenance attestation, and checksum, and harden the CI pipeline (SHA-pinned actions, Dependabot, OSV scanning of Conan deps).

**Architecture:** Changes are confined to CI/build config — two GitHub Actions workflows, the Alpine Dockerfile, two new config/workflow files, and a committed `conan.lock`. There is no application-code change and no unit-test harness for YAML; each task is verified by a concrete local check (a pin-check script, `conan lock create`, local CycloneDX generation, a local `docker build`) plus `actionlint`, and the end-to-end attestation/upload behavior is verified post-release with `gh attestation verify`. Where a step can only be exercised on a real tag, the task says so and gives the post-release command.

**Tech Stack:** GitHub Actions, Conan 2 (2.33), conan-extensions (CycloneDX), `actions/attest-build-provenance`, `actions/attest-sbom`, `docker/build-push-action` (BuildKit SBOM/provenance), OSV-Scanner, Dependabot.

**Spec:** `docs/superpowers/specs/2026-12-18-cra-supply-chain-design.md`

## Global Constraints

- Agent release tag convention is four-part `vX.Y.Z.B`; do not change the release trigger, versioning, or packaging logic.
- SHA-pin every third-party action as `owner/repo@<40-hex-sha> # <upstream-tag>`; the comment tracks the action's own upstream tag, never the agent version.
- Published artifacts in scope: Windows `.zip`(s), Linux `.deb`(s), and the `mtconnect/agent` Docker image. macOS is build-and-test only (no packaging added). `mtconnect/demo` is out of scope.
- SBOM is CycloneDX, derived from the Conan dependency graph. The Docker `agent` image additionally gets BuildKit `sbom: true` + `provenance: true` for the Alpine OS layer.
- Provenance uses GitHub artifact attestations (OIDC); OIDC/attestations are assumed enabled at the org/repo level. Required job permissions: `id-token: write`, `attestations: write`, `contents: write`.
- SBOM/attestation steps on a tagged release must **fail the release** if they cannot produce their output (no `continue-on-error`, no silent skip).
- One `conan.lock` committed, generated from the `vs64` (Windows 64-bit) profile as the representative graph. Generation is graph resolution only (no build); run it where the `vs64`/MSVC graph resolves if a Linux runner cannot.

## Review Focus

- **Silent SBOM/attestation failure on a tagged release** — a missing/empty CycloneDX or a skipped attest step must fail the job, not ship an unsigned artifact. Covered in Task 3 (file-exists guard) and Task 4/5 (no `continue-on-error` on attest steps).
- **`conan.lock` drift from `conanfile.py`** — a stale lock makes OSV scan the wrong versions. Covered in Task 2 (a lock-freshness check that regenerates and `git diff --exit-code`s the lock).
- **Pinned SHA not matching its commented tag** — a wrong/malicious SHA defeats pinning. Covered in Task 1 (pin-check asserts 40-hex SHA; each SHA resolved against the upstream tag at pin time).
- **Attestation subject mismatch** — attesting the wrong path or image digest yields a valid-but-useless attestation. Covered in Task 4 (subject = exact uploaded file) and Task 5 (subject-digest = `build-push-action` `outputs.digest`).
- **OSV PR run blocking unrelated PRs on a new upstream CVE** — a freshly disclosed Boost/OpenSSL CVE should not wedge every PR. Covered in Task 2 (OSV is advisory/non-blocking on `pull_request`; gating only on schedule/tag).

---

### Task 1: SHA-pin all actions + Dependabot

**Files:**
- Modify: `.github/workflows/build.yml`, `.github/workflows/build-docker-image.yml`
- Create: `.github/dependabot.yml`
- Create: `tools/ci/check-action-pins.sh` (pin-check used as the task's test)

**Interfaces:**
- Produces: `tools/ci/check-action-pins.sh` — exits non-zero if any `uses:` referencing a third-party action (a `/` in the ref, excluding local `./` actions) is not pinned to a 40-hex SHA.

- [ ] **Step 1: Write the failing test** — `tools/ci/check-action-pins.sh`: grep every `uses:` line in `.github/workflows/*.yml`, ignore `./`-prefixed local refs, and fail if the ref after `@` is not `[0-9a-f]{40}`. Print each offending line.
- [ ] **Step 2: Run it, expect FAIL** — `bash tools/ci/check-action-pins.sh`; expect non-zero listing `actions/checkout@v4`, `actions/cache@v4`, `turtlebrowser/get-conan@v1.2`, `seanmiddleditch/gha-setup-vsdevenv@master`, `softprops/action-gh-release@v2`, `docker/*-action@v*`.
- [ ] **Step 3: Pin every action** — replace each `uses: owner/repo@tag` with `owner/repo@<sha> # <tag>`. Resolve each SHA from the upstream repo's release/tag at pin time; for `gha-setup-vsdevenv@master` pin the current `master` HEAD SHA and comment it `# master @ <date>`.
- [ ] **Step 4: Run it, expect PASS** — `bash tools/ci/check-action-pins.sh`; expect exit 0.
- [ ] **Step 5: Add `.github/dependabot.yml`** — ecosystems `github-actions` (dir `/`) and `docker` (dirs `/docker/alpine`, `/demo`), weekly. Dependabot keeps the pins current and updates the `# tag` comments.
- [ ] **Step 6: Lint** — run `actionlint` on both workflows (CI installs it; locally `go run github.com/rhysd/actionlint/cmd/actionlint@latest` if absent); expect no errors.
- [ ] **Step 7: Commit** — `git add .github/workflows/build.yml .github/workflows/build-docker-image.yml .github/dependabot.yml tools/ci/check-action-pins.sh && git commit`.

### Task 2: conan.lock + OSV-Scanner

**Files:**
- Create: `conan.lock`
- Create: `.github/workflows/osv-scanner.yml`
- Create: `tools/ci/check-lock-fresh.sh`

**Interfaces:**
- Consumes: pin convention from Task 1 (SHA-pin the OSV reusable workflow too).
- Produces: `conan.lock` at repo root; `tools/ci/check-lock-fresh.sh` — regenerates the lock and `git diff --exit-code`s it.

- [ ] **Step 1: Generate the lock** — `conan lock create . -pr conan/profiles/vs64 --build=missing` → produces `conan.lock`. Confirm it lists boost/libxml2/openssl/date/nlohmann_json/rapidjson/mqtt_cpp/bzip2 (+ gtest). This is graph resolution only; if the MSVC graph will not resolve on the executor's host, run this step (and the freshness check below) on a Windows runner.
- [ ] **Step 2: Write the freshness test** — `tools/ci/check-lock-fresh.sh`: run the Step 1 command to a temp file, `diff` against `conan.lock`, fail on difference.
- [ ] **Step 3: Run it, expect PASS** — `bash tools/ci/check-lock-fresh.sh`; exit 0 against the just-generated lock.
- [ ] **Step 4: Add `.github/workflows/osv-scanner.yml`** — call the OSV-Scanner reusable workflow (SHA-pinned) with `scan-args` targeting `conan.lock`. Triggers: `pull_request` (advisory — `continue-on-error` / non-gating), `schedule` weekly, and `push` tags `v*` (gating). Also run `check-lock-fresh.sh` in this workflow on `pull_request`.
- [ ] **Step 5: Lint** — `actionlint .github/workflows/osv-scanner.yml`; expect no errors.
- [ ] **Step 6: Commit** — `git add conan.lock .github/workflows/osv-scanner.yml tools/ci/check-lock-fresh.sh && git commit`.

### Task 3: Release-artifact SBOM (build.yml)

**Files:**
- Modify: `.github/workflows/build.yml` (jobs `build_windows`, `build_linux`)

**Interfaces:**
- Produces: a CycloneDX file per published artifact, named `<artifact-basename>.cdx.json`, present in the job workspace and uploaded to the draft release. Task 4 attests these.

- [ ] **Step 1: Confirm the exact command** — in a scratch checkout: `conan config install https://github.com/conan-io/conan-extensions.git` then `conan sbom:cyclonedx --help`. Record the exact invocation and CycloneDX format flag for Conan 2.33.
- [ ] **Step 2: Generate locally (the test)** — run the recorded `conan sbom:cyclonedx` against the `mtconnect_agent` build reference/graph; assert the output is valid JSON with `"bomFormat":"CycloneDX"` and contains a `boost` and an `openssl` component. Fallback if the extension command differs: `conan graph info . -pr conan/profiles/gcc --format=json` piped through a small CycloneDX converter — document whichever path works.
- [ ] **Step 3: Wire into `build_windows` and `build_linux`** — after the build step, add a `conan config install` step (cached) and an SBOM step that emits `<artifact>.cdx.json` next to each zip/.deb. Guard: fail the step if the file is missing or empty. No `continue-on-error`.
- [ ] **Step 4: Attach to the release** — add each `*.cdx.json` to the `files:` list of the existing `softprops/action-gh-release` step (tag-gated, shared==False), alongside the artifact.
- [ ] **Step 5: Lint** — `actionlint .github/workflows/build.yml`; expect no errors.
- [ ] **Step 6: Commit** — `git add .github/workflows/build.yml && git commit`.

### Task 4: Provenance + checksums for release artifacts (build.yml)

**Files:**
- Modify: `.github/workflows/build.yml` (jobs `build_windows`, `build_linux`)

**Interfaces:**
- Consumes: Task 3's `<artifact>.cdx.json` files and the existing zip/.deb artifacts.
- Produces: a `<artifact>.sha256` per artifact; provenance + SBOM attestations on each published file.

- [ ] **Step 1: Add permissions** — add `permissions: { id-token: write, attestations: write, contents: write }` to `build_windows` and `build_linux` (job-level).
- [ ] **Step 2: Checksums** — before release, generate `<artifact>.sha256` for each zip/.deb (`sha256sum`/`CertUtil`/`shasum -a 256`), add them to the release `files:` list.
- [ ] **Step 3: Provenance attestation** — add `actions/attest-build-provenance` (SHA-pinned, tag-gated) with `subject-path` = the zip/.deb glob for that job.
- [ ] **Step 4: SBOM attestation** — add `actions/attest-sbom` (SHA-pinned) with `subject-path` = the artifact and `sbom-path` = its `.cdx.json`. No `continue-on-error` on either attest step.
- [ ] **Step 5: Lint + pin-check** — `actionlint .github/workflows/build.yml` and `bash tools/ci/check-action-pins.sh`; expect no errors.
- [ ] **Step 6: Post-release verification (documented, runs on next tag)** — `gh attestation verify <artifact> --repo mtconnect/cppagent`; record the command in the task notes/PR description.
- [ ] **Step 7: Commit** — `git add .github/workflows/build.yml && git commit`.

### Task 5: Docker image SBOM + provenance (agent image)

**Files:**
- Modify: `docker/alpine/Dockerfile`, `.github/workflows/build-docker-image.yml`

**Interfaces:**
- Consumes: the conan-extensions CycloneDX invocation confirmed in Task 3 Step 1.
- Produces: a Conan-graph `agent.cdx.json` exported from the image build; BuildKit SBOM/provenance on the pushed image; provenance + SBOM attestations on the `mtconnect/agent` digest.

- [ ] **Step 1: Generate + export CycloneDX in the Dockerfile** — in the build stage, after `conan create`, `conan config install` the extensions and emit `/tmp/agent.cdx.json`; add a minimal `FROM scratch AS sbom` stage (or `--output` export) that carries the file out of the build.
- [ ] **Step 2: Local build (the test)** — `docker buildx build -f docker/alpine/Dockerfile --target <build/sbom> --output type=local,dest=./_sbom .` (or equivalent); assert `agent.cdx.json` exists, is valid CycloneDX, and contains `boost`/`openssl`.
- [ ] **Step 3: BuildKit SBOM/provenance** — on the `agent` matrix entry only, set `sbom: true` and `provenance: true` on `docker/build-push-action`; leave `demo` unchanged.
- [ ] **Step 4: Attest the image** — add `permissions: { id-token: write, attestations: write, packages: write, contents: read }`; add `actions/attest-build-provenance` with `subject-name` = the `mtconnect/agent` repo and `subject-digest` = `${{ steps.<build>.outputs.digest }}`, `push-to-registry: true`; add `actions/attest-sbom` with the exported `agent.cdx.json`. Guard the export; no `continue-on-error`.
- [ ] **Step 5: Lint + pin-check** — `actionlint .github/workflows/build-docker-image.yml` and `bash tools/ci/check-action-pins.sh`; expect no errors.
- [ ] **Step 6: Commit** — `git add docker/alpine/Dockerfile .github/workflows/build-docker-image.yml && git commit`.
