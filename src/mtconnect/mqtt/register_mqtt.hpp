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

#pragma once

#include "mtconnect/config.hpp"

namespace mtconnect::mqtt {
  /// @brief Anchor that forces the MQTT plugin registration object to link.
  ///
  /// The MQTT sink and adapter factories self-register with the core through a
  /// static initializer in register_mqtt.cpp. In a static-library build the
  /// linker discards that object unless one of its symbols is referenced, so
  /// any executable or test that needs MQTT must include this header: the
  /// namespace-scope initializer below references the anchor, which pulls in
  /// the registration object and, transitively, the async_mqtt code. Binaries
  /// that do not include this header get MQTT dead-stripped.
  ///
  /// Marked AGENT_LIB_API so that in a shared build — where this code is
  /// compiled into agent_lib.dll — the agent executable can import it.
  AGENT_LIB_API bool anchor();

  namespace {
    [[maybe_unused]] const bool kMqttAnchored = anchor();
  }  // namespace
}  // namespace mtconnect::mqtt
