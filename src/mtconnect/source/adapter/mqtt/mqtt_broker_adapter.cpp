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

#include "mqtt_broker_adapter.hpp"

#include <boost/asio/ip/address.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/property_tree/json_parser.hpp>
#include <boost/uuid/uuid_generators.hpp>
#include <boost/uuid/uuid_io.hpp>

#include <atomic>
#include <fstream>
#include <functional>
#include <list>
#include <memory>
#include <optional>

#include <async_mqtt/all.hpp>
#include <async_mqtt/asio_bind/predefined_layer/mqtts.hpp>
#include <async_mqtt/asio_bind/predefined_layer/ws.hpp>
#include <async_mqtt/asio_bind/predefined_layer/wss.hpp>
#include <broker/broker.hpp>
#include <broker/endpoint_variant.hpp>

#include "mtconnect/configuration/config_options.hpp"
#include "mtconnect/mqtt/mqtt_client_impl.hpp"

using namespace std;
namespace asio = boost::asio;
namespace pt = boost::property_tree;
namespace am = async_mqtt;
namespace bs = boost::beast;

namespace mtconnect {
  using namespace pipeline;
  using namespace mqtt_client;

  namespace source::adapter::mqtt_adapter {
    /// @brief Strip `//`, `/* */` and `#` comments from a JSON security file, ignoring comment
    ///        markers inside quoted strings. async_mqtt's own json_remove_comments drops only
    ///        `//` and `/* */`; `#` is supported here for backward compatibility with existing
    ///        mqtt_cpp-format security files (e.g. a `"topic": "#"` rule must be preserved).
    static std::string removeJsonComments(std::istream& in)
    {
      std::string out;
      bool inString = false, escape = false;
      char c;
      while (in.get(c))
      {
        if (inString)
        {
          out += c;
          if (escape)
            escape = false;
          else if (c == '\\')
            escape = true;
          else if (c == '"')
            inString = false;
          continue;
        }

        if (c == '"')
        {
          inString = true;
          out += c;
          continue;
        }

        if (c == '#')
        {
          while (in.get(c) && c != '\n')
          {
          }
          if (in)
            out += '\n';
          continue;
        }

        if (c == '/' && in.peek() == '/')
        {
          while (in.get(c) && c != '\n')
          {
          }
          if (in)
            out += '\n';
          continue;
        }

        if (c == '/' && in.peek() == '*')
        {
          in.get();  // consume '*'
          char prev = 0;
          while (in.get(c))
          {
            if (prev == '*' && c == '/')
              break;
            prev = c;
          }
          continue;
        }

        out += c;
      }
      return out;
    }

    /// @brief Server-side endpoint variant supporting all four transports (TCP, WebSocket,
    ///        TLS and WebSocket-over-TLS). The broker routes any of them.
    using epv_type =
        am::basic_endpoint_variant<am::role::server, 2, am::protocol::mqtt, am::protocol::ws,
                                   am::protocol::mqtts, am::protocol::wss>;

    /// @brief Embedded MQTT broker (async_mqtt) with an external listener for devices and an
    ///        internal loopback listener used by the adapter to subscribe to the ingest topics.
    class MqttBroker : public std::enable_shared_from_this<MqttBroker>
    {
    public:
      MqttBroker(asio::io_context& io, const ConfigOptions& options)
        : m_ioContext(io),
          m_strand(asio::make_strand(io)),
          m_options(options),
          m_broker(m_strand)
      {
        // The ingest user only exists inside this process and can only subscribe to the
        // configured Topics.
        boost::uuids::random_generator gen;
        m_ingestUser = "mtconnect-ingest-" + boost::uuids::to_string(gen());
        m_ingestPassword = boost::uuids::to_string(gen()) + boost::uuids::to_string(gen());
        m_broker.set_security(makeSecurity());
      }

