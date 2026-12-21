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

#include "register_mqtt.hpp"

#include "mtconnect/configuration/agent_config.hpp"
#include "mtconnect/configuration/plugin_registry.hpp"
#include "mtconnect/sink/mqtt_entity_sink/mqtt_entity_sink.hpp"
#include "mtconnect/sink/mqtt_sink/mqtt_service.hpp"
#include "mtconnect/source/adapter/mqtt/mqtt_adapter.hpp"
#include "mtconnect/source/adapter/mqtt/mqtt_broker_adapter.hpp"

namespace mtconnect::mqtt {
  namespace {
    // Registers the MQTT sink and adapter factories on an AgentConfiguration.
    // Mirrors the calls that used to live in the AgentConfiguration ctor.
    void registerMqttPlugins(configuration::AgentConfiguration &config)
    {
      sink::mqtt_sink::MqttService::registerFactory(config.getSinkFactory());
      sink::mqtt_entity_sink::MqttEntitySink::registerFactory(config.getSinkFactory());
      source::adapter::mqtt_adapter::MqttAdapter::registerFactory(config.getSourceFactory());
      source::adapter::mqtt_adapter::MqttBrokerAdapter::registerFactory(config.getSourceFactory());
    }

    // Self-register at static-initialization time. The anchor below keeps this
    // object (and everything it pulls in) from being stripped by the linker.
    const bool kRegistered = configuration::addPluginRegistration(&registerMqttPlugins);
  }  // namespace

  bool anchor() { return kRegistered; }
}  // namespace mtconnect::mqtt
