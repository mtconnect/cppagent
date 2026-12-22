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

#include <boost/algorithm/string.hpp>
#include <boost/log/trivial.hpp>
#include <boost/uuid/name_generator_sha1.hpp>

#include <chrono>
#include <inttypes.h>
#include <memory>
#include <random>

#include <async_mqtt/all.hpp>
#include <async_mqtt/asio_bind/predefined_layer/mqtts.hpp>
#include <async_mqtt/asio_bind/predefined_layer/ws.hpp>
#include <async_mqtt/asio_bind/predefined_layer/wss.hpp>

#include "mqtt_client.hpp"
#include "mtconnect/configuration/config_options.hpp"
#include "mtconnect/source/adapter/adapter.hpp"
#include "mtconnect/source/adapter/mqtt/mqtt_adapter.hpp"

using namespace std;
namespace asio = boost::asio;

namespace mtconnect {
  using namespace observation;
  using namespace entity;
  using namespace pipeline;
  using namespace source::adapter;

  /// @brief MQTT Cient namespace
  namespace mqtt_client {
    namespace am = async_mqtt;

    /// @brief The Mqtt Client Source
    ///
    /// Ported from mqtt_cpp (handler-registration + push model) to async_mqtt
    /// (redboltz/async_mqtt) which uses a pull model: build a CONNECT packet,
    /// `async_start`, then pump incoming packets with an `async_recv` loop.
    /// The `MqttClient` interface is preserved exactly so adapters, sinks and
    /// the broker's loopback ingest are unaffected. The client speaks MQTT
    /// v3.1.1, matching the wire behavior of the previous mqtt_cpp client.
    template <typename Derived>
    class MqttClientImpl : public MqttClient
    {
    public:
      /// @brief Create an Mqtt Client with an asio context and options
      /// @param context a boost asio context
      /// @param options configuration options
      /// - Port, defaults to 1883
      /// - MqttTls, defaults to false
      /// - MqttHost, defaults to LocalHost
      MqttClientImpl(boost::asio::io_context& ioContext, const ConfigOptions& options,
                     std::unique_ptr<ClientHandler>&& handler,
                     const std::optional<std::string> willTopic = std::nullopt,
                     const std::optional<std::string> willPayload = std::nullopt)
        : MqttClient(ioContext, std::move(handler), willTopic, willPayload),
          m_options(options),
          m_host(GetOption<std::string>(options, configuration::MqttHost).value_or("localhost")),
          m_port(GetOption<int>(options, configuration::MqttPort).value_or(1883)),
          m_reconnectTimer(ioContext)
      {
        m_username = GetOption<std::string>(options, configuration::MqttUserName);
        m_password = GetOption<std::string>(options, configuration::MqttPassword);

        std::stringstream url;
        url << "mqtt://" << m_host << ':' << m_port << '/';
        m_url = url.str();

        // Some brokers require specific ClientID provided.
        // If not specified in configuration then generate random one.
        auto client_id = GetOption<string>(options, configuration::MqttClientId);
        if (client_id)
        {
          m_identity = *client_id;
        }
        else
        {
          using namespace boost::uuids;
          std::stringstream identity;
          const auto now = std::chrono::high_resolution_clock::now();

          auto seed = now.time_since_epoch().count();
          std::mt19937_64 gen(seed);
          identity << "mtc_" << std::hex << gen();
          m_identity = identity.str();
        }

        LOG(debug) << "Using ClientID " << m_identity;

        auto ci = GetOption<Seconds>(options, configuration::MqttConnectInterval);
        if (ci)
          m_connectInterval = *ci;
      }

      ~MqttClientImpl() { stop(); }

      Derived& derived() { return static_cast<Derived&>(*this); }

      /// @brief Start the Mqtt Client
      bool start() override
      {
        NAMED_SCOPE("MqttClient::start");

        m_running = true;
        connect();

        return true;
      }

      /// @brief Stop the Mqtt Client
      void stop() override
      {
        if (m_running)
        {
          m_running = false;
          m_connected = false;
          m_reconnectTimer.cancel();

          // Move the client into the completion handler so it stays alive while
          // the clean DISCONNECT is sent, then is destroyed (closing the socket).
          // This avoids shared_from_this() during destruction.
          if (derived().hasClient())
          {
            auto client = derived().releaseClient();
            auto* raw = client.get();
            auto url = m_url;
            raw->async_disconnect(
                [c = std::move(client), url](am::error_code ec) mutable {
                  LOG(warning) << url << " disconnected: " << ec.message();
                });
          }
        }
      }

