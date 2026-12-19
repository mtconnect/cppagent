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

#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include <async_mqtt/all.hpp>
#include <async_mqtt/asio_bind/predefined_layer/mqtts.hpp>
#include <async_mqtt/asio_bind/predefined_layer/ws.hpp>
#include <async_mqtt/asio_bind/predefined_layer/wss.hpp>

/// @file Lightweight async_mqtt-based MQTT client used only to drive the MQTT tests
///       (subscribe/receive, publish, and inspect the CONNACK return code). It replaces the
///       raw mqtt_cpp clients that the tests previously used as drivers.

namespace mtconnect::test_mqtt {
  namespace am = async_mqtt;

  /// @brief Transport-agnostic base so tests can hold any transport in one pointer and poll
  ///        results from their own io_context run loop.
  class TestMqttClientBase : public std::enable_shared_from_this<TestMqttClientBase>
  {
  public:
    virtual ~TestMqttClientBase() = default;

    /// @brief Start an async CONNECT. Sets m_connackCode on CONNACK or m_closed on failure.
    virtual void startConnect(const std::optional<std::string>& user,
                              const std::optional<std::string>& password) = 0;
    /// @brief Start an async SUBSCRIBE. Sets m_subscribed on SUBACK. Incoming PUBLISH packets are
    ///        appended to m_messages.
    virtual void subscribe(const std::string& topic) = 0;
    /// @brief Publish a message.
    virtual void publish(const std::string& topic, const std::string& payload, am::qos qos,
                         bool retain = false) = 0;
    /// @brief Close the connection abruptly (no DISCONNECT) so the broker fires any will.
    virtual void forceClose() = 0;

    // Configuration applied before startConnect():
    std::string m_clientId {"test-client"};
    std::optional<std::string> m_willTopic;
    std::optional<std::string> m_willPayload;

    // Results polled by the tests:
    std::optional<am::connect_return_code> m_connackCode;
    bool m_closed {false};
    bool m_subscribed {false};
    std::vector<std::pair<std::string, std::string>> m_messages;

    /// @brief Convenience: was the last/most recent message on this (topic,payload)?
    bool received(const std::string& topic, const std::string& payload) const
    {
      for (const auto& m : m_messages)
        if (m.first == topic && m.second == payload)
          return true;
      return false;
    }
  };

  template <typename Protocol>
  class TestMqttClient : public TestMqttClientBase
  {
  public:
    using client_t = am::client<am::protocol_version::v3_1_1, Protocol>;

    static constexpr bool isTls =
        std::is_same_v<Protocol, am::protocol::mqtts> || std::is_same_v<Protocol, am::protocol::wss>;
    static constexpr bool isWs =
        std::is_same_v<Protocol, am::protocol::ws> || std::is_same_v<Protocol, am::protocol::wss>;

    TestMqttClient(boost::asio::io_context& ioc, std::string host, uint16_t port,
                   std::string path = "/")
      : m_ioc(ioc),
        m_host(std::move(host)),
        m_port(port),
        m_path(std::move(path)),
        m_tlsContext(boost::asio::ssl::context::tls_client)
    {}

    /// @brief Access the TLS context (configure it before startConnect) for TLS/WSS clients.
    boost::asio::ssl::context& sslContext() { return m_tlsContext; }

    void startConnect(const std::optional<std::string>& user,
                      const std::optional<std::string>& password) override
    {
      m_client.emplace(makeClient());
      auto self = shared_from_this();
      auto onStart = [this, self, user, password](am::error_code ec) {
        if (ec)
        {
          m_closed = true;
          return;
        }

        std::optional<am::will> will;
        if (m_willTopic && m_willPayload)
        {
          am::pub::opts opts {am::qos::at_least_once};
          opts |= am::pub::retain::yes;
          will.emplace(*m_willTopic, *m_willPayload, opts);
        }

        m_client->async_start(
            am::v3_1_1::connect_packet {true, 10, m_clientId, std::move(will), user, password},
            [this, self](am::error_code ec, std::optional<am::v3_1_1::connack_packet> connack) {
              // A CONNACK carrying a rejection return code may arrive with ec set; record the code
              // regardless so callers can distinguish "rejected" from "no connection".
              if (connack)
                m_connackCode = connack->code();
              if (!ec && m_connackCode && *m_connackCode == am::connect_return_code::accepted)
                recvLoop();
              else if (!connack)
                m_closed = true;
            });
      };

      if constexpr (isWs)
        m_client->async_underlying_handshake(m_host, std::to_string(m_port), m_path,
                                             std::move(onStart));
      else
        m_client->async_underlying_handshake(m_host, std::to_string(m_port), std::move(onStart));
    }

    void subscribe(const std::string& topic) override
    {
      auto self = shared_from_this();
      auto pid = m_client->acquire_unique_packet_id();
      std::vector<am::topic_subopts> entries;
      entries.emplace_back(topic, am::qos::at_least_once);
      m_client->async_subscribe(am::v3_1_1::subscribe_packet {*pid, am::force_move(entries)},
                                [this, self](am::error_code ec, auto) {
                                  if (!ec)
                                    m_subscribed = true;
                                });
    }

    void publish(const std::string& topic, const std::string& payload, am::qos qos,
                 bool retain = false) override
    {
      am::pub::opts opts {qos};
      opts |= retain ? am::pub::retain::yes : am::pub::retain::no;
      if (qos == am::qos::at_most_once)
      {
        m_client->async_publish(am::v3_1_1::publish_packet {topic, payload, opts},
                                [](am::error_code, auto) {});
      }
      else
      {
        auto pid = m_client->acquire_unique_packet_id();
        m_client->async_publish(am::v3_1_1::publish_packet {*pid, topic, payload, opts},
                                [](am::error_code, auto) {});
      }
    }

    void forceClose() override
    {
      if (m_client)
        m_client->async_close([]() {});
    }

  protected:
    client_t makeClient()
    {
      if constexpr (isTls)
        return client_t {m_ioc.get_executor(), m_tlsContext};
      else
        return client_t {m_ioc.get_executor()};
    }

    void recvLoop()
    {
      auto self = shared_from_this();
      m_client->async_recv([this, self](am::error_code ec, auto pv) {
        if (ec)
          return;
        if (pv)
        {
          pv->visit(am::overload {[this](am::v3_1_1::publish_packet& p) {
                                    m_messages.emplace_back(std::string(p.topic()),
                                                            std::string(p.payload()));
                                  },
                                  [](auto&) {}});
        }
        recvLoop();
      });
    }

    boost::asio::io_context& m_ioc;
    std::string m_host;
    uint16_t m_port;
    std::string m_path;
    boost::asio::ssl::context m_tlsContext;
    // Built lazily in startConnect() so the TLS context (configured by the test after construction)
    // is complete before the ssl::stream creates its SSL object from it.
    std::optional<client_t> m_client;
  };

  // Transport-specific aliases
  using TcpClient = TestMqttClient<am::protocol::mqtt>;
  using TlsClient = TestMqttClient<am::protocol::mqtts>;
  using WsClient = TestMqttClient<am::protocol::ws>;
  using WssClient = TestMqttClient<am::protocol::wss>;

}  // namespace mtconnect::test_mqtt
