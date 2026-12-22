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

#include <functional>
#include <vector>

namespace mtconnect::configuration {
  class AgentConfiguration;

  /// @brief Signature for a plugin factory-registration callback.
  using PluginRegistration = std::function<void(AgentConfiguration &)>;

  /// @brief The global list of plugin registration callbacks.
  ///
  /// Optional plugins (for example MQTT) append a callback here from a static
  /// initializer so that `AgentConfiguration` can register their sink/source
  /// factories without the core ever referencing the plugin code. Keeping the
  /// reference out of the core lets the linker dead-strip the plugin object
  /// files — and their heavy dependencies, such as async_mqtt — from binaries
  /// that do not otherwise use the plugin.
  std::vector<PluginRegistration> &pluginRegistrations();

  /// @brief Append a plugin registration callback. Always returns true so it
  ///        can be used to initialize a namespace-scope `bool`.
  bool addPluginRegistration(PluginRegistration registration);
}  // namespace mtconnect::configuration