      /// @brief Subscribe Topic to the Mqtt Client
      /// @param topic Subscribing to the topic
      /// @return boolean either topic sucessfully connected and subscribed
      bool subscribe(const std::string& topic) override
      {
        NAMED_SCOPE("MqttClientImpl::subscribe");
        if (!m_connected)
        {
          LOG(debug) << "Not connected, cannot subscribe to " << topic;
          return false;
        }

        LOG(debug) << "Subscribing to topic: " << topic;

        auto pid = derived().getClient().acquire_unique_packet_id();
        if (!pid)
        {
          LOG(error) << "Subscribe failed: no packet id available for " << topic;
          return false;
        }

        std::vector<am::topic_subopts> entries;
        entries.emplace_back(topic, am::qos::at_least_once);
        derived().getClient().async_subscribe(
            am::v3_1_1::subscribe_packet {*pid, am::force_move(entries)},
            [topic](am::error_code ec, auto) {
              if (ec)
                LOG(error) << "Subscribe failed: " << topic << ": " << ec.message();
              else
                LOG(debug) << "Subscribed to: " << topic;
            });

        return true;
      }

      /// @brief Publish Topic to the Mqtt Client
      /// @param topic Publishing to the topic
      /// @param payload Publishing to the payload
      /// @return boolean either topic sucessfully connected and published
      bool publish(const std::string& topic, const std::string& payload, bool retain = true,
                   QOS qos = QOS::at_least_once) override
      {
        return doPublish(topic, payload, retain, qos, nullptr);
      }

      /// @brief Publish Topic to the Mqtt Client and call the async handler
      /// @param topic Publishing to the topic
      /// @param payload Publishing to the payload
      /// @return boolean either topic sucessfully connected and published
      bool asyncPublish(const std::string& topic, const std::string& payload,
                        std::function<void(std::error_code)> callback, bool retain = true,
                        QOS qos = QOS::at_least_once) override
      {
        return doPublish(topic, payload, retain, qos, std::move(callback));
      }

    protected:
      static am::qos toQos(QOS qos)
      {
        switch (qos)
        {
          case QOS::at_most_once:
            return am::qos::at_most_once;
          case QOS::exactly_once:
            return am::qos::exactly_once;
          case QOS::at_least_once:
          default:
            return am::qos::at_least_once;
        }
      }

      bool doPublish(const std::string& topic, const std::string& payload, bool retain, QOS qos,
                     std::function<void(std::error_code)> callback)
      {
        NAMED_SCOPE("MqttClientImpl::publish");
        if (!m_connected)
        {
          LOG(debug) << "Not connected, cannot publish to " << topic;
          return false;
        }

        am::qos mqos = toQos(qos);
        am::pub::opts opts {mqos};
        opts |= retain ? am::pub::retain::yes : am::pub::retain::no;

        auto onDone = [topic, callback](am::error_code ec, auto) {
          if (ec)
            LOG(error) << "MqttClientImpl::publish: Publish failed to topic " << topic << ": "
                       << ec.message();
          if (callback)
            callback(ec);
        };

        if (mqos == am::qos::at_most_once)
        {
          derived().getClient().async_publish(
              am::v3_1_1::publish_packet {topic, payload, opts}, std::move(onDone));
        }
        else
        {
          auto pid = derived().getClient().acquire_unique_packet_id();
          if (!pid)
          {
            LOG(error) << "Publish failed: no packet id available for " << topic;
            return false;
          }
          derived().getClient().async_publish(
              am::v3_1_1::publish_packet {*pid, topic, payload, opts}, std::move(onDone));
        }

        return true;
      }

