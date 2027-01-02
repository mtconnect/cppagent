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
#include <functional>
#include <inttypes.h>
#include <memory>
#include <random>
#include <utility>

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

    /// @brief The async_mqtt client for a concrete client, which is incomplete in its base
    template <typename Derived>
    struct MqttClientTransport;

    class MqttTcpClient;
    class MqttTlsClient;
    class MqttWSClient;
    class MqttTlsWSClient;

    template <typename Protocol>
    struct MqttClientType
    {
      using client_t = am::client<am::protocol_version::v3_1_1, Protocol>;
    };

    template <>
    struct MqttClientTransport<MqttTcpClient> : MqttClientType<am::protocol::mqtt>
    {};
    template <>
    struct MqttClientTransport<MqttTlsClient> : MqttClientType<am::protocol::mqtts>
    {};
    template <>
    struct MqttClientTransport<MqttWSClient> : MqttClientType<am::protocol::ws>
    {};
    template <>
    struct MqttClientTransport<MqttTlsWSClient> : MqttClientType<am::protocol::wss>
    {};

    /// @brief The Mqtt Client Source
    ///
    /// Ported from mqtt_cpp (handler-registration + push model) to async_mqtt
    /// (redboltz/async_mqtt) which uses a pull model: send a CONNECT packet, then
    /// pump incoming packets with an `async_recv` loop.
    /// The client speaks MQTT v3.1.1, matching the wire behavior of the previous
    /// mqtt_cpp client.
    ///
    /// Threading: an async_mqtt client may only be used by one thread at a time. The
    /// async_mqtt client, the reconnect timer, and the handlers and publish callbacks
    /// all run on a strand of the agent's `io_context`, so they use the agent's worker
    /// threads and stop while those are paused. The public methods can be called from any
    /// thread, they post to the strand.
    ///
    /// The strand is only sufficient with an async_mqtt that has the fix for
    /// https://github.com/redboltz/async_mqtt/issues/462. Without it, an acknowledgement
    /// that is handled before the completion of the write it answers is lost, and the
    /// publish never completes.
    ///
    /// Handlers own a `shared_ptr` to this, so it exists until `stop()` has closed the
    /// connection. They also hold the connection they were started for and do nothing when
    /// it is not the current one.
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
          m_strand(boost::asio::make_strand(ioContext)),
          m_reconnectTimer(m_strand)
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

      ~MqttClientImpl() = default;

      using client_t = typename MqttClientTransport<Derived>::client_t;

      Derived& derived() { return static_cast<Derived&>(*this); }

      /// @brief Start the Mqtt Client
      bool start() override
      {
        NAMED_SCOPE("MqttClient::start");

        if (!m_running.exchange(true))
          boost::asio::post(m_strand, [this, self = shared_from_this()]() { connect(); });

        return true;
      }

      /// @brief Stop the Mqtt Client. Returns before the connection has been closed.
      void stop() override
      {
        if (!m_running.exchange(false))
          return;

        m_connected = false;

        // Runs after everything that has already been queued for publishing.
        boost::asio::post(m_strand, [this, self = shared_from_this()]() { shutdown(); });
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

        return postToClient([this, topic]() {
          if (!m_established)
          {
            LOG(warning) << "Subscribe failed: " << topic << ": connection closed";
            return;
          }

          auto pid = m_client->acquire_unique_packet_id();
          if (!pid)
          {
            LOG(error) << "Subscribe failed: no packet id available for " << topic;
            return;
          }

          std::vector<am::topic_subopts> entries;
          entries.emplace_back(topic, am::qos::at_least_once);
          m_client->async_subscribe(
              am::v3_1_1::subscribe_packet {*pid, am::force_move(entries)},
              [topic](am::error_code ec, auto) {
                if (ec)
                  LOG(error) << "Subscribe failed: " << topic << ": " << ec.message();
                else
                  LOG(debug) << "Subscribed to: " << topic;
              });
        });
      }

      /// @brief Publish Topic to the Mqtt Client
      /// @param topic Publishing to the topic
      /// @param payload Publishing to the payload
      /// @return `true` if the client is connected and the message was queued for publishing
      bool publish(const std::string& topic, const std::string& payload, bool retain = true,
                   QOS qos = QOS::at_least_once) override
      {
        return doPublish(topic, payload, retain, qos, nullptr);
      }

      /// @brief Publish Topic to the Mqtt Client and call the async handler
      /// @param topic Publishing to the topic
      /// @param payload Publishing to the payload
      /// @param callback called on the client's strand when the publish completes or fails. It
      ///        is not called if the client is stopped first.
      /// @return `true` if the client is connected and the message was queued for publishing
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

        return postToClient(
            [this, topic, payload, retain, qos, callback = std::move(callback)]() mutable {
              publishOnClient(topic, payload, retain, qos, std::move(callback));
            });
      }

      /// @brief Send a publish. Only called on the strand.
      void publishOnClient(const std::string& topic, const std::string& payload, bool retain,
                           QOS qos, std::function<void(std::error_code)> callback)
      {
        if (!m_established)
        {
          published(m_session, topic, boost::asio::error::not_connected, callback);
          return;
        }

        am::qos mqos = toQos(qos);
        am::pub::opts opts {mqos};
        opts |= retain ? am::pub::retain::yes : am::pub::retain::no;

        am::packet_id_type pid = 0;
        if (mqos != am::qos::at_most_once)
        {
          auto unique = m_client->acquire_unique_packet_id();
          if (!unique)
          {
            LOG(error) << "Publish failed: no packet id available for " << topic;
            published(m_session, topic, boost::asio::error::no_buffer_space, callback);
            return;
          }
          pid = *unique;
        }

        m_client->async_publish(am::v3_1_1::publish_packet {pid, topic, payload, opts},
                                [this, self = shared_from_this(), session = m_session, topic,
                                 callback = std::move(callback)](am::error_code ec, auto) {
                                  published(session, topic, ec, callback);
                                });
      }

      /// @brief Report the result of a publish, unless the client has stopped since it was sent
      void published(uint64_t session, const std::string& topic, am::error_code ec,
                     const std::function<void(std::error_code)>& callback)
      {
        if (!m_running || session != m_session)
          return;
        if (ec)
          LOG(error) << "MqttClientImpl::publish: Publish failed to topic " << topic << ": "
                     << ec.message();
        if (callback)
          callback(ec);
      }

      void connect()
      {
        NAMED_SCOPE("MqttClientImpl::connect");

        if (!m_running)
          return;

        auto self = shared_from_this();
        if (m_handler && m_handler->m_connecting)
          m_handler->m_connecting(self);

        // Build a fresh client for each connection attempt so reconnects start
        // from a clean underlying transport.
        m_established = false;
        m_client = derived().makeClient(m_strand);

        derived().asyncHandshake([this, self, client = m_client](am::error_code ec) {
          if (!isCurrent(client))
            return;

          LOG(debug) << "MQTT handshake complete: " << ec.message();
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

          client->async_start(
              am::force_move(packet),
              [this, self, client](am::error_code ec,
                                   std::optional<am::v3_1_1::connack_packet> connack) {
                if (!isCurrent(client))
                  return;

                if (!ec && connack && connack->code() == am::connect_return_code::accepted)
                {
                  LOG(info) << "MQTT ConnAck: MQTT Connected";
                  m_established = true;
                  recvLoop(client);

                  if (m_handler && m_handler->m_connected)
                  {
                    m_handler->m_connected(self);
                  }
                  else
                  {
                    LOG(debug) << "No connect handler, setting connected";
                    m_connected = true;
                  }
                }
                else
                {
                  LOG(info) << "MQTT ConnAck: MQTT connection failed: " << ec.message();
                  disconnected();
                }
              });
        });
      }

      /// @brief Pull the next incoming PUBLISH and re-arm.
      template <typename Client>
      void recvLoop(const Client& client)
      {
        client->async_recv([this, self = shared_from_this(), client](am::error_code ec, auto pv) {
          if (!isCurrent(client))
            return;

          if (ec)
          {
            LOG(info) << "MQTT " << m_url << ": connection closed: " << ec.message();
            disconnected();
            return;
          }

          if (pv)
          {
            pv->visit(am::overload {[&](const am::v3_1_1::publish_packet& p) {
                                      LOG(trace) << "topic_name: " << p.topic();
                                      if (m_handler && m_handler->m_receive)
                                        m_handler->m_receive(self, std::string(p.topic()),
                                                             std::string(p.payload()));
                                    },
                                    [](const auto&) {}});
          }

          recvLoop(client);
        });
      }

      void disconnected()
      {
        NAMED_SCOPE("MqttClientImpl::disconnected");

        m_established = false;
        m_connected = false;

        LOG(info) << "Calling handler disconnected";

        if (m_handler && m_handler->m_disconnected)
          m_handler->m_disconnected(shared_from_this());

        reconnect();
      }

      void reconnect()
      {
        NAMED_SCOPE("MqttClientImpl::reconnect");

        LOG(info) << "Start reconnect timer";

        m_reconnectTimer.expires_after(m_connectInterval);
        m_reconnectTimer.async_wait([this, self = shared_from_this(),
                                     client = m_client](const boost::system::error_code& error) {
          if (!error && isCurrent(client))
          {
            LOG(info) << "MqttClientImpl::reconnect: reconnect now";
            connect();
          }
        });
      }

    protected:
      /// @brief Longest time to wait for the DISCONNECT to be sent when stopping
      static constexpr std::chrono::milliseconds DisconnectTimeout {1000};

      /// @brief Time between attempts to close a connection that is still being made
      static constexpr std::chrono::milliseconds CloseInterval {50};

      /// @brief Run a function on the strand unless the client has been stopped
      /// @return `false` if the client is not running
      template <typename F>
      bool postToClient(F&& f)
      {
        if (!m_running)
          return false;
        // Not checked again, requests that are queued before stop() are still sent.
        boost::asio::post(m_strand,
                          [self = shared_from_this(), f = std::forward<F>(f)]() mutable { f(); });
        return true;
      }

      /// @brief Check if a handler belongs to the current connection
      template <typename Client>
      bool isCurrent(const Client& client) const
      {
        return m_running && client == m_client;
      }

      /// @brief Disconnect cleanly and close the connection. Only called on the strand.
      void shutdown()
      {
        m_reconnectTimer.cancel();
        m_session++;

        // No longer the current connection, so its handlers do nothing even after a restart.
        auto client = std::exchange(m_client, nullptr);
        if (!client)
          return;

        if (!std::exchange(m_established, false))
        {
          closeUntilReleased(client);
          return;
        }

        auto close = [self = shared_from_this(), client]() {
          boost::system::error_code ec;
          client->lowest_layer().close(ec);
        };

        auto timer = std::make_shared<boost::asio::steady_timer>(m_strand, DisconnectTimeout);
        timer->async_wait([close, timer](const boost::system::error_code& ec) {
          if (!ec)
            close();
        });

        client->async_disconnect([close, timer, url = m_url](am::error_code ec) {
          LOG(info) << url << " disconnected: " << ec.message();
          timer->cancel();
          close();
        });
      }

      /// @brief Close a connection that is still being made. Only called on the strand.
      ///
      /// Closing the socket does not cancel the lookup of the host, and async_mqtt opens the socket
      /// again when the lookup completes. The agent waits for its `io_context` to run out of work
      /// when it reloads, so repeat the close until the handlers have released the connection.
      void closeUntilReleased(const std::weak_ptr<client_t>& connection)
      {
        auto client = connection.lock();
        if (!client)
          return;

        boost::system::error_code ec;
        client->lowest_layer().close(ec);

        auto timer = std::make_shared<boost::asio::steady_timer>(m_strand, CloseInterval);
        timer->async_wait([this, self = shared_from_this(), timer,
                           connection](const boost::system::error_code& ec) {
          if (!ec)
            closeUntilReleased(connection);
        });
      }

    protected:
      ConfigOptions m_options;

      std::string m_host;

      unsigned int m_port {1883};

      std::optional<std::string> m_username;
      std::optional<std::string> m_password;

      // Everything below is only used on the strand
      boost::asio::strand<boost::asio::io_context::executor_type> m_strand;
      boost::asio::steady_timer m_reconnectTimer;

      // CONNACK received and connection not lost
      bool m_established {false};

      // Incremented by every stop, to ignore the results of requests from before it
      uint64_t m_session {0};

      std::shared_ptr<client_t> m_client;
    };

    /// @brief Create an Mqtt TCP Client
    class AGENT_LIB_API MqttTcpClient : public MqttClientImpl<MqttTcpClient>
    {
    public:
      using base = MqttClientImpl<MqttTcpClient>;
      using base::base;
      using base::client_t;

      /// @brief Get a shared pointer to this
      /// @return shared pointer to this
      shared_ptr<MqttTcpClient> getptr()
      {
        return static_pointer_cast<MqttTcpClient>(shared_from_this());
      }

      std::shared_ptr<client_t> makeClient(const boost::asio::any_io_executor& executor)
      {
        return std::make_shared<client_t>(executor);
      }

      template <typename Handler>
      void asyncHandshake(Handler&& handler)
      {
        m_client->async_underlying_handshake(m_host, std::to_string(m_port),
                                             std::forward<Handler>(handler));
      }

    };

    /// @brief Create an Mqtt TLS Client
    class AGENT_LIB_API MqttTlsClient : public MqttClientImpl<MqttTlsClient>
    {
    public:
      using base = MqttClientImpl<MqttTlsClient>;
      using base::base;
      using base::client_t;

      /// @brief Get a shared pointer to this
      /// @return shared pointer to this
      shared_ptr<MqttTlsClient> getptr()
      {
        return static_pointer_cast<MqttTlsClient>(shared_from_this());
      }

      std::shared_ptr<client_t> makeClient(const boost::asio::any_io_executor& executor)
      {
        configureTls();
        return std::make_shared<client_t>(executor, m_tlsContext);
      }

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

      boost::asio::ssl::context m_tlsContext {boost::asio::ssl::context::tls};
      bool m_tlsConfigured {false};
    };

    /// @brief Create an Mqtt WebSocket Client
    class AGENT_LIB_API MqttWSClient : public MqttClientImpl<MqttWSClient>
    {
    public:
      using base = MqttClientImpl<MqttWSClient>;
      using base::base;
      using base::client_t;

      /// @brief Get a shared pointer to this
      /// @return shared pointer to this
      shared_ptr<MqttWSClient> getptr()
      {
        return static_pointer_cast<MqttWSClient>(shared_from_this());
      }

      std::shared_ptr<client_t> makeClient(const boost::asio::any_io_executor& executor)
      {
        return std::make_shared<client_t>(executor);
      }

      template <typename Handler>
      void asyncHandshake(Handler&& handler)
      {
        m_client->async_underlying_handshake(m_host, std::to_string(m_port), "/",
                                             std::forward<Handler>(handler));
      }

    };

    /// @brief Create an Mqtt TLS WebSocket Client
    class AGENT_LIB_API MqttTlsWSClient : public MqttClientImpl<MqttTlsWSClient>
    {
    public:
      using base = MqttClientImpl<MqttTlsWSClient>;
      using base::base;
      using base::client_t;

      /// @brief Get a shared pointer to this
      /// @return shared pointer to this
      shared_ptr<MqttTlsWSClient> getptr()
      {
        return static_pointer_cast<MqttTlsWSClient>(shared_from_this());
      }

      std::shared_ptr<client_t> makeClient(const boost::asio::any_io_executor& executor)
      {
        configureTls();
        return std::make_shared<client_t>(executor, m_tlsContext);
      }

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

      boost::asio::ssl::context m_tlsContext {boost::asio::ssl::context::tls};
      bool m_tlsConfigured {false};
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
