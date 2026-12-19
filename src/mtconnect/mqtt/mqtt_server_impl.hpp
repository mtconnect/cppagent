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

#include <boost/asio/ssl.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/log/trivial.hpp>

#include <inttypes.h>
#include <memory>
#include <optional>
#include <sstream>
#include <string>

#include <async_mqtt/all.hpp>
#include <async_mqtt/asio_bind/predefined_layer/mqtts.hpp>
#include <async_mqtt/asio_bind/predefined_layer/ws.hpp>
#include <async_mqtt/asio_bind/predefined_layer/wss.hpp>
#include <broker/broker.hpp>
#include <broker/endpoint_variant.hpp>

#include "mqtt_server.hpp"
#include "mtconnect/configuration/config_options.hpp"
#include "mtconnect/source/adapter/adapter.hpp"
#include "mtconnect/source/adapter/mqtt/mqtt_adapter.hpp"

namespace mtconnect {
  using namespace observation;
  using namespace entity;
  using namespace pipeline;
  using namespace source::adapter;

  namespace mqtt_server {
    namespace am = async_mqtt;
    namespace bs = boost::beast;

    /// @brief Server-side endpoint variant supporting all four transports; the embedded
    ///        async_mqtt broker routes any of them.
    using epv_type =
        am::basic_endpoint_variant<am::role::server, 2, am::protocol::mqtt, am::protocol::ws,
                                   am::protocol::mqtts, am::protocol::wss>;

    /// @brief Test-fixture MQTT broker backed by the async_mqtt embedded broker (the same broker
    ///        used by MqttBrokerAdapter). It listens on a single transport and routes PUBLISH
    ///        packets to subscribers. Both anonymous clients and clients presenting any
    ///        username/password are accepted, so tests can exercise credentialed sinks/clients
    ///        without configuring matching users on the broker.
    class MqttServerImpl : public MqttServer
    {
    public:
      enum class Transport
      {
        Tcp,
        Tls,
        Wss
      };

      MqttServerImpl(boost::asio::io_context& ioContext, const ConfigOptions& options,
                     Transport transport)
        : MqttServer(ioContext),
          m_options(options),
          m_transport(transport),
          m_host(GetOption<std::string>(options, configuration::ServerIp).value_or("127.0.0.1")),
          m_broker(ioContext.get_executor())
      {
        m_broker.set_security(makeSecurity());

        m_port = GetOption<int>(options, configuration::MqttPort).value_or(1883);

        std::stringstream url;
        url << "mqtt://" << m_host << ':' << m_port;
        m_url = url.str();
      }

      ~MqttServerImpl() override { stop(); }

      bool start() override
      {
        NAMED_SCOPE("MqttServer::start");

        if (m_transport == Transport::Tls || m_transport == Transport::Wss)
          m_tlsContext.emplace(makeTlsContext());

        auto address = boost::asio::ip::make_address(m_host);
        boost::asio::ip::tcp::endpoint endpoint(address, m_port);
        m_acceptor.emplace(m_ioContext, endpoint);
        m_port = m_acceptor->local_endpoint().port();

        std::stringstream url;
        url << "mqtt://" << m_host << ':' << m_port;
        m_url = url.str();

        switch (m_transport)
        {
          case Transport::Tls:
            acceptMqtts(*m_acceptor);
            break;
          case Transport::Wss:
            acceptWss(*m_acceptor);
            break;
          case Transport::Tcp:
          default:
            acceptMqtt(*m_acceptor);
            break;
        }

        m_running = true;
        LOG(info) << "MQTT test server: listening on " << m_host << ':' << m_port;

        return true;
      }

      void stop() override
      {
        if (!m_running)
          return;
        m_running = false;

        boost::system::error_code ec;
        if (m_acceptor)
          m_acceptor->close(ec);
      }