      void connect()
      {
        NAMED_SCOPE("MqttClientImpl::connect");

        if (m_handler && m_handler->m_connecting)
          m_handler->m_connecting(shared_from_this());

        // Build a fresh client for each connection attempt so reconnects start
        // from a clean underlying transport.
        derived().makeClient();

        auto self = shared_from_this();
        derived().asyncHandshake([this, self](am::error_code ec) {
          // [DIAG] temporary: trace underlying-handshake result (Windows operation_aborted hunt)
          LOG(debug) << "[DIAG] asyncHandshake complete: ec=" << ec.value()
                    << " category=" << ec.category().name() << " msg=" << ec.message();
          if (!m_running)
            return;

          if (ec)
          {
            LOG(warning) << "MqttClientImpl::connect: cannot connect: " << ec.message()
                         << ", will retry";
            reconnect();
            return;
          }

          std::optional<am::will> will;
          if (m_willTopic && m_willPayload)
          {
            am::pub::opts willOpts {am::qos::at_least_once};
            willOpts |= am::pub::retain::yes;
            will.emplace(*m_willTopic, *m_willPayload, willOpts);
          }

          am::v3_1_1::connect_packet packet {true, 10, m_identity, std::move(will), m_username,
                                             m_password};

          derived().getClient().async_start(
              am::force_move(packet),
              [this, self](am::error_code ec, std::optional<am::v3_1_1::connack_packet> connack) {
                // [DIAG] temporary: trace async_start result (Windows operation_aborted hunt)
                LOG(debug) << "[DIAG] async_start complete: ec=" << ec.value()
                          << " category=" << ec.category().name() << " msg=" << ec.message()
                          << " connack=" << (connack ? "present" : "nullopt");
                if (!m_running)
                  return;

                if (!ec && connack && connack->code() == am::connect_return_code::accepted)
                {
                  LOG(info) << "MQTT ConnAck: MQTT Connected";

                  if (m_handler && m_handler->m_connected)
                  {
                    m_handler->m_connected(self);
                  }
                  else
                  {
                    LOG(debug) << "No connect handler, setting connected";
                    m_connected = true;
                  }

                  recvLoop();
                }
                else
                {
                  LOG(info) << "MQTT ConnAck: MQTT connection failed: " << ec.message();
                  m_connected = false;
                  disconnected();
                }
              });
        });
      }

      /// @brief Pull the next incoming PUBLISH/DISCONNECT and re-arm.
      void recvLoop()
      {
        auto self = shared_from_this();
        derived().getClient().async_recv([this, self](am::error_code ec, auto pv) {
          if (ec)
          {
            LOG(info) << "MQTT " << m_url << ": connection closed: " << ec.message();
            m_connected = false;
            if (m_running)
              disconnected();
            return;
          }

          if (pv)
          {
            pv->visit(am::overload {[this](am::v3_1_1::publish_packet& p) {
                                      LOG(trace) << "topic_name: " << p.topic();
                                      if (m_running)
                                        receive(std::string(p.topic()),
                                                std::string(p.payload()));
                                    },
                                    [](auto&) {}});
          }

          if (m_running)
            recvLoop();
        });
      }

      void receive(const std::string& topic, const std::string& contents)
      {
        if (m_handler && m_handler->m_receive)
          m_handler->m_receive(shared_from_this(), topic, contents);
      }

      void disconnected()
      {
        NAMED_SCOPE("MqttClientImpl::disconnected");

        LOG(info) << "Calling handler disconnected";

        if (m_handler && m_handler->m_disconnected)
          m_handler->m_disconnected(shared_from_this());

        if (m_running)
          reconnect();
      }

      void reconnect()
      {
        NAMED_SCOPE("MqttClientImpl::reconnect");

        if (!m_running)
          return;

        LOG(info) << "Start reconnect timer";

        m_reconnectTimer.expires_after(m_connectInterval);

        auto self = shared_from_this();
        m_reconnectTimer.async_wait([this, self](const boost::system::error_code& error) {
          if (!error && m_running)
          {
            LOG(info) << "MqttClientImpl::reconnect: reconnect now";
            connect();
          }
        });
      }

    protected:
      ConfigOptions m_options;

      std::string m_host;

      unsigned int m_port {1883};

      std::optional<std::string> m_username;
      std::optional<std::string> m_password;

      boost::asio::steady_timer m_reconnectTimer;
    };

