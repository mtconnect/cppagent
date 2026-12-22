# The version number.
include(cmake/get_version_number.cmake)


# This minimum version is to support Visual Studio 2019 and C++ feature checking and FetchContent
cmake_minimum_required(VERSION 3.23 FATAL_ERROR)

set(USE_FOLDERS ON)

if(POLICY CMP0077)
  cmake_policy(SET CMP0077 NEW)
endif()

option(SHARED_AGENT_LIB "Generate shared agent library. Conan options: shared" OFF)
option(DEVELOPMENT "Used for development, includes tests as a subdirectory instead of a package" OFF)
set(AGENT_PREFIX "" CACHE STRING "Prefix for the name of the agent and the agent library: suggested 'mtc'")

set(CMAKE_INSTALL_DATADIR "${CMAKE_INSTALL_DATADIR}/mtconnect")
set(CMAKE_CTEST_ARGUMENTS "--timeout=20")

message(INFO " Shared build: ${SHARED_AGENT_LIB}")

# We will define these properties by default for each CMake target to be created.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CXX_COMPILE_FEATURES cxx_std_20)

project(cppagent
  VERSION ${AGENT_VERSION_MAJOR}.${AGENT_VERSION_MINOR}.${AGENT_VERSION_PATCH}.${AGENT_VERSION_BUILD}
  LANGUAGES C CXX)

set(WITH_RUBY ON CACHE STRING "With Ruby Support")

# --- Build-speed options -------------------------------------------------
# Compiler cache (ccache/sccache): near-free re-use of unchanged translation
# units, the biggest win for CI and incremental rebuilds. Enabled automatically
# when a cache tool is found; set AGENT_ENABLE_CCACHE=OFF to disable.
option(AGENT_ENABLE_CCACHE "Use ccache/sccache as the compiler launcher when available" ON)
# Precompiled header for the stable, heavy include hubs (config.hpp, Boost).
# Measured ~17% less compile CPU / ~11% less wall on a clean library build;
# see cmake/precompiled_headers.cmake.
option(AGENT_ENABLE_PCH "Precompile the stable heavy headers shared across the codebase" ON)

if(AGENT_ENABLE_CCACHE)
  find_program(CCACHE_PROGRAM NAMES ccache sccache)
  if(CCACHE_PROGRAM)
    message(STATUS "Using compiler cache: ${CCACHE_PROGRAM}")
    set(CMAKE_C_COMPILER_LAUNCHER   "${CCACHE_PROGRAM}" CACHE STRING "" FORCE)
    set(CMAKE_CXX_COMPILER_LAUNCHER "${CCACHE_PROGRAM}" CACHE STRING "" FORCE)
    # MSVC objects embed debug info by default, which defeats caching.
    if(MSVC)
      foreach(cfg "" _DEBUG _RELEASE _RELWITHDEBINFO _MINSIZEREL)
        string(REPLACE "/Zi" "/Z7" CMAKE_CXX_FLAGS${cfg} "${CMAKE_CXX_FLAGS${cfg}}")
        string(REPLACE "/Zi" "/Z7" CMAKE_C_FLAGS${cfg}   "${CMAKE_C_FLAGS${cfg}}")
      endforeach()
    endif()
  else()
    message(STATUS "AGENT_ENABLE_CCACHE is ON but no ccache/sccache found on PATH")
  endif()
endif()
# ------------------------------------------------------------------------

# Add our './cmake' sub-folder to the lists searched when calling functions
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake/")

# Precompiled-header helpers (agent_target_pch / agent_target_pch_reuse),
# used by agent_lib, the agent executable and the test targets.
include(cmake/precompiled_headers.cmake)

# Setup compiler options for Windows, OSX, Linux (each file guards against usage on an inappropriate
# platform)
if(MSVC)
  # Default winver to Vista and Later
  set(WINVER "0x0600" CACHE STRING "Windows Target Version: 0x0400 - 95 & NT 4.0, 0x0500 - 2000, 0x0501 - XP, 0x0600 - Vista, 0x0601 - 7, 0x0602 - 8")
endif()

