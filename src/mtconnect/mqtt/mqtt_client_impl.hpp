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
#include <boost/thread.hpp>
#include <boost/uuid/name_generator_sha1.hpp>

#include <chrono>
#include <functional>
#include <inttypes.h>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <utility>

#include <async_mqtt/all.hpp>
#include <async_mqtt/asio_bind/predefined_layer/mqtts.hpp>
#include <async_mqtt/asio_bind/predefined_layer/ws.hpp>
#include <async_mqtt/asio_bind/predefined_layer/wss.hpp>

#include "mqtt_client.hpp"
#include "mtconnect/configuration/async_context.hpp"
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
    /// (redboltz/async_mqtt) which uses a pull model: send a CONNECT packet, then
    /// pump incoming packets with an `async_recv` loop.
    /// The client speaks MQTT v3.1.1, matching the wire behavior of the previous
    /// mqtt_cpp client.
    ///
    /// Acknowledgements: this uses `async_mqtt::endpoint` and not `async_mqtt::client`.
    /// `client` starts to wait for a PUBACK, PUBCOMP, or SUBACK when the write of the
    /// request completes, but the acknowledgement can be handled before that, even on
    /// one thread, since the order in which the completion of a write and a read are
    /// reported is up to the operating system. `client` drops such an acknowledgement
    /// and the publish never completes. Here, the packet id is recorded in `m_pending`
    /// before the request is sent, so the order does not matter.
    ///
    /// Threading: an async_mqtt endpoint may not be shared between threads. Each client
    /// has its own `io_context`, run by exactly one thread (see `Runtime`).
    ///
    /// - The async_mqtt endpoint, reconnect timer, and `m_pending` are only used on that
    ///   thread while it is running.
    /// - That thread never touches agent state. Handlers and publish callbacks are
    ///   posted to a strand on the agent's `io_context`, so they are deferred while
    ///   the agent pauses its workers to change the device model. The connection
    ///   and its keep-alive continue during the pause.
    /// - `stop()` joins the thread, so its handlers can safely use `this`. They must
    ///   not own a `shared_ptr` to the client, or the thread could join itself.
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
          m_agentStrand(boost::asio::make_strand(ioContext))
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

      /// The concrete clients call `stop()` in their destructors, while the async_mqtt client they
      /// own still exists.
      ~MqttClientImpl() = default;

      Derived& derived() { return static_cast<Derived&>(*this); }

      /// @brief Start the Mqtt Client and the thread that runs it
      bool start() override
      {
        NAMED_SCOPE("MqttClient::start");

        std::lock_guard<std::mutex> lifecycle(m_lifecycleMutex);
        if (m_running)
          return true;

        // Created here and not in the constructor because the agent forks between the two when it
        // is run as a daemon, and threads do not survive a fork.
        auto runtime = std::make_shared<Runtime>();
        {
          std::lock_guard<std::mutex> lock(m_runtimeMutex);
          m_runtime = runtime;
        }
        m_running = true;

        boost::asio::post(runtime->m_context, [this]() { connect(); });
        runtime->start();

        return true;
      }

      /// @brief Stop the Mqtt Client. The client's thread has ended when this returns.
      void stop() override
      {
        std::lock_guard<std::mutex> lifecycle(m_lifecycleMutex);
        if (!m_running)
          return;

        m_running = false;
        m_connected = false;

        std::shared_ptr<Runtime> runtime;
        {
          std::lock_guard<std::mutex> lock(m_runtimeMutex);
          runtime = std::move(m_runtime);
        }

        // Runs after everything that has already been queued for publishing.
        auto* raw = runtime.get();
        boost::asio::post(raw->m_context, [this, raw]() { shutdown(*raw); });
        runtime->join();

        // The thread is gone, so the client can be destroyed here if shutdown() was not reached.
        derived().releaseClient();
        m_pending.reset();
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

          auto pid = derived().getClient().acquire_unique_packet_id();
          if (!pid)
          {
            LOG(error) << "Subscribe failed: no packet id available for " << topic;
            return;
          }

          std::vector<am::topic_subopts> entries;
          entries.emplace_back(topic, am::qos::at_least_once);
          sendRequest(*pid, am::v3_1_1::subscribe_packet {*pid, am::force_move(entries)},
                      [topic](am::error_code ec) {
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
      /// @param callback called on the agent's `io_context` when the publish completes or fails. It
      ///        is not called if the client is stopped first.
      /// @return `true` if the client is connected and the message was queued for publishing
      bool asyncPublish(const std::string& topic, const std::string& payload,
                        std::function<void(std::error_code)> callback, bool retain = true,
                        QOS qos = QOS::at_least_once) override
      {
        return doPublish(topic, payload, retain, qos, std::move(callback));
      }

    protected:
      /// @brief Called with the result of a request
      using Completion = std::function<void(am::error_code)>;

      /// @brief The requests on one connection that have not been acknowledged, by packet id
      using PendingRequests = std::map<am::packet_id_type, Completion>;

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

      /// @brief Send a publish. Only called on the client's thread.
      ///
      /// The callback is always moved, never copied. It can own agent objects, such as a sampler
      /// that is registered with data items, which must not be released on the client's thread.
      void publishOnClient(const std::string& topic, const std::string& payload, bool retain,
                           QOS qos, std::function<void(std::error_code)> callback)
      {
        if (!m_established)
        {
          published(topic, boost::asio::error::not_connected, std::move(callback));
          return;
        }

        am::qos mqos = toQos(qos);
        am::pub::opts opts {mqos};
        opts |= retain ? am::pub::retain::yes : am::pub::retain::no;

        auto onDone = [this, topic](std::function<void(std::error_code)>&& cb) {
          return [this, topic, cb = std::move(cb)](am::error_code ec) mutable {
            published(topic, ec, std::move(cb));
          };
        };

        if (mqos == am::qos::at_most_once)
        {
          // Not acknowledged, so it is complete once it has been written.
          derived().getClient().async_send(am::v3_1_1::publish_packet {topic, payload, opts},
                                           onDone(std::move(callback)));
        }
        else
        {
          auto pid = derived().getClient().acquire_unique_packet_id();
          if (!pid)
          {
            LOG(error) << "Publish failed: no packet id available for " << topic;
            published(topic, boost::asio::error::no_buffer_space, std::move(callback));
            return;
          }
          sendRequest(*pid, am::v3_1_1::publish_packet {*pid, topic, payload, opts},
                      onDone(std::move(callback)));
        }
      }

      /// @brief Send a packet that the broker acknowledges. Only called on the client's thread.
      /// @param pid the packet id of the request
      /// @param packet the packet to send
      /// @param completion called when the request is acknowledged or fails
      template <typename Packet>
      void sendRequest(am::packet_id_type pid, Packet&& packet, Completion&& completion)
      {
        // Must be done first, the acknowledgement can arrive before the write completes.
        m_pending->insert_or_assign(pid, std::move(completion));

        // Packet ids are reused by the next connection, so refer to the requests of this one.
        derived().getClient().async_send(std::forward<Packet>(packet),
                                         [pending = m_pending, pid](am::error_code ec) {
                                           if (ec)
                                             complete(*pending, pid, ec);
                                         });
      }

      /// @brief Complete a request, if it has not been completed already
      static void complete(PendingRequests& pending, am::packet_id_type pid, am::error_code ec)
      {
        if (auto request = pending.extract(pid))
          request.mapped()(ec);
      }

      /// @brief Fail all the requests that can no longer be acknowledged
      static void failAll(PendingRequests& pending)
      {
        for (auto& request : std::exchange(pending, {}))
          request.second(boost::asio::error::operation_aborted);
      }

      /// @brief Report the result of a publish
      void published(const std::string& topic, am::error_code ec,
                     std::function<void(std::error_code)> callback)
      {
        if (ec)
          LOG(error) << "MqttClientImpl::publish: Publish failed to topic " << topic << ": "
                     << ec.message();
        if (callback)
          postToAgent([callback = std::move(callback), ec](const std::shared_ptr<MqttClient>&) {
            callback(ec);
          });
      }

      void connect()
      {
        NAMED_SCOPE("MqttClientImpl::connect");

        if (!m_running)
          return;

        postToAgent([this](const std::shared_ptr<MqttClient>& self) {
          if (m_handler && m_handler->m_connecting)
            m_handler->m_connecting(self);
        });

        // Build a fresh client for each connection attempt so reconnects start
        // from a clean underlying transport.
        m_established = false;
        m_pending = std::make_shared<PendingRequests>();
        auto& client = derived().makeClient(clientExecutor());
        client.set_auto_pub_response(true);
        client.set_auto_ping_response(true);

        derived().asyncHandshake([this](am::error_code ec) {
          LOG(debug) << "MQTT handshake complete: " << ec.message();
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

          derived().getClient().async_send(am::force_move(packet), [this](am::error_code ec) {
            if (!m_running)
              return;

            if (ec)
            {
              LOG(info) << "MQTT " << m_url << ": connection failed: " << ec.message();
              disconnected();
              return;
            }

            recvLoop();
          });
        });
      }

      /// @brief Handle the broker's answer to the CONNECT
      /// @return `true` if the connection was accepted
      bool connectAcknowledged(const am::v3_1_1::connack_packet& connack)
      {
        if (connack.code() != am::connect_return_code::accepted)
        {
          LOG(info) << "MQTT ConnAck: MQTT connection failed: "
                    << am::make_error_code(connack.code()).message();
          disconnected();
          return false;
        }

        LOG(info) << "MQTT ConnAck: MQTT Connected";
        m_established = true;

        postToAgent([this](const std::shared_ptr<MqttClient>& self) {
          if (m_handler && m_handler->m_connected)
          {
            m_handler->m_connected(self);
          }
          else
          {
            LOG(debug) << "No connect handler, setting connected";
            m_connected = true;
          }
        });

        return true;
      }

      /// @brief Pull the next incoming packet and re-arm.
      void recvLoop()
      {
        derived().getClient().async_recv([this](am::error_code ec, auto pv) {
          if (!m_running)
            return;

          if (ec)
          {
            LOG(info) << "MQTT " << m_url << ": connection closed: " << ec.message();
            disconnected();
            return;
          }

          bool open = true;
          if (pv)
          {
            pv->visit(am::overload {
                [&](const am::v3_1_1::connack_packet& p) { open = connectAcknowledged(p); },
                [&](const am::v3_1_1::publish_packet& p) {
                  LOG(trace) << "topic_name: " << p.topic();
                  receive(std::string(p.topic()), std::string(p.payload()));
                },
                [&](const am::v3_1_1::puback_packet& p) {
                  complete(*m_pending, p.packet_id(), {});
                },
                // Ends a QoS 2 publish. The endpoint has already answered the PUBREC.
                [&](const am::v3_1_1::pubcomp_packet& p) {
                  complete(*m_pending, p.packet_id(), {});
                },
                [&](const am::v3_1_1::suback_packet& p) {
                  // There is one topic in each SUBSCRIBE
                  complete(*m_pending, p.packet_id(),
                           p.entries().empty()
                               ? am::make_error_code(am::disconnect_reason_code::protocol_error)
                               : am::make_error_code(p.entries().front()));
                },
                [](const auto&) {}});
          }

          if (open)
            recvLoop();
        });
      }

      void receive(std::string topic, std::string contents)
      {
        postToAgent([this, topic = std::move(topic),
                     contents = std::move(contents)](const std::shared_ptr<MqttClient>& self) {
          if (m_handler && m_handler->m_receive)
            m_handler->m_receive(self, topic, contents);
        });
      }

      void disconnected()
      {
        NAMED_SCOPE("MqttClientImpl::disconnected");

        m_established = false;
        m_connected = false;

        failAll(*m_pending);

        LOG(info) << "Calling handler disconnected";

        postToAgent([this](const std::shared_ptr<MqttClient>& self) {
          // Again, because a connected handler that was still queued will have set it.
          m_connected = false;
          if (m_handler && m_handler->m_disconnected)
            m_handler->m_disconnected(self);
        });

        reconnect();
      }

      void reconnect()
      {
        NAMED_SCOPE("MqttClientImpl::reconnect");

        auto runtime = getRuntime();
        if (!runtime)
          return;

        LOG(info) << "Start reconnect timer";

        runtime->m_reconnectTimer.expires_after(m_connectInterval);
        runtime->m_reconnectTimer.async_wait([this](const boost::system::error_code& error) {
          if (!error && m_running)
          {
            LOG(info) << "MqttClientImpl::reconnect: reconnect now";
            connect();
          }
        });
      }

    protected:
      /// @brief The `io_context` for one client and the single thread that runs it
      struct Runtime
      {
        // One thread runs the context. The hint is left at the default since other threads post.
        boost::asio::io_context m_context;
        boost::asio::executor_work_guard<boost::asio::io_context::executor_type> m_guard {
            boost::asio::make_work_guard(m_context)};
        boost::asio::steady_timer m_reconnectTimer {m_context};
        boost::asio::steady_timer m_disconnectTimer {m_context};
        boost::thread m_thread;

        void start()
        {
          boost::thread::attributes attrs;
#ifndef _WINDOWS
          // musl's default stack is too small, as for the agent's workers.
          if (attrs.get_stack_size() < configuration::AsyncContext::WorkerStackSize)
            attrs.set_stack_size(configuration::AsyncContext::WorkerStackSize);
#endif
          m_thread = boost::thread(attrs, [this]() {
            while (!m_context.stopped())
            {
              try
              {
                m_context.run();
              }
              catch (const std::exception& e)
              {
                LOG(error) << "MQTT client: uncaught exception: " << e.what();
              }
            }
          });
        }

        void join()
        {
          if (m_thread.joinable())
            m_thread.join();
        }
      };

      /// @brief Longest time to wait for the DISCONNECT to be sent when stopping
      static constexpr std::chrono::milliseconds DisconnectTimeout {1000};

      std::shared_ptr<Runtime> getRuntime()
      {
        std::lock_guard<std::mutex> lock(m_runtimeMutex);
        return m_runtime;
      }

      /// @brief Get the executor for the async_mqtt client. Only called on the client's thread.
      boost::asio::any_io_executor clientExecutor()
      {
        auto runtime = getRuntime();
        return runtime ? runtime->m_context.get_executor() : m_ioContext.get_executor();
      }

      /// @brief Run a function on the client's thread
      /// @return `false` if the client has been stopped
      template <typename F>
      bool postToClient(F&& f)
      {
        std::lock_guard<std::mutex> lock(m_runtimeMutex);
        if (!m_runtime)
          return false;
        boost::asio::post(m_runtime->m_context, std::forward<F>(f));
        return true;
      }

      /// @brief Run a function on the agent's `io_context`, in order, unless the client has stopped
      template <typename F>
      void postToAgent(F&& f)
      {
        boost::asio::post(m_agentStrand,
                          [weak = this->weak_from_this(), f = std::forward<F>(f)]() mutable {
                            if (auto self = weak.lock(); self && self->isRunning())
                              f(self);
                          });
      }

      /// @brief Disconnect cleanly and end the client's thread. Only called on the client's thread.
      void shutdown(Runtime& runtime)
      {
        runtime.m_reconnectTimer.cancel();

        if (!m_established || !derived().hasClient())
        {
          runtime.m_context.stop();
          return;
        }

        m_established = false;
        runtime.m_disconnectTimer.expires_after(DisconnectTimeout);
        runtime.m_disconnectTimer.async_wait([&runtime](const boost::system::error_code& ec) {
          if (!ec)
            runtime.m_context.stop();
        });

        derived().getClient().async_send(
            am::v3_1_1::disconnect_packet {}, [&runtime, url = m_url](am::error_code ec) {
              LOG(info) << url << " disconnected: " << ec.message();
              runtime.m_context.stop();
            });
      }

    protected:
      ConfigOptions m_options;

      std::string m_host;

      unsigned int m_port {1883};

      std::optional<std::string> m_username;
      std::optional<std::string> m_password;

      // Orders the handlers and callbacks that run on the agent's workers
      boost::asio::strand<boost::asio::io_context::executor_type> m_agentStrand;

      // CONNACK received and connection not lost. Only used on the client's thread.
      bool m_established {false};

      // The requests on the current connection. Only used on the client's thread.
      std::shared_ptr<PendingRequests> m_pending;

      std::mutex m_lifecycleMutex;  // serializes start() and stop()
      std::mutex m_runtimeMutex;    // protects m_runtime
      std::shared_ptr<Runtime> m_runtime;
    };

    /// @brief Create an Mqtt TCP Client
    class AGENT_LIB_API MqttTcpClient : public MqttClientImpl<MqttTcpClient>
    {
    public:
      using base = MqttClientImpl<MqttTcpClient>;
      using base::base;
      using client_t = am::endpoint<am::role::client, am::protocol::mqtt>;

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

      client_t& makeClient(const boost::asio::any_io_executor& executor)
      {
        m_client = std::make_unique<client_t>(am::protocol_version::v3_1_1, executor);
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
      using client_t = am::endpoint<am::role::client, am::protocol::mqtts>;

      // Out-of-line (mqtt_client_impl.cpp); see extern template declarations below.
      ~MqttTlsClient();

      /// @brief Get a shared pointer to this
      /// @return shared pointer to this
      shared_ptr<MqttTlsClient> getptr()
      {
        return static_pointer_cast<MqttTlsClient>(shared_from_this());
      }

      client_t& makeClient(const boost::asio::any_io_executor& executor)
      {
        configureTls();
        m_client = std::make_unique<client_t>(am::protocol_version::v3_1_1, executor, m_tlsContext);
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
      using client_t = am::endpoint<am::role::client, am::protocol::ws>;

      // Out-of-line (mqtt_client_impl.cpp); see extern template declarations below.
      ~MqttWSClient();

      /// @brief Get a shared pointer to this
      /// @return shared pointer to this
      shared_ptr<MqttWSClient> getptr()
      {
        return static_pointer_cast<MqttWSClient>(shared_from_this());
      }

      client_t& makeClient(const boost::asio::any_io_executor& executor)
      {
        m_client = std::make_unique<client_t>(am::protocol_version::v3_1_1, executor);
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
      using client_t = am::endpoint<am::role::client, am::protocol::wss>;

      // Out-of-line (mqtt_client_impl.cpp); see extern template declarations below.
      ~MqttTlsWSClient();

      /// @brief Get a shared pointer to this
      /// @return shared pointer to this
      shared_ptr<MqttTlsWSClient> getptr()
      {
        return static_pointer_cast<MqttTlsWSClient>(shared_from_this());
      }

      client_t& makeClient(const boost::asio::any_io_executor& executor)
      {
        configureTls();
        m_client = std::make_unique<client_t>(am::protocol_version::v3_1_1, executor, m_tlsContext);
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