    /// @brief Create an Mqtt TCP Client
    class AGENT_LIB_API MqttTcpClient : public MqttClientImpl<MqttTcpClient>
    {
    public:
      using base = MqttClientImpl<MqttTcpClient>;
      using base::base;
      using client_t = am::client<am::protocol_version::v3_1_1, am::protocol::mqtt>;

      // Defined out-of-line in mqtt_client_impl.cpp so the async_mqtt client
      // instantiation (and its debug info) is emitted once instead of in every
      // TU that constructs this type. See extern template declarations below.
      ~MqttTcpClient();

      /// @brief Get a shared pointer to this
      /// @return shared pointer to this
      shared_ptr<MqttTcpClient> getptr()
      {
        return static_pointer_cast<MqttTcpClient>(shared_from_this());
      }

      client_t& makeClient()
      {
        m_client = std::make_unique<client_t>(m_ioContext.get_executor());
        return *m_client;
      }
      client_t& getClient() { return *m_client; }
      bool hasClient() const { return static_cast<bool>(m_client); }
      std::unique_ptr<client_t> releaseClient() { return std::move(m_client); }

      template <typename Handler>
      void asyncHandshake(Handler&& handler)
      {
        m_client->async_underlying_handshake(m_host, std::to_string(m_port),
                                             std::forward<Handler>(handler));
      }

    protected:
      std::unique_ptr<client_t> m_client;
    };

    /// @brief Create an Mqtt TLS Client
    class AGENT_LIB_API MqttTlsClient : public MqttClientImpl<MqttTlsClient>
    {
    public:
      using base = MqttClientImpl<MqttTlsClient>;
      using base::base;
      using client_t = am::client<am::protocol_version::v3_1_1, am::protocol::mqtts>;

      // Out-of-line (mqtt_client_impl.cpp); see extern template declarations below.
      ~MqttTlsClient();

      /// @brief Get a shared pointer to this
      /// @return shared pointer to this
      shared_ptr<MqttTlsClient> getptr()
      {
        return static_pointer_cast<MqttTlsClient>(shared_from_this());
      }

      client_t& makeClient()
      {
        configureTls();
        m_client = std::make_unique<client_t>(m_ioContext.get_executor(), m_tlsContext);
        return *m_client;
      }
      client_t& getClient() { return *m_client; }
      bool hasClient() const { return static_cast<bool>(m_client); }
      std::unique_ptr<client_t> releaseClient() { return std::move(m_client); }

      template <typename Handler>
      void asyncHandshake(Handler&& handler)
      {
        m_client->async_underlying_handshake(m_host, std::to_string(m_port),
                                             std::forward<Handler>(handler));
      }

    protected:
      void configureTls()
      {
        if (m_tlsConfigured)
          return;
        m_tlsConfigured = true;

        auto cacert = GetOption<string>(m_options, configuration::MqttCaCert);
        if (cacert)
          m_tlsContext.load_verify_file(*cacert);

        auto private_key = GetOption<string>(m_options, configuration::MqttPrivateKey);
        auto cert = GetOption<string>(m_options, configuration::MqttCert);
        if (private_key && cert)
        {
          m_tlsContext.set_verify_mode(boost::asio::ssl::verify_peer);
          m_tlsContext.use_certificate_chain_file(*cert);
          m_tlsContext.use_private_key_file(*private_key, boost::asio::ssl::context::pem);
        }
      }

      // m_tlsContext must outlive m_client (the ssl stream holds it by reference)
      boost::asio::ssl::context m_tlsContext {boost::asio::ssl::context::tls};
      bool m_tlsConfigured {false};
      std::unique_ptr<client_t> m_client;
    };

    /// @brief Create an Mqtt WebSocket Client
    class AGENT_LIB_API MqttWSClient : public MqttClientImpl<MqttWSClient>
    {
    public:
      using base = MqttClientImpl<MqttWSClient>;
      using base::base;
      using client_t = am::client<am::protocol_version::v3_1_1, am::protocol::ws>;

      // Out-of-line (mqtt_client_impl.cpp); see extern template declarations below.
      ~MqttWSClient();

      /// @brief Get a shared pointer to this
      /// @return shared pointer to this
      shared_ptr<MqttWSClient> getptr()
      {
        return static_pointer_cast<MqttWSClient>(shared_from_this());
      }

