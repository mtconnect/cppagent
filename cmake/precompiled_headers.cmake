# Precompiled-header set for the agent library.
#
# These are the *stable, heavy* include hubs that nearly every translation unit
# pulls in. Precompiling them once removes repeated header parsing per TU. The
# same PCH is reused by the agent executable and all test binaries.
#
# Measured on a full clean library build (76 TUs, apple-clang 21, -j10, ccache
# off): ~17% less compile CPU and ~11% less wall time vs no PCH. (The per-TU
# micro-benchmark is ~1.4x, but that does not translate 1:1 to a parallel build
# -- the PCH's per-TU load cost offsets part of the parse saving on small TUs.)
#
# RULES for what belongs here:
#   * Only headers that change rarely. Touching any header in this list
#     invalidates the PCH and forces a full rebuild.
#   * config.hpp MUST come first: it defines the Boost workaround macros
#     (BOOST_PHOENIX_STL_TUPLE_H_, BOOST_BIND_NO_PLACEHOLDERS, NOMINMAX, ...)
#     that must be seen before any Boost header.
#   * Boost umbrella headers are intentional here: in a PCH we want to parse
#     Asio/Beast once. (Elsewhere, prefer the specific component headers.)

set(_src "${CMAKE_CURRENT_LIST_DIR}/../src/mtconnect")

# The entity core (entity/factory/observation) gives the largest *per-TU* win,
# but measured on a full clean library build it does NOT beat the lean PCH:
# the bigger PCH's per-TU load cost cancels the extra parse saving (both ~17%
# less compile CPU; lean is marginally faster on wall time). The lean PCH is
# also much smaller and, crucially, invalidates far less often -- config.hpp,
# Boost, utilities and logging almost never change, whereas entity.hpp is edited
# regularly and would force a full rebuild every time. So: OFF by default.
# Turn AGENT_PCH_ENTITY_CORE on only if you are iterating on code that does not
# touch the entity headers and want the maximum per-TU speedup.
option(AGENT_PCH_ENTITY_CORE "Include the entity core in the precompiled header" OFF)

set(AGENT_PCH_HEADERS
  # Must be first - carries the build-wide / Boost macros.
  "${_src}/config.hpp"
  # Near-frozen project hubs.
  "${_src}/utilities.hpp"
  "${_src}/logging.hpp"
  # Heavy third-party (umbrella on purpose inside the PCH).
  <boost/asio.hpp>
  <boost/beast.hpp>
)
if(AGENT_PCH_ENTITY_CORE)
  list(APPEND AGENT_PCH_HEADERS
    "${_src}/entity/entity.hpp"
    "${_src}/entity/factory.hpp"
    "${_src}/observation/observation.hpp"
  )
endif()

# Apply the PCH to the owning target (the library), and make dependent targets
# reuse the already-built PCH so it is compiled only once per build.
function(agent_target_pch target)
  if(NOT AGENT_ENABLE_PCH)
    return()
  endif()
  target_precompile_headers(${target} PRIVATE ${AGENT_PCH_HEADERS})
endfunction()

function(agent_target_pch_reuse target)
  if(NOT AGENT_ENABLE_PCH)
    return()
  endif()
  # In a shared build, agent_lib's PCH is compiled with AGENT_BUILD_SHARED_LIB
  # (export semantics via AGENT_LIB_API, which lives in config.hpp -> the PCH).
  # Consumers see import semantics, so the PCH is not byte-compatible and CMake
  # rejects REUSE_FROM. Static builds (the dev/test configuration) share cleanly.
  if(SHARED_AGENT_LIB)
    return()
  endif()
  # When the tests build against the installed Conan package rather than the
  # in-tree library (DEVELOPMENT=OFF), there is no agent_lib target to reuse.
  if(NOT TARGET agent_lib)
    return()
  endif()
  target_precompile_headers(${target} REUSE_FROM agent_lib)
endfunction()