      /// @brief Start the external and internal listeners
      /// @return the port the external listener is bound to
      uint16_t start(const asio::ip::address& address, uint16_t port)
      {
        bool tls = IsOptionSet(m_options, configuration::MqttTls);
        bool ws = IsOptionSet(m_options, configuration::MqttWs);

        if (tls)
          m_tlsContext.emplace(makeTlsContext());

        asio::ip::tcp::endpoint endpoint(address, port);
        m_externalAcceptor.emplace(m_strand, endpoint);
        m_port = m_externalAcceptor->local_endpoint().port();

        // The internal loopback listener is always plain TCP for the ingest subscriber.
        asio::ip::tcp::endpoint internal(asio::ip::address_v4::loopback(), 0);
        m_internalAcceptor.emplace(m_strand, internal);
        m_internalPort = m_internalAcceptor->local_endpoint().port();

        m_running = true;
        asio::post(m_strand, [self = shared_from_this(), tls, ws]() {
          if (!self->m_running)
            return;

          if (tls && ws)
            self->acceptWss(*self->m_externalAcceptor);
          else if (tls)
            self->acceptMqtts(*self->m_externalAcceptor);
          else if (ws)
            self->acceptWs(*self->m_externalAcceptor);
          else
            self->acceptMqtt(*self->m_externalAcceptor);
          self->acceptMqtt(*self->m_internalAcceptor);
        });

        LOG(info) << "MQTT Broker: listening on " << address << ':' << m_port
                  << (tls ? " (TLS)" : "") << (ws ? " (WebSocket)" : "");

        return m_port;
      }

      /// @brief Close the listeners and disconnect all the devices
      ///
      /// The broker is kept alive until the connections have finished with it.
      void stop()
      {
        if (!m_running.exchange(false))
          return;

        asio::post(m_strand, [self = shared_from_this()]() {
          boost::system::error_code ec;
          self->m_externalAcceptor->close(ec);
          self->m_internalAcceptor->close(ec);

          for (auto& connection : self->m_connections)
            connection.m_close();
          self->waitForConnections(50);
        });
      }

      auto getPort() const { return m_port; }
      auto getInternalPort() const { return m_internalPort; }
      const auto& getIngestUser() const { return m_ingestUser; }
      const auto& getIngestPassword() const { return m_ingestPassword; }

    protected:
      /// @brief A connection that can be closed for as long as its endpoint exists
      struct Connection
      {
        std::weak_ptr<void> m_endpoint;
        std::function<void()> m_close;
      };

      /// @brief Remember a connection so it can be closed when the broker stops. Must be called on
      ///        the strand.
      template <typename Endpoint>
      void addConnection(const std::shared_ptr<Endpoint>& epsp)
      {
        m_connections.remove_if([](const auto& c) { return c.m_endpoint.expired(); });
        m_connections.push_back({epsp, [wp = std::weak_ptr<Endpoint>(epsp)]() {
                                   auto ep = wp.lock();
                                   if (!ep)
                                     return;
                                   // The socket may only be used from the endpoint's strand
                                   asio::dispatch(ep->get_executor(), [ep]() {
                                     boost::system::error_code ec;
                                     ep->lowest_layer().close(ec);
                                   });
                                 }});
      }

      /// @brief Hold on to the broker until the connections are gone, their handlers refer to it.
      /// @param tries the number of times to check, limits the wait to 100ms each
      void waitForConnections(int tries)
      {
        m_connections.remove_if([](const auto& c) { return c.m_endpoint.expired(); });
        if (m_connections.empty())
          return;
        if (tries == 0)
        {
          LOG(warning) << "MQTT Broker: " << m_connections.size() << " connections did not close";
          return;
        }

        auto timer = make_shared<asio::steady_timer>(m_strand, 100ms);
        timer->async_wait([self = shared_from_this(), timer, tries](boost::system::error_code ec) {
          if (!ec)
            self->waitForConnections(tries - 1);
        });
      }

      /// @brief Accept a plain TCP (mqtt) connection and hand it to the broker
      void acceptMqtt(asio::ip::tcp::acceptor& acceptor)
      {
        auto epsp = std::make_shared<am::basic_endpoint<am::role::server, 2, am::protocol::mqtt>>(
            am::protocol_version::undetermined, m_strand);
        auto& lowest = epsp->lowest_layer();
        acceptor.async_accept(
            lowest,
            [self = shared_from_this(), &acceptor, epsp](boost::system::error_code ec) mutable {
              if (!self->m_running)
                return;
              if (!ec)
              {
                self->addConnection(epsp);
                epsp->underlying_accepted();
                self->m_broker.handle_accept(epv_type {am::force_move(epsp)});
              }
              self->acceptMqtt(acceptor);
            });
      }

