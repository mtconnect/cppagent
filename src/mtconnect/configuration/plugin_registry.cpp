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

#include "plugin_registry.hpp"

#include <utility>

namespace mtconnect::configuration {
  std::vector<PluginRegistration> &pluginRegistrations()
  {
    // Meyers singleton: constructed on first use, before AgentConfiguration is
    // created, and independent of static initialization order across modules.
    static std::vector<PluginRegistration> registrations;
    return registrations;
  }

  bool addPluginRegistration(PluginRegistration registration)
  {
    pluginRegistrations().push_back(std::move(registration));
    return true;
  }
}  // namespace mtconnect::configuration