      client_t& makeClient()
      {
        m_client = std::make_unique<client_t>(m_ioContext.get_executor());
        return *m_client;
      }
      client_t& getClient() { return *m_client; }
      bool hasClient() const { return static_cast<bool>(m_client); }
      std::unique_ptr<client_t> releaseClient() { return std::move(m_client); }

      template <typename Handler>
      void asyncHandshake(Handler&& handler)
      {
        m_client->async_underlying_handshake(m_host, std::to_string(m_port), "/",
                                             std::forward<Handler>(handler));
      }

    protected:
      std::unique_ptr<client_t> m_client;
    };

    /// @brief Create an Mqtt TLS WebSocket Client
    class AGENT_LIB_API MqttTlsWSClient : public MqttClientImpl<MqttTlsWSClient>
    {
    public:
      using base = MqttClientImpl<MqttTlsWSClient>;
      using base::base;
      using client_t = am::client<am::protocol_version::v3_1_1, am::protocol::wss>;

      // Out-of-line (mqtt_client_impl.cpp); see extern template declarations below.
      ~MqttTlsWSClient();

      /// @brief Get a shared pointer to this
      /// @return shared pointer to this
      shared_ptr<MqttTlsWSClient> getptr()
      {
        return static_pointer_cast<MqttTlsWSClient>(shared_from_this());
      }

      client_t& makeClient()
      {
        configureTls();
        m_client = std::make_unique<client_t>(m_ioContext.get_executor(), m_tlsContext);
        return *m_client;
      }
      client_t& getClient() { return *m_client; }
      bool hasClient() const { return static_cast<bool>(m_client); }
      std::unique_ptr<client_t> releaseClient() { return std::move(m_client); }

      template <typename Handler>
      void asyncHandshake(Handler&& handler)
      {
        m_client->async_underlying_handshake(m_host, std::to_string(m_port), "/",
                                             std::forward<Handler>(handler));
      }

    protected:
      void configureTls()
      {
        if (m_tlsConfigured)
          return;
        m_tlsConfigured = true;

        auto cacert = GetOption<string>(m_options, configuration::MqttCaCert);
        if (cacert)
          m_tlsContext.load_verify_file(*cacert);
      }

      // m_tlsContext must outlive m_client (the ssl stream holds it by reference)
      boost::asio::ssl::context m_tlsContext {boost::asio::ssl::context::tls};
      bool m_tlsConfigured {false};
      std::unique_ptr<client_t> m_client;
    };

    // Instantiate the async_mqtt-heavy MqttClientImpl<> once, in
    // mqtt_client_impl.cpp, rather than in every TU that includes this header.
    // Without this, the full async_mqtt/Boost.Asio template instantiation (with
    // debug info) is duplicated across all 7 TUs that construct these clients,
    // which pushes the Debug agent_lib past the 4 GB COFF limit (LNK1248) on MSVC.
    //
    // No AGENT_LIB_API here: the export is carried solely by the explicit
    // instantiation definitions in mqtt_client_impl.cpp.
    //
    // Skipped only on Windows while building the shared agent_lib itself: the
    // concrete clients above are AGENT_LIB_API, and exporting a class implicitly
    // dllexports its MqttClientImpl<> base, which MSVC then rejects as
    // incompatible with `extern` (C4910). There the derived-class export
    // instantiates the base in each TU anyway, so the extern declarations would
    // save nothing. Static builds (where the 4 GB limit applies) and DLL
    // consumers keep them.
    //
    // Not on ELF/Mach-O: there AGENT_LIB_API is visibility("default"), and
    // without the extern declarations every agent_lib TU implicitly instantiates
    // the members with hidden visibility; the linker keeps the most restrictive
    // visibility, which hides the explicitly instantiated, exported members
    // from consumers (undefined references in the shared-build tests).
#if !(defined(_WINDOWS) && defined(AGENT_BUILD_SHARED_LIB))
    extern template class MqttClientImpl<MqttTcpClient>;
    extern template class MqttClientImpl<MqttTlsClient>;
    extern template class MqttClientImpl<MqttWSClient>;
    extern template class MqttClientImpl<MqttTlsWSClient>;
#endif

  }  // namespace mqtt_client
}  // namespace mtconnect