      /// @brief Accept a TLS (mqtts) connection, run the TLS handshake and hand it to the broker
      void acceptMqtts(asio::ip::tcp::acceptor& acceptor)
      {
        auto epsp = std::make_shared<am::basic_endpoint<am::role::server, 2, am::protocol::mqtts>>(
            am::protocol_version::undetermined, m_strand,
            *m_tlsContext);
        auto& lowest = epsp->lowest_layer();
        acceptor.async_accept(
            lowest,
            [self = shared_from_this(), &acceptor, epsp](boost::system::error_code ec) mutable {
              if (!self->m_running)
                return;
              if (!ec)
              {
                self->addConnection(epsp);
                epsp->next_layer().async_handshake(
                    asio::ssl::stream_base::server,
                    [self, epsp](boost::system::error_code hec) mutable {
                      if (!hec)
                      {
                        epsp->underlying_accepted();
                        self->m_broker.handle_accept(epv_type {am::force_move(epsp)});
                      }
                      else
                        LOG(debug) << "MQTT Broker: TLS handshake failed: " << hec.message();
                    });
              }
              self->acceptMqtts(acceptor);
            });
      }

      /// @brief Accept a WebSocket (ws) connection, upgrade and hand it to the broker
      void acceptWs(asio::ip::tcp::acceptor& acceptor)
      {
        auto epsp = std::make_shared<am::basic_endpoint<am::role::server, 2, am::protocol::ws>>(
            am::protocol_version::undetermined, m_strand);
        auto& lowest = epsp->lowest_layer();
        acceptor.async_accept(
            lowest,
            [self = shared_from_this(), &acceptor, epsp](boost::system::error_code ec) mutable {
              if (!self->m_running)
                return;
              if (!ec)
              {
                self->addConnection(epsp);
                self->upgradeWs(epsp);
              }
              self->acceptWs(acceptor);
            });
      }

      /// @brief Accept a WebSocket-over-TLS (wss) connection, run the TLS handshake, upgrade and
      ///        hand it to the broker
      void acceptWss(asio::ip::tcp::acceptor& acceptor)
      {
        auto epsp = std::make_shared<am::basic_endpoint<am::role::server, 2, am::protocol::wss>>(
            am::protocol_version::undetermined, m_strand,
            *m_tlsContext);
        auto& lowest = epsp->lowest_layer();
        acceptor.async_accept(
            lowest,
            [self = shared_from_this(), &acceptor, epsp](boost::system::error_code ec) mutable {
              if (!self->m_running)
                return;
              if (!ec)
              {
                self->addConnection(epsp);
                epsp->next_layer().next_layer().async_handshake(
                    asio::ssl::stream_base::server,
                    [self, epsp](boost::system::error_code hec) mutable {
                      if (!hec)
                        self->upgradeWs(epsp);
                      else
                        LOG(debug) << "MQTT Broker: TLS handshake failed: " << hec.message();
                    });
              }
              self->acceptWss(acceptor);
            });
      }

      /// @brief Read the HTTP upgrade request and complete the WebSocket handshake for a ws or wss
      ///        endpoint, then hand it to the broker. Works for both transports because the HTTP
      ///        bytes are read from the WebSocket stream's next layer (TCP for ws, TLS for wss).
      template <typename Endpoint>
      void upgradeWs(std::shared_ptr<Endpoint> epsp)
      {
        auto sb = std::make_shared<asio::streambuf>();
        auto request = std::make_shared<bs::http::request<bs::http::string_body>>();
        auto& wsLayer = epsp->next_layer();
        bs::http::async_read(
            wsLayer.next_layer(), *sb, *request,
            [self = shared_from_this(), epsp, sb, request](boost::system::error_code ec,
                                                           std::size_t) mutable {
              if (ec || !bs::websocket::is_upgrade(*request))
              {
                if (ec)
                  LOG(debug) << "MQTT Broker: WebSocket upgrade read failed: " << ec.message();
                return;
              }

              auto& wsLayer = epsp->next_layer();
              // Echo the "mqtt" subprotocol back if the client requested it.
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
                  LOG(debug) << "MQTT Broker: WebSocket accept failed: " << aec.message();
              });
            });
      }

