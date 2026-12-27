# MTConnect C++ Agent — Release 2.8.0.9

**Released:** 2026-12-27 · **Previous release:** 2.8.0.7

This release adds MTConnect Exchange Package downloads, moves the agent's MQTT support from
the unsupported `mqtt_cpp` library to `async_mqtt`, and upgrades Boost to 1.91.0. It also fixes
configuration reloads that could hang or break Ruby transforms, along with bugs in timestamp
handling, historical queries, and plugin shutdown. Release artifacts now ship with SBOMs,
checksums, and signed build provenance.

> **Release 2.8.0.8 was withdrawn.** Its MQTT support could crash the agent or stop publishing
> while the agent kept running. This release includes everything from 2.8.0.8 with those
> problems fixed. **If you installed 2.8.0.8, please upgrade.**

## ✨ Enhancements

- **MTConnect Exchange Package (MEP 1.0) downloads** (#633) — New `/current/mep` and
  `/sample/mep` endpoints, each also available per device, return a `.mep` ZIP with Probe
  and Streams XML, a manifest, provenance, and SHA-256 hashes for offline inspection. Use
  `at`, `from`/`to`, and `path` to select data, and `includeAssets=true` to include assets.
  The ZIP is built in memory, so limit the range for large buffers. See the README.
- **MQTT now uses `async_mqtt`** (#642, #650) — The MQTT sinks, the MQTT adapter, and the MQTT
  broker adapter were ported from `mqtt_cpp` to
  [`async_mqtt`](https://github.com/redboltz/async_mqtt) 10.3.1. No configuration options
  changed. The agent's outbound MQTT connections use MQTT 3.1.1, and each one runs on its own
  thread.

## 🐛 Bug Fixes

- **Fixed `agent.cfg` reloads that hung** (#650) — An agent using MQTT could stop responding
  when it reloaded its configuration. The MQTT sink could delay the restart by up to 10
  minutes, and the MQTT adapter and MQTT broker adapter could prevent it completely.
- **Fixed Ruby transforms after a configuration reload** (#650) — Reloading `agent.cfg` left
  the agent without a usable Ruby VM, so Ruby transforms could fail or crash the agent.
- **Fixed a crash in timestamp extraction** — An entry that carried a timestamp but no data
  tokens caused a null-pointer dereference.
- **Fixed historical queries after the buffer rolls over** (#633) — A request for the state
  at an earlier sequence (`at`) could start from the wrong checkpoint once the oldest
  checkpoint had been discarded.
- **Fixed plugin unload order at shutdown** (#642) — Plugin libraries are now unloaded last.
  Unloading them earlier could crash statically linked agents that load plugins.

## 📖 Documentation

- **Corrected the HTTPS example in the README** — The old example used setting names the agent
  does not recognize (`PrivateKeyFile`, `CertificateFile`, `VerifyClientCertificate`). The
  correct names are `TlsCertificateChain`, `TlsPrivateKey`, and `TlsVerifyClientCertificate`.
  **If you followed the old example, check that HTTPS is on.** It also requires `TlsDHKey`. If
  any required setting is missing, the agent starts without HTTPS and does not log an error.
- **Corrected the MQTT example in the README** — There are now separate examples for reading
  from a broker (`Protocol = mqtt`) and publishing to one (`MqttService`).

## 🔒 Security & Supply Chain

- **SBOMs, checksums, and provenance** (#634) — Release artifacts include a CycloneDX SBOM
  and SHA-256 checksums, and carry signed provenance and SBOM attestations that can be
  checked with `gh attestation verify`.
- **Dependency vulnerability scanning** (#634) — OSV-Scanner checks the Linux and Windows
  Conan dependency graphs in CI.
- **Hardened CI** (#634, #643) — GitHub Actions are pinned to commit SHAs, Dependabot is
  enabled, and workflow permissions are declared explicitly.
- **Security policy** (#635) — `SECURITY.md` was revised for the EU Cyber Resilience Act.

## 🔧 Build System

- **Dependencies** — Boost 1.88.0 → 1.91.0, `mqtt_cpp` replaced by `async_mqtt` 10.3.1, and
  `miniz` 3.1.1 added for MEP packaging.
- **Faster builds** (#644) — Adds a precompiled header (`AGENT_ENABLE_PCH`) and automatic use
  of `ccache`/`sccache` when installed (`AGENT_ENABLE_CCACHE`). Both are on by default.
- **New build guide** (#650) — `BUILD.md` covers Windows, macOS, Linux, and Docker. It replaces
  `BUILD.TXT` and the old `build_*.bat` scripts.
- **Clang on Linux** (#650) — The `clang` Conan profile now selects Clang even when the default
  profile detects GCC.
- **Docker** — The base image moves to Alpine 3.25 (#636, #646), and the `amd64` and `arm64`
  images are built on native runners instead of under emulation.

### If you link against the agent library

- Static builds now produce a second library, `agent_mqtt`, alongside `agent_lib`. The Conan
  package exports both. Static executables that need MQTT must also include
  `mtconnect/mqtt/register_mqtt.hpp`, or the MQTT sinks and adapters will not be registered.
- Boost.Asio is now compiled once inside `agent_lib`. Code that includes Asio headers must
  define `BOOST_ASIO_SEPARATE_COMPILATION`, plus `BOOST_ASIO_DYN_LINK` for shared builds.
  The Conan package sets these for you.

---

**Full commit range:** [`v2.8.0.7...v2.8.0.9`](https://github.com/mtconnect/cppagent/compare/v2.8.0.7...v2.8.0.9)