    protected:
      /// @brief Accept a plain TCP (mqtt) connection and hand it to the broker
      void acceptMqtt(boost::asio::ip::tcp::acceptor& acceptor)
      {
        auto epsp =
            std::make_shared<am::basic_endpoint<am::role::server, 2, am::protocol::mqtt>>(
                am::protocol_version::undetermined,
                boost::asio::make_strand(m_ioContext.get_executor()));
        auto& lowest = epsp->lowest_layer();
        acceptor.async_accept(
            lowest, [self = getptr(), &acceptor, epsp](boost::system::error_code ec) mutable {
              if (!ec)
              {
                epsp->underlying_accepted();
                self->m_broker.handle_accept(epv_type {am::force_move(epsp)});
              }
              if (acceptor.is_open())
                self->acceptMqtt(acceptor);
            });
      }

      /// @brief Accept a TLS (mqtts) connection, run the TLS handshake and hand it to the broker
      void acceptMqtts(boost::asio::ip::tcp::acceptor& acceptor)
      {
        auto epsp =
            std::make_shared<am::basic_endpoint<am::role::server, 2, am::protocol::mqtts>>(
                am::protocol_version::undetermined,
                boost::asio::make_strand(m_ioContext.get_executor()), *m_tlsContext);
        auto& lowest = epsp->lowest_layer();
        acceptor.async_accept(
            lowest, [self = getptr(), &acceptor, epsp](boost::system::error_code ec) mutable {
              if (!ec)
              {
                epsp->next_layer().async_handshake(
                    boost::asio::ssl::stream_base::server,
                    [self, epsp](boost::system::error_code hec) mutable {
                      if (!hec)
                      {
                        epsp->underlying_accepted();
                        self->m_broker.handle_accept(epv_type {am::force_move(epsp)});
                      }
                      else
                        LOG(debug) << "MQTT test server: TLS handshake failed: " << hec.message();
                    });
              }
              if (acceptor.is_open())
                self->acceptMqtts(acceptor);
            });
      }

      /// @brief Accept a WebSocket-over-TLS (wss) connection, run the TLS handshake, upgrade and
      ///        hand it to the broker
      void acceptWss(boost::asio::ip::tcp::acceptor& acceptor)
      {
        auto epsp =
            std::make_shared<am::basic_endpoint<am::role::server, 2, am::protocol::wss>>(
                am::protocol_version::undetermined,
                boost::asio::make_strand(m_ioContext.get_executor()), *m_tlsContext);
        auto& lowest = epsp->lowest_layer();
        acceptor.async_accept(
            lowest, [self = getptr(), &acceptor, epsp](boost::system::error_code ec) mutable {
              if (!ec)
              {
                epsp->next_layer().next_layer().async_handshake(
                    boost::asio::ssl::stream_base::server,
                    [self, epsp](boost::system::error_code hec) mutable {
                      if (!hec)
                        self->upgradeWs(epsp);
                      else
                        LOG(debug) << "MQTT test server: TLS handshake failed: " << hec.message();
                    });
              }
              if (acceptor.is_open())
                self->acceptWss(acceptor);
            });
      }

      /// @brief Read the HTTP upgrade request and complete the WebSocket handshake, then hand the
      ///        endpoint to the broker.
      template <typename Endpoint>
      void upgradeWs(std::shared_ptr<Endpoint> epsp)
      {
        auto sb = std::make_shared<boost::asio::streambuf>();
        auto request = std::make_shared<bs::http::request<bs::http::string_body>>();
        auto& wsLayer = epsp->next_layer();
        bs::http::async_read(
            wsLayer.next_layer(), *sb, *request,
            [self = getptr(), epsp, sb, request](boost::system::error_code ec, std::size_t) mutable {
              if (ec || !bs::websocket::is_upgrade(*request))
              {
                if (ec)
                  LOG(debug) << "MQTT test server: WebSocket upgrade read failed: " << ec.message();
                return;
              }

              auto& wsLayer = epsp->next_layer();
              for (auto it = request->find(bs::http::field::sec_websocket_protocol);
                   it != request->end(); ++it)
              {
                if (it->value() == "mqtt")
                {
                  wsLayer.set_option(bs::websocket::stream_base::decorator(
                      [name = it->name(), value = it->value()](bs::websocket::response_type& res) {
                        res.set(name, value);
                      }));
                  break;
                }
              }

              wsLayer.async_accept(*request, [self, epsp](boost::system::error_code aec) mutable {
                if (!aec)
                {
                  epsp->underlying_accepted();
                  self->m_broker.handle_accept(epv_type {am::force_move(epsp)});
                }
                else
                  LOG(debug) << "MQTT test server: WebSocket accept failed: " << aec.message();
              });
            });
      }