      asio::ssl::context makeTlsContext()
      {
        using namespace configuration;
        using ctx_t = asio::ssl::context;

        auto cert = GetOption<string>(m_options, TlsCertificateChain);
        auto key = GetOption<string>(m_options, TlsPrivateKey);
        if (!cert || !key)
        {
          string msg("MQTT Broker: MqttTls requires TlsCertificateChain and TlsPrivateKey");
          LOG(fatal) << msg;
          throw FatalException(msg);
        }

        ctx_t ctx(ctx_t::tls_server);
        ctx.set_options(ctx_t::default_workarounds | ctx_t::no_sslv2 | ctx_t::no_sslv3 |
                        ctx_t::no_tlsv1 | ctx_t::no_tlsv1_1 | ctx_t::single_dh_use);

        if (auto password = GetOption<string>(m_options, TlsCertificatePassword))
        {
          ctx.set_password_callback(
              [password = *password](size_t, ctx_t::password_purpose) { return password; });
        }

        ctx.use_certificate_chain_file(*cert);
        ctx.use_private_key_file(*key, ctx_t::pem);
        if (auto dh = GetOption<string>(m_options, TlsDHKey))
          ctx.use_tmp_dh_file(*dh);

        if (IsOptionSet(m_options, TlsVerifyClientCertificate))
        {
          LOG(info) << "MQTT Broker: Will only accept client connections with valid certificates";
          // Require and verify the client certificate during the TLS handshake; a client with no
          // certificate fails the handshake and is dropped before it can send CONNECT.
          ctx.set_verify_mode(asio::ssl::verify_peer | asio::ssl::verify_fail_if_no_peer_cert);
          if (auto cas = GetOption<string>(m_options, TlsClientCAs))
            ctx.load_verify_file(*cas);
          else
            LOG(warning) << "MQTT Broker: TlsVerifyClientCertificate without TlsClientCAs";
        }
        else
        {
          ctx.set_verify_mode(asio::ssl::verify_none);
        }

        return ctx;
      }

      /// @brief Build the broker security from either MqttBrokerSecurity or
      ///        MqttUserName/MqttPassword, and add the internal ingest user.
      am::security makeSecurity()
      {
        using namespace configuration;

        auto user = [](const string& name, const string& method) {
          pt::ptree u;
          u.put("name", name);
          u.put("method", method);
          return u;
        };
        auto names = [](const StringList& list) {
          pt::ptree a;
          for (const auto& n : list)
            a.push_back({"", pt::ptree(n)});
          return a;
        };
        auto rule = [&names](const string& topic, const StringList& pub, const StringList& sub) {
          pt::ptree r, allow;
          r.put("topic", topic);
          if (!pub.empty())
            allow.add_child("pub", names(pub));
          if (!sub.empty())
            allow.add_child("sub", names(sub));
          r.add_child("allow", allow);
          return r;
        };

        pt::ptree root;
        if (auto file = GetOption<string>(m_options, MqttBrokerSecurity))
        {
          ifstream in(*file);
          if (!in)
          {
            string msg("MQTT Broker: Cannot open MqttBrokerSecurity file: " + *file);
            LOG(fatal) << msg;
            throw FatalException(msg);
          }
          istringstream json(removeJsonComments(in));
          pt::read_json(json, root);
          LOG(info) << "MQTT Broker: Loaded security configuration from " << *file;
        }
        else
        {
          string name;
          pt::ptree authentication;
          if (auto username = GetOption<string>(m_options, MqttUserName))
          {
            auto password = GetOption<string>(m_options, MqttPassword);
            if (!password)
            {
              string msg("MQTT Broker: MqttPassword is required with MqttUserName");
              LOG(fatal) << msg;
              throw FatalException(msg);
            }
            name = *username;
            auto u = user(name, "plain_password");
            u.put("password", *password);
            authentication.push_back({"", u});
          }
          else
          {
            LOG(warning) << "MQTT Broker: No MqttUserName or MqttBrokerSecurity given, clients "
                            "can connect anonymously";
            name = "anonymous";
            authentication.push_back({"", user(name, "anonymous")});
          }

          pt::ptree authorization;
          authorization.push_back({"", rule("#", {name}, {name})});
          root.add_child("authentication", authentication);
          root.add_child("authorization", authorization);
        }

        // Add the internal ingest user, it can only subscribe to the ingest topics
        auto ingest = user(m_ingestUser, "plain_password");
        ingest.put("password", m_ingestPassword);
        if (!root.get_child_optional("authentication"))
          root.add_child("authentication", pt::ptree());
        root.get_child("authentication").push_back({"", ingest});

        if (!root.get_child_optional("authorization"))
          root.add_child("authorization", pt::ptree());
        auto& authorization = root.get_child("authorization");
        if (auto topics = GetOption<StringList>(m_options, Topics))
        {
          for (const auto& topic : *topics)
            authorization.push_back({"", rule(topic, {}, {m_ingestUser})});
        }

        stringstream json;
        pt::write_json(json, root);
        am::security security;
        security.load_json(json);
        return security;
      }

