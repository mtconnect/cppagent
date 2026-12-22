//
// Copyright 2009-2026, AMT – The Association For Manufacturing Technology (“AMT”)
// All rights reserved.
//
//    Licensed under the Apache License, Version 2.0 (the "License");
//    you may not use this file except in compliance with the License.
//    You may obtain a copy of the License at
//
//       http://www.apache.org/licenses/LICENSE-2.0
//
//    Unless required by applicable law or agreed to in writing, software
//    distributed under the License is distributed on an "AS IS" BASIS,
//    WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
//    See the License for the specific language governing permissions and
//    limitations under the License.
//

// Boost.Asio separate-compilation translation unit.
//
// Asio is header-only, so its per-module global state -- most importantly the
// io_context service registry, whose services are keyed by the address of each
// service's function-local `id` static -- is normally duplicated in every
// module that includes Asio. In a shared build that means agent_lib.dll and the
// agent/test executables each get their own copy of those statics. When an
// io_context created (and whose operations are initiated) in agent_lib.dll is
// run from another module, service lookups resolve against a different `id` and
// bind to a different service instance, corrupting the operation and crashing
// (observed as a garbage std::function handler in a win_iocp recv op on Windows,
// and as a spurious operation_aborted on the shared Release CI build).
//
// Compiling Asio's implementation here, once, with BOOST_ASIO_SEPARATE_COMPILATION
// defined project-wide (and, for the shared build, BOOST_ASIO_DYN_LINK so these
// symbols are exported from agent_lib and imported everywhere else) gives the
// whole process a single Asio implementation and a single service registry. The
// static build is unaffected: it is already a single module.
//
// These defines are set on the agent_lib target in agent_lib/CMakeLists.txt and
// propagate PUBLIC-ly to every consumer, which is required: every TU that
// includes any Asio header must agree on BOOST_ASIO_SEPARATE_COMPILATION or the
// program violates the ODR.

#include <boost/asio/impl/src.hpp>
#include <boost/asio/ssl/impl/src.hpp>