      boost::asio::ssl::context makeTlsContext()
      {
        using namespace configuration;
        using ctx_t = boost::asio::ssl::context;

        ctx_t ctx(ctx_t::tls_server);
        ctx.set_options(ctx_t::default_workarounds | ctx_t::single_dh_use);

        auto cert = GetOption<std::string>(m_options, TlsCertificateChain);
        auto key = GetOption<std::string>(m_options, TlsPrivateKey);
        if (cert && key)
        {
          ctx.use_certificate_chain_file(*cert);
          ctx.use_private_key_file(*key, ctx_t::pem);
        }
        if (auto dh = GetOption<std::string>(m_options, TlsDHKey))
          ctx.use_tmp_dh_file(*dh);

        if (IsOptionSet(m_options, TlsVerifyClientCertificate))
        {
          ctx.set_verify_mode(boost::asio::ssl::verify_peer |
                              boost::asio::ssl::verify_fail_if_no_peer_cert);
          if (auto cas = GetOption<std::string>(m_options, TlsClientCAs))
            ctx.load_verify_file(*cas);
        }
        else
        {
          ctx.set_verify_mode(boost::asio::ssl::verify_none);
        }

        return ctx;
      }

      /// @brief Build a permissive broker security that accepts anonymous clients and clients
      ///        presenting any username/password (the "unauthenticated" fallback user), both
      ///        authorized to publish and subscribe on every topic.
      static am::security makeSecurity()
      {
        static constexpr const char* config = R"({
          "authentication": [
            { "name": "anonymous", "method": "anonymous" },
            { "name": "unauth", "method": "unauthenticated" }
          ],
          "authorization": [
            { "topic": "#",
              "allow": { "pub": ["anonymous", "unauth"], "sub": ["anonymous", "unauth"] } }
          ]
        })";
        std::istringstream json(config);
        am::security sec;
        sec.load_json(json);
        return sec;
      }

      std::shared_ptr<MqttServerImpl> getptr()
      {
        return std::static_pointer_cast<MqttServerImpl>(shared_from_this());
      }

      ConfigOptions m_options;
      Transport m_transport;
      std::string m_host;
      bool m_running {false};
      am::broker<epv_type> m_broker;
      std::optional<boost::asio::ssl::context> m_tlsContext;
      std::optional<boost::asio::ip::tcp::acceptor> m_acceptor;
    };

    /// @brief Create an Mqtt TCP test server
    class MqttTcpServer : public MqttServerImpl
    {
    public:
      MqttTcpServer(boost::asio::io_context& ioContext, const ConfigOptions& options)
        : MqttServerImpl(ioContext, options, Transport::Tcp)
      {}
    };

    /// @brief Create an Mqtt TLS test server
    class MqttTlsServer : public MqttServerImpl
    {
    public:
      MqttTlsServer(boost::asio::io_context& ioContext, const ConfigOptions& options)
        : MqttServerImpl(ioContext, options, Transport::Tls)
      {}
    };

    /// @brief Create an Mqtt TLS WebSocket test server
    class MqttTlsWSServer : public MqttServerImpl
    {
    public:
      MqttTlsWSServer(boost::asio::io_context& ioContext, const ConfigOptions& options)
        : MqttServerImpl(ioContext, options, Transport::Wss)
      {}
    };
  }  // namespace mqtt_server
}  // namespace mtconnect