    protected:
      asio::io_context& m_ioContext;

      // The acceptors, the broker, and all of its connections run on this strand. The async_mqtt
      // broker is not safe with a strand for each connection: it uses retained messages and adds
      // sessions without holding its locks.
      asio::strand<asio::io_context::executor_type> m_strand;
      ConfigOptions m_options;

      // Declared before m_broker so the broker (and the endpoints it owns, which hold a reference
      // to this context) is destroyed before the context.
      std::optional<asio::ssl::context> m_tlsContext;
      am::broker<epv_type> m_broker;
      std::atomic<bool> m_running {false};

      std::optional<asio::ip::tcp::acceptor> m_externalAcceptor;
      std::optional<asio::ip::tcp::acceptor> m_internalAcceptor;
      std::list<Connection> m_connections;

      uint16_t m_port {0};
      uint16_t m_internalPort {0};

      std::string m_ingestUser;
      std::string m_ingestPassword;
    };

    /// @brief The address to listen on: MqttHost as an IP address, or else the address the host
    ///        name resolves to. IPv4 is preferred, on Windows localhost often resolves to ::1
    ///        first and clients connecting to 127.0.0.1 would then be refused.
    static std::optional<asio::ip::address> resolveBindAddress(const string& host)
    {
      boost::system::error_code ec;
      auto address = asio::ip::make_address(host, ec);
      if (!ec)
        return address;

      asio::io_context io;
      asio::ip::tcp::resolver resolver(io);
      auto results = resolver.resolve(host, "", ec);
      if (ec || results.empty())
      {
        LOG(error) << "MQTT Broker: Cannot resolve bind address '" << host
                   << "': " << (ec ? ec.message() : "no addresses"s);
        return std::nullopt;
      }

      std::optional<asio::ip::address> result;
      for (const auto& entry : results)
      {
        auto a = entry.endpoint().address();
        if (a.is_v4())
          return a;
        if (!result)
          result = a;
      }
      return result;
    }

    MqttBrokerAdapter::MqttBrokerAdapter(boost::asio::io_context& io,
                                         pipeline::PipelineContextPtr pipelineContext,
                                         const ConfigOptions& options,
                                         const boost::property_tree::ptree& block)
      : Adapter("MQTT Broker", io, options),
        m_ioContext(io),
        m_pipeline(pipelineContext, Source::m_strand)
    {
      using namespace configuration;

      GetOptions(block, m_options, options);

      // Listener, transport, and credentials must come from the adapter block, the top level
      // values of these options configure the MQTT sinks.
      for (auto o : {MqttHost, MqttPort, MqttTls, MqttWs, MqttUserName, MqttPassword,
                     MqttBrokerSecurity, MqttClientId})
        m_options.erase(o);

      AddOptions(block, m_options,
                 {{UUID, string()},
                  {Manufacturer, string()},
                  {AdapterIdentity, string()},
                  {Station, string()},
                  {Url, string()},
                  {Topics, StringList()},
                  {TlsCertificateChain, string()},
                  {TlsPrivateKey, string()},
                  {TlsCertificatePassword, string()},
                  {TlsDHKey, string()},
                  {TlsClientCAs, string()},
                  {MqttUserName, string()},
                  {MqttPassword, string()},
                  {MqttBrokerSecurity, string()},
                  {MqttHost, string()},
                  {MqttPort, int()}});

      AddDefaultedOptions(block, m_options,
                          {{MqttTls, false},
                           {MqttWs, false},
                           {TlsVerifyClientCertificate, false},
                           {AutoAvailable, false},
                           {RealTime, false},
                           {RelativeTime, false}});
      MqttAdapter::loadTopics(block, m_options);

      bool tls = IsOptionSet(m_options, MqttTls);
      m_host = GetOption<string>(m_options, MqttHost)
                   .value_or(GetOption<string>(m_options, Host).value_or("0.0.0.0"));
      m_port = GetOption<int>(m_options, MqttPort)
                   .value_or(GetOption<int>(m_options, Port).value_or(tls ? 8883 : 1883));

      stringstream url;
      url << (tls ? "mqtts://" : "mqtt://") << m_host << ':' << m_port << '/';
      m_name = url.str();

      if (auto ident = GetOption<string>(m_options, AdapterIdentity))
      {
        m_identity = *ident;
      }
      else
      {
        stringstream identity;
        identity << m_name;
        if (auto topics = GetOption<StringList>(m_options, Topics))
        {
          for (const auto& s : *topics)
            identity << s;
        }

        m_identity = CreateIdentityHash(identity.str());
        m_options[AdapterIdentity] = m_identity;
      }

      m_broker = make_shared<MqttBroker>(m_ioContext, m_options);

      m_handler = m_pipeline.makeHandler();
      m_pipeline.m_handler = m_handler.get();
      m_pipeline.build(m_options);
    }

    MqttBrokerAdapter::~MqttBrokerAdapter()
    {
      if (m_client)
        m_client->stop();
      if (m_broker)
        m_broker->stop();
    }

    void MqttBrokerAdapter::registerFactory(SourceFactory& factory)
    {
      factory.registerFactory(
          "mqtt_broker",
          [](const std::string& name, boost::asio::io_context& io,
             pipeline::PipelineContextPtr context, const ConfigOptions& options,
             const boost::property_tree::ptree& block) -> source::SourcePtr {
            return std::make_shared<MqttBrokerAdapter>(io, context, options, block);
          });
    }

    unsigned int MqttBrokerAdapter::getPort() const
    {
      if (m_broker && m_broker->getPort() != 0)
        return m_broker->getPort();
      return m_port;
    }

    bool MqttBrokerAdapter::start()
    {
      using namespace configuration;

      m_pipeline.start();

      if (!m_broker)
        m_broker = make_shared<MqttBroker>(m_ioContext, m_options);

      auto address = resolveBindAddress(m_host);
      if (!address)
        return false;

      try
      {
        m_broker->start(*address, static_cast<uint16_t>(m_port));
      }
      catch (std::exception& e)
      {
        LOG(error) << "MQTT Broker: Cannot start broker on " << m_host << ':' << m_port << ": "
                   << e.what();
        return false;
      }

      // The ingest subscriber connects to the broker on the loopback listener
      ConfigOptions clientOptions {{MqttHost, "127.0.0.1"s},
                                   {MqttPort, int(m_broker->getInternalPort())},
                                   {MqttUserName, m_broker->getIngestUser()},
                                   {MqttPassword, m_broker->getIngestPassword()},
                                   {MqttClientId, m_broker->getIngestUser()},
                                   {MqttConnectInterval, Seconds(1)}};

      auto clientHandler = make_unique<ClientHandler>();
      clientHandler->m_connecting = [this](shared_ptr<MqttClient> client) {
        m_handler->m_connecting(m_identity);
      };
      clientHandler->m_connected = [this](shared_ptr<MqttClient> client) {
        client->connectComplete();
        m_handler->m_connected(m_identity);
        subscribeToTopics();
      };
      clientHandler->m_disconnected = [this](shared_ptr<MqttClient> client) {
        m_handler->m_disconnected(m_identity);
      };
      clientHandler->m_receive = [this](shared_ptr<MqttClient> client, const std::string& topic,
                                        const std::string& payload) {
        m_handler->m_processMessage(topic, payload, m_identity);
      };

      m_client = make_shared<MqttTcpClient>(m_ioContext, clientOptions, std::move(clientHandler));
      return m_client->start();
    }

    void MqttBrokerAdapter::stop()
    {
      if (m_client)
        m_client->stop();
      if (m_broker)
      {
        m_broker->stop();
        // Sessions and retained messages can have expiry timers that only end with the broker
        m_broker.reset();
      }
      m_pipeline.clear();
    }

    void MqttBrokerAdapter::subscribeToTopics()
    {
      if (auto topics = GetOption<StringList>(m_options, configuration::Topics))
      {
        for (const auto& topic : *topics)
          m_client->subscribe(topic);
      }
    }
  }  // namespace source::adapter::mqtt_adapter
}  // namespace mtconnect
