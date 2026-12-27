# Building the MTConnect C++ Agent

The agent is built with [Conan 2](https://docs.conan.io/2/), which fetches or builds every
third-party library, and [CMake](https://cmake.org/). The same commands work on all three
supported platforms; only the prerequisites and the Conan profile change.

- [Quick reference](#quick-reference)
- [Windows](#windows)
- [macOS](#macos)
- [Linux](#linux)
- [Packages and tests](#packages-and-tests)
- [Development builds](#development-builds)
- [Build options](#build-options)
- [Docker](#docker)
- [Troubleshooting](#troubleshooting)

## Quick reference

| Platform | Built in CI with (December 2026) | Architectures in CI | Profile |
| --- | --- | --- | --- |
| Windows | Visual Studio 2026 (MSVC 19.52), CMake 4.5, Windows Server 2025 | x64, x86 | `vs64`, `vs32`, `vs64shared` |
| macOS | Apple Clang 21, CMake 4.5, macOS 26 | arm64 | `macos` |
| Linux | GCC 15.2, CMake 4.5, Ubuntu 26.04 | x86_64, arm64 | `gcc` |

These are the environments known to work, not minimum versions. The authoritative setup is
[`.github/workflows/build.yml`](.github/workflows/build.yml).

Every platform needs:

- Git
- Python 3 and Conan 2 (CI uses 2.36)
- CMake on the `PATH`. Conan runs `cmake --version` before it does anything else, so the
  build fails without it. Use 4.3 or later on Windows and 4.0 or later on macOS. On Linux,
  Conan downloads a newer CMake if yours is too old.
- A compiler with C++20 support
- Ruby with `rake`, to build the embedded mruby library. It is not needed if you turn Ruby
  off with `-o "&:with_ruby=False"`.

Get the source first:

```bash
git clone https://github.com/mtconnect/cppagent.git
```

```bash
cd cppagent
```

Run all of the commands below from this directory. The first build can take a long time
because Conan compiles any dependency that has no prebuilt binary for your compiler. Later
builds reuse the Conan cache.

## Windows

### Prerequisites

1. Visual Studio 2026 with the **Desktop development with C++** workload.
2. [CMake](https://cmake.org/download/) 4.3 or later.
3. [Python 3](https://www.python.org/downloads/windows/).
4. Ruby, which includes `rake`, from [RubyInstaller](https://rubyinstaller.org/).
5. [Git for Windows](https://git-scm.com/download/win).

Open the **x64 Native Tools Command Prompt** (or the **x86** one for a 32-bit build), then
install Conan and create the default profile:

```bat
pip install conan
```

```bat
conan profile detect
```

### Build

64-bit, static:

```bat
conan create . --build=missing -pr conan/profiles/vs64
```

32-bit, static:

```bat
conan create . --build=missing -pr conan/profiles/vs32
```

64-bit, shared library:

```bat
conan create . --build=missing -pr conan/profiles/vs64shared -o "&:shared=True"
```

Notes:

- The static profiles link the static C++ runtime, so the executable does not need the
  Visual C++ redistributable. Shared builds must use the dynamic runtime, which
  `vs64shared` selects.
- The default target is Windows 10 / Server 2016 or later (`winver=0x0A00`).
- For the `vs32` profile, the tests are compiled but not run, because Conan treats x86 on
  an x64 machine as a cross-build.
- `vs64debug`, `vs32debug`, `vs64relwithdebinfo` and `vs32shared` profiles also exist but
  are not built in CI. With `vs32shared`, add `-o "&:shared=True"`.

## macOS

### Prerequisites

Install the Xcode command line tools:

```bash
xcode-select --install
```

Install Conan and CMake with [Homebrew](https://brew.sh/):

```bash
brew install conan cmake
```

Create the default Conan profile:

```bash
conan profile detect
```

### Build

Static:

```bash
conan create . --build=missing -pr conan/profiles/macos
```

Shared library:

```bash
conan create . --build=missing -pr conan/profiles/macos -o "&:shared=True"
```

To run the result on an older macOS release than the one you build on, set the deployment
target before building. CI uses 15.0:

```bash
export MACOSX_DEPLOYMENT_TARGET=15.0
```

The `xcode` profile uses the Xcode generator instead of Makefiles. It is not built in CI.

## Linux

### Prerequisites

On Ubuntu:

```bash
sudo apt update
```

```bash
sudo apt install -y build-essential cmake git python3 pipx autoconf automake ruby rake
```

Install Conan in its own environment, because current Ubuntu releases block `pip` from
installing into the system Python:

```bash
pipx install conan
```

```bash
pipx ensurepath
```

Open a new shell so that `conan` is on the `PATH`, then create the default profile:

```bash
conan profile detect
```

For Alpine, see the package list in [`docker/alpine/Dockerfile`](docker/alpine/Dockerfile).

### Build

Static:

```bash
conan create . --build=missing -pr conan/profiles/gcc
```

Shared library:

```bash
conan create . --build=missing -pr conan/profiles/gcc -o "&:shared=True"
```

The `gcc` profile uses the compiler that `conan profile detect` found, on both x86_64 and
arm64. Build on the oldest distribution you need to support, because the agent will not run
on a system with an older glibc than the build machine.

To build with Clang instead, install it (`sudo apt install -y clang`) and use
`-pr conan/profiles/clang`. The profile expects `/usr/bin/clang` and is not built in CI.

## Packages and tests

`conan create` builds the agent, installs it into the Conan cache, then compiles and runs the
test suite in `test_package/`. Compiling the tests takes longer than compiling the agent.

Compile the tests without running them:

```bash
conan create . --build=missing -pr conan/profiles/gcc -c tools.build:skip_test=True
```

Leave the tests out completely:

```bash
conan create . --build=missing -pr conan/profiles/gcc --test-folder=
```

To get an archive you can copy to another machine, turn on `cpack` and choose where to put it:

```bash
conan create . --build=missing -pr conan/profiles/gcc -o "&:cpack=True" -o "&:cpack_destination=$HOME/agent-dist"
```

This writes a `.zip` on Windows (for example `agent-2.8.0.8-win64.zip`) and a `.tar.gz` on
macOS and Linux. Packages are only created for `Release` builds. In the Windows command
prompt, use `%USERPROFILE%` in place of `$HOME`.

## Development builds

For day-to-day work, build in the source tree so that you can recompile incrementally and
debug. Replace `macos` with `gcc` or `vs64` for your platform.

Build the agent and tests, then run the tests:

```bash
conan build . --build=missing -pr conan/profiles/macos -o "&:development=True"
```

Or have Conan prepare the dependencies only, and drive CMake yourself:

```bash
conan install . --build=missing -pr conan/profiles/macos -o "&:development=True"
```

Conan must run first in either case. CMake alone cannot find the dependencies.

Conan generates a CMake preset named after the library type, architecture and build type:

| | macOS and Linux | Windows |
| --- | --- | --- |
| Build directory | `build/static-<arch>/Release` | `build/static-<arch>` |
| Agent executable | `<build directory>/agent/agent` | `<build directory>/agent/Release/agent.exe` |
| Configure preset | `conan-static-<arch>-release` | `conan-static-<arch>` |
| Build and test preset | `conan-static-<arch>-release` | `conan-static-<arch>-release` |

`<arch>` is `armv8` for arm64, or `x86_64` or `x86`. Shared builds use `shared` in place of
`static`. On an Apple silicon Mac, for example:

```bash
cmake --preset conan-static-armv8-release
```

```bash
cmake --build --preset conan-static-armv8-release --parallel 4
```

```bash
ctest --preset conan-static-armv8-release --output-on-failure
```

On Windows you can also open the generated solution from the build directory in Visual Studio.

### Running some of the tests

CTest filters on Google Test names such as `AgentTest.some_test`, not on the names of the
test programs:

```bash
ctest --preset conan-static-armv8-release -R AgentTest --output-on-failure
```

You can also run a test program directly. It is in the `test` directory under the build
directory:

```bash
build/static-armv8/Release/test/agent_test
```

### Faster rebuilds

If `ccache` or `sccache` is on the `PATH`, CMake uses it automatically. Precompiled headers are
on by default. Turn either off with `-DAGENT_ENABLE_CCACHE=OFF` or `-DAGENT_ENABLE_PCH=OFF`
when configuring with CMake.

### Code coverage

Build with `-o "&:coverage=True"` and then run [`tools/coverage.sh`](tools/coverage.sh), which
describes its options at the top. The script needs a Clang build.

## Build options

Pass these to Conan as `-o "&:name=value"`. The full list is in [`conanfile.py`](conanfile.py).

| Option | Default | Effect |
| --- | --- | --- |
| `shared` | `False` | Build the agent library as a shared library |
| `with_ruby` | `True` | Embed mruby for Ruby transforms |
| `development` | `False` | Build the tests with the agent in the source tree; use with `conan build` or `conan install` |
| `without_ipv6` | `False` | Turn off IPv6 support |
| `with_docs` | `False` | Build the Doxygen documentation |
| `coverage` | `False` | Instrument for code coverage |
| `agent_prefix` | none | Prefix for the executable and library names; `mtc` gives `mtcagent` |
| `winver` | `0x0A00` | Minimum Windows version (Windows only) |
| `cpack` | `False` | Create a distributable archive |
| `cpack_destination` | package folder | Directory for the archive |
| `cpack_name` | from version and platform | Archive file name, without the extension |
| `cpack_generator` | `ZIP` or `TGZ` | CPack archive type |

To limit parallel compilation, add `-c tools.build:jobs=2`.

## Docker

To build a Linux image without installing any tools except Docker:

```bash
docker build -t mtcagent -f docker/ubuntu/Dockerfile .
```

Use `docker/alpine/Dockerfile` for a smaller image. See [`docker/README.md`](docker/README.md)
for the build arguments and how to run the image.

## Troubleshooting

| Problem | Fix |
| --- | --- |
| The compiler is killed, or the machine runs out of memory | Limit the number of jobs with `-c tools.build:jobs=1` |
| Conan says the default profile does not exist | Run `conan profile detect` |
| Conan rejects your compiler version as an invalid setting | Upgrade Conan. Run `conan profile detect --force` after you upgrade a compiler. |
| `rake` is not found while building `mruby` | Install Ruby and `rake`, or use `-o "&:with_ruby=False"` |
| CMake cannot find Boost or another dependency | Run `conan install` first, and configure with the preset it generates |
| CMake reports `Duplicate preset` | Delete `CMakeUserPresets.json`, which is generated and lists old build directories, then run `conan install` again |
| CTest fails with `Unable to open file "/cmake_test_discovery_..."` | The build directory was configured by an older CMake. Configure again with your preset and rebuild. |
| Conan says the package is only compatible with `libstdc++11` | Use one of the profiles in `conan/profiles`, or add `-s compiler.libcxx=libstdc++11` |
