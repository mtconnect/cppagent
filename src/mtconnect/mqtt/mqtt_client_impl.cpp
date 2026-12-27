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

// Single translation unit that instantiates the async_mqtt-heavy
// MqttClientImpl<> templates and the concrete clients' destructors. Every other
// TU that includes mqtt_client_impl.hpp sees the matching `extern template`
// declarations and so does NOT re-instantiate this machinery. This keeps the
// full async_mqtt / Boost.Asio template instantiation (and, in Debug, its debug
// info) out of all the sink/adapter/test TUs, which otherwise pushed the Debug
// agent_lib past the 4 GB COFF archive limit (MSVC LNK1248).

#include "mqtt_client_impl.hpp"

namespace mtconnect {
  namespace mqtt_client {
    // Explicit instantiation definitions matching the extern template
    // declarations in mqtt_client_impl.hpp.
    template class AGENT_LIB_API MqttClientImpl<MqttTcpClient>;
    template class AGENT_LIB_API MqttClientImpl<MqttTlsClient>;
    template class AGENT_LIB_API MqttClientImpl<MqttWSClient>;
    template class AGENT_LIB_API MqttClientImpl<MqttTlsWSClient>;

    // Out-of-line destructors: destroying the std::unique_ptr<client_t> member
    // instantiates ~am::endpoint<> here (once) instead of in every TU that
    // constructs a client via make_shared. They stop the client's thread first,
    // since it uses that member.
    MqttTcpClient::~MqttTcpClient() { stop(); }
    MqttTlsClient::~MqttTlsClient() { stop(); }
    MqttWSClient::~MqttWSClient() { stop(); }
    MqttTlsWSClient::~MqttTlsWSClient() { stop(); }
  }  // namespace mqtt_client
}  // namespace mtconnect
