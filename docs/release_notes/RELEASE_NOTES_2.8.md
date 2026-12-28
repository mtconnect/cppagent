# MTConnect C++ Agent — Release 2.8.0.1

**Released:** 2026-09-02 · **Previous release:** 2.7.0.13

This release adds microsecond resolution to the response header timestamp, introduces
optional runtime resource monitoring, and fixes a file-descriptor leak in the REST
streaming path, along with a round of cross-platform build fixes.

## ✨ Enhancements

- **Microsecond `creationTime` in the response header** (#617, #618) — The MTConnect
  header `creationTime` is now emitted at microsecond resolution (`GMT_UV_SEC`) instead
  of whole seconds in both the XML and JSON printers. Clients that correlate documents
  by header time now get sub-second precision.
- **Runtime resource monitoring** — A new `MonitorResources` configuration option
  (default: `false`) periodically logs process health: open file-descriptor count and
  resident memory (RSS), each with a high-water mark and a least-squares growth
  "suspect" flag to help catch leaks in the field.

## 🐛 Bug Fixes

- **Fixed a file-descriptor leak in the REST sink** — Streaming (interval) requests
  formed a reference cycle between the HTTP session and its `AsyncObserver` (the session
  held the observer's completion handler; the observer held a `shared_ptr` back to the
  session). On client disconnect the socket was shut down but never destroyed, so the fd
  lingered. `HttpSession::close()` now cancels its observers to break the cycle, matching
  the existing HTTPS path.
- **Fixed missing include in `message_mapper`.**
- **Removed a libxml2 deprecation warning** — replaced deprecated `_xmlBuffer::content`
  field access with the `xmlBufferContent()` / `xmlBufferLength()` accessors.

## 🔧 Build System

- **Require CMake > 4.3** — resolves generator issues with Visual Studio 2026.
- **Windows build fixes** — corrected `*NIX`-only includes leaking into `utilities` on
  Windows; removed the Win32 file-size warning.
- **macOS** — removed the hardcoded macOS 15.0 deployment target; the build now follows
  the toolchain/SDK default.
- Removed a redundant `unistd.h` include that broke some builds.

## 🧹 Housekeeping

- Codebase reformatted with clang-format.

---

**Full commit range:** [`v2.7.0.13...v2.8.0.1`](https://github.com/mtconnect/cppagent/compare/v2.7.0.13...v2.8.0.1)