if (UNIX)
  if (SHARED_AGENT_LIB)
    add_compile_options(-fPIC -Wno-psabi -fvisibility-inlines-hidden)
  else()
    add_compile_options(-fPIC -Wno-psabi -fvisibility-inlines-hidden -fvisibility=hidden)
  endif()
endif()

if(SHARED_AGENT_LIB)
  if (APPLE)
    set(CMAKE_BUILD_RPATH "@load_path/;@executable_path/;@load_path/../lib;@executable_path/../lib")
    set(CMAKE_INSTALL_RPATH "${CMAKE_BUILD_RPATH}")
  else()
    if(UNIX)
      set(CMAKE_BUILD_RPATH "$ORIGIN;$ORIGIN/../lib")
      set(CMAKE_INSTALL_RPATH "${CMAKE_BUILD_RPATH}")
    endif()
  endif()

  if (MSVC)
    include(InstallRequiredSystemLibraries)
  endif()
endif()

include(cmake/remove_link_directories.cmake)
include(cmake/osx_no_app_or_frameworks.cmake)
include(cmake/ClangFormat.cmake)
include(cmake/ClangTidy.cmake)
include(cmake/Coverage.cmake)

# Add our projects
add_subdirectory(agent_lib)
add_subdirectory(agent)

include(cmake/ide_integration.cmake)

if(DEVELOPMENT)
  message(STATUS "Including test package as part of the build for development")
  enable_testing()
  add_subdirectory(test_package test)
endif()

create_clangformat_target()

include(GNUInstallDirs)

if(NOT MSVC)
  set(CMAKE_INSTALL_DATADIR "share/mtconnect")
  set(CMAKE_INSTALL_SYSCONFDIR "etc/mtconnect")
else()
  set(CMAKE_INSTALL_DATADIR ".")
  set(CMAKE_INSTALL_SYSCONFDIR "bin")
endif()

# For Visual Studio generators it is now possible (since V3.6) to set a default startup project.
# We will set this to the agent_test project.
set_property(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} PROPERTY VS_STARTUP_PROJECT agent)

install(FILES README.md LICENSE.TXT TYPE DATA COMPONENT Required)
install(DIRECTORY schemas TYPE DATA  COMPONENT Data)
install(DIRECTORY simulator TYPE DATA  COMPONENT Tools)
install(DIRECTORY styles TYPE DATA  COMPONENT Data)
install(DIRECTORY tools TYPE DATA COMPONENT Tools)
install(DIRECTORY demo TYPE DATA COMPONENT Demo)
install(DIRECTORY docker TYPE DATA COMPONENT Demo)

set(CPACK_COMPONENT_Demo_DESCRIPTION "Demo files for the Mazak and Okuma digital twin")
set(CPACK_COMPONENT_Data_DESCRIPTION "Data files for schemas and styles to be served by the agent")
set(CPACK_COMPONENT_Tools_DESCRIPTION "Scripts for to support running and simulating adapter behavior")
set(CPACK_COMPONENT_Required_DESCRIPTION "Requied distribution files")
set(CPACK_COMPONENT_Development_DESCRIPTION "Supporting files for developing using the agent library")
set(CPACK_COMPONENT_Runtime_DESCRIPTION "Files required for running of the agent")

set(CPACK_COMPONENT_Required_REQUIRED 1)
set(CPACK_COMPONENTS_ALL_IN_ONE_PACKAGE 1)
set(CPACK_PACKAGE_VERSION "${AGENT_VERSION_MAJOR}.${AGENT_VERSION_MINOR}.${AGENT_VERSION_PATCH}.${AGENT_VERSION_BUILD}${AGENT_VERSION_RC}")
set(CPACK_PACKAGE_VERSION_MAJOR ${AGENT_VERSION_MAJOR})
set(CPACK_PACKAGE_VERSION_MINOR ${AGENT_VERSION_MINOR})
set(CPACK_PACKAGE_VERSION_PATCH ${AGENT_VERSION_PATCH})
set(CPACK_PACKAGE_NAME "agent")
set(CPACK_PACKAGE_VENDOR "MTConnect.org")

include(CPack)

