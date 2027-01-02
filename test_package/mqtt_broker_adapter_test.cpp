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

// Ensure that gtest is the first header otherwise Windows raises an error
#include <gtest/gtest.h>
// Keep this comment to keep gtest.h above. (clang-format off/on is not working here!)

#include <filesystem>
#include <fstream>
#include <list>
#include <map>
#include <memory>
#include <string>

#include "agent_test_helper.hpp"
#include "mqtt_test_client.hpp"
#include "mtconnect/configuration/config_options.hpp"
#include "mtconnect/source/adapter/mqtt/mqtt_broker_adapter.hpp"

using namespace std;
using namespace mtconnect;
using namespace mtconnect::configuration;
using namespace mtconnect::source::adapter::mqtt_adapter;
using namespace mtconnect::test_mqtt;

using namespace std::literals;

namespace am = async_mqtt;

const string ServerCertFile(TEST_RESOURCE_DIR "/user.crt");
const string ServerKeyFile(TEST_RESOURCE_DIR "/user.key");
const string ServerCAFile(TEST_RESOURCE_DIR "/rootca.crt");
const string ClientCAFile(TEST_RESOURCE_DIR "/clientca.crt");
const string ClientCertFile(TEST_RESOURCE_DIR "/client.crt");
const string ClientKeyFile(TEST_RESOURCE_DIR "/client.key");

// main
int main(int argc, char* argv[])
{
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

class MqttBrokerAdapterTest : public testing::Test
{
protected:
  void SetUp() override
  {
    m_agentTestHelper = make_unique<AgentTestHelper>();
    m_agentTestHelper->createAgent("/samples/test_config.xml", 8, 4, "2.0", 25);
  }

  void TearDown() override
  {
    m_clients.clear();
    m_agentTestHelper->getAgent()->stop();
    m_agentTestHelper->m_ioContext.run_for(100ms);
    m_adapter.reset();
    m_agentTestHelper.reset();
  }

  void startBroker(const map<string, string>& settings)
  {
    boost::property_tree::ptree block;
    block.put(MqttPort, "0");
    block.put(MqttHost, "127.0.0.1");
    block.put(Topics, "LinuxCNC/#");
    for (const auto& [k, v] : settings)
      block.put(k, v);

    ConfigOptions options {{Device, "LinuxCNC"s}};
    m_adapter = make_shared<MqttBrokerAdapter>(m_agentTestHelper->m_ioContext.get(),
                                               m_agentTestHelper->m_context, options, block);
    m_agentTestHelper->getAgent()->addSource(m_adapter, false);
    m_agentTestHelper->getAgent()->start();

    ASSERT_TRUE(waitFor(5s, [this]() { return m_adapter->isIngesting(); }));
    ASSERT_NE(0, m_adapter->getPort());
  }

  optional<am::connect_return_code> connect(shared_ptr<TestMqttClientBase> client,
                                            const optional<string>& user = nullopt,
                                            const optional<string>& password = nullopt)
  {
    client->m_clientId = "test_"s + to_string(m_clients.size());
    client->startConnect(user, password);
    waitFor(5s, [&]() { return client->m_connackCode.has_value() || client->m_closed; });
    m_clients.push_back(client);
    return client->m_connackCode;
  }

  void publish(const shared_ptr<TestMqttClientBase>& client, const string& topic,
               const string& payload)
  {
    client->publish(topic, payload, am::qos::at_least_once);
  }

  shared_ptr<TcpClient> tcp()
  {
    return make_shared<TcpClient>(ioc(), "127.0.0.1", m_adapter->getPort());
  }
  shared_ptr<TlsClient> tls()
  {
    return make_shared<TlsClient>(ioc(), "127.0.0.1", m_adapter->getPort());
  }
  shared_ptr<WsClient> ws()
  {
    return make_shared<WsClient>(ioc(), "127.0.0.1", m_adapter->getPort(), "/");
  }
  shared_ptr<WssClient> wss()
  {
    return make_shared<WssClient>(ioc(), "127.0.0.1", m_adapter->getPort(), "/");
  }

  observation::ObservationPtr latest(const string& id)
  {
    return m_agentTestHelper->getAgent()->getCircularBuffer().getLatest().getObservation(id);
  }

  bool waitForValue(const string& id, const string& value)
  {
    return waitFor(5s, [&]() {
      auto obs = latest(id);
      return obs && obs->getValue<string>() == value;
    });
  }

  template <typename Rep, typename Period>
  bool waitFor(const chrono::duration<Rep, Period>& time, function<bool()> pred)
  {
    auto end = chrono::steady_clock::now() + time;
    while (!pred() && chrono::steady_clock::now() < end)
      m_agentTestHelper->m_ioContext.run_for(50ms);
    return pred();
  }

  /// @brief Create a client that does not use the agent's context
  template <typename Client>
  shared_ptr<Client> device()
  {
    return make_shared<Client>(m_deviceContext, "127.0.0.1", m_adapter->getPort());
  }

  bool connectDevice(const shared_ptr<TestMqttClientBase>& client)
  {
    client->startConnect(nullopt, nullopt);
    return waitFor(5s, [&]() {
      m_deviceContext.restart();
      m_deviceContext.run_for(10ms);
      return client->m_connackCode == am::connect_return_code::accepted;
    });
  }

  /// @brief Open a socket to the broker and send some bytes
  boost::asio::ip::tcp::socket openSocket(const string& data = "")
  {
    using boost::asio::ip::tcp;
    tcp::socket socket(m_deviceContext);
    socket.connect(tcp::endpoint(boost::asio::ip::address_v4::loopback(), m_adapter->getPort()));
    boost::asio::write(socket, boost::asio::buffer(data));
    return socket;
  }

  /// @brief Stop the sources and sinks as the agent does before reloading its configuration
  /// @return `true` if there is no work left on the agent's context
  bool stopAndDrain()
  {
    auto agent = m_agentTestHelper->getAgent();
    for (auto source : agent->getSources())
      source->stop();
    for (auto sink : agent->getSinks())
      sink->stop();

    auto& context = m_agentTestHelper->m_ioContext;
    context.removeGuard();
    context.run_for(8s);
    bool drained = context.get().stopped();
    context.restart();
    return drained;
  }

  boost::asio::io_context& ioc() { return m_agentTestHelper->m_ioContext.get(); }

  boost::asio::io_context m_deviceContext;
  std::unique_ptr<AgentTestHelper> m_agentTestHelper;
  std::shared_ptr<MqttBrokerAdapter> m_adapter;
  std::list<std::shared_ptr<TestMqttClientBase>> m_clients;
};

TEST_F(MqttBrokerAdapterTest, should_ingest_published_observations)
{
  startBroker({});

  auto client = tcp();
  ASSERT_EQ(am::connect_return_code::accepted, connect(client));

  publish(client, "LinuxCNC/line", "204");
  ASSERT_TRUE(waitForValue("p3", "204"));
}

// MqttHost may be a host name; localhost must accept clients connecting to 127.0.0.1.
TEST_F(MqttBrokerAdapterTest, should_bind_to_a_host_name)
{
  startBroker({{MqttHost, "localhost"}});

  auto client = tcp();
  ASSERT_EQ(am::connect_return_code::accepted, connect(client));

  publish(client, "LinuxCNC/line", "205");
  ASSERT_TRUE(waitForValue("p3", "205"));
}

TEST_F(MqttBrokerAdapterTest, should_only_ingest_matching_topics)
{
  startBroker({{Topics, "LinuxCNC/program"}});

  auto client = tcp();
  ASSERT_EQ(am::connect_return_code::accepted, connect(client));

  publish(client, "LinuxCNC/line", "204");
  publish(client, "LinuxCNC/program", "main.ngc");
  ASSERT_TRUE(waitForValue("p4", "main.ngc"));

  auto line = latest("p3");
  ASSERT_TRUE(line);
  ASSERT_TRUE(line->isUnavailable());
}

TEST_F(MqttBrokerAdapterTest, should_mirror_publications_to_subscribers)
{
  startBroker({});

  auto subscriber = tcp();
  ASSERT_EQ(am::connect_return_code::accepted, connect(subscriber));
  subscriber->subscribe("LinuxCNC/#");
  ASSERT_TRUE(waitFor(5s, [&]() { return subscriber->m_subscribed; }));

  auto publisher = tcp();
  ASSERT_EQ(am::connect_return_code::accepted, connect(publisher));
  publish(publisher, "LinuxCNC/line", "100");

  ASSERT_TRUE(waitFor(5s, [&]() { return !subscriber->m_messages.empty(); }));
  ASSERT_TRUE(subscriber->received("LinuxCNC/line", "100"));
  ASSERT_TRUE(waitForValue("p3", "100"));
}

TEST_F(MqttBrokerAdapterTest, should_require_user_name_and_password)
{
  startBroker({{MqttUserName, "device"}, {MqttPassword, "secret"}});

  auto anonymous = tcp();
  auto rc = connect(anonymous);
  ASSERT_NE(am::connect_return_code::accepted, rc.value_or(am::connect_return_code::accepted));

  auto wrong = tcp();
  rc = connect(wrong, "device"s, "wrong"s);
  ASSERT_NE(am::connect_return_code::accepted, rc.value_or(am::connect_return_code::accepted));

  auto client = tcp();
  ASSERT_EQ(am::connect_return_code::accepted, connect(client, "device"s, "secret"s));

  publish(client, "LinuxCNC/line", "301");
  ASSERT_TRUE(waitForValue("p3", "301"));
}

TEST_F(MqttBrokerAdapterTest, should_load_users_and_acls_from_security_file)
{
  auto file = filesystem::temp_directory_path() / "mqtt_broker_security_test.json";
  {
    ofstream out(file);
    out << R"({
  # Comments are allowed
  "authentication": [
    { "name": "writer", "method": "plain_password", "password": "w" },
    { "name": "reader", "method": "plain_password", "password": "r" }
  ],
  "authorization": [
    { "topic": "#", "allow": { "pub": ["writer"], "sub": ["writer", "reader"] } }
  ]
})";
  }

  startBroker({{MqttBrokerSecurity, file.string()}});

  auto reader = tcp();
  ASSERT_EQ(am::connect_return_code::accepted, connect(reader, "reader"s, "r"s));
  publish(reader, "LinuxCNC/line", "1");

  auto writer = tcp();
  ASSERT_EQ(am::connect_return_code::accepted, connect(writer, "writer"s, "w"s));
  publish(writer, "LinuxCNC/program", "writer.ngc");

  ASSERT_TRUE(waitForValue("p4", "writer.ngc"));
  ASSERT_TRUE(latest("p3")->isUnavailable());

  filesystem::remove(file);
}

TEST_F(MqttBrokerAdapterTest, should_accept_tls_connections)
{
  startBroker({{MqttTls, "true"},
               {TlsCertificateChain, ServerCertFile},
               {TlsPrivateKey, ServerKeyFile},
               {MqttUserName, "device"},
               {MqttPassword, "secret"}});

  auto client = tls();
  client->sslContext().load_verify_file(ServerCAFile);
  client->sslContext().set_verify_mode(boost::asio::ssl::verify_peer);
  ASSERT_EQ(am::connect_return_code::accepted, connect(client, "device"s, "secret"s));

  publish(client, "LinuxCNC/line", "42");
  ASSERT_TRUE(waitForValue("p3", "42"));
}

TEST_F(MqttBrokerAdapterTest, should_require_client_certificate_when_verifying)
{
  startBroker({{MqttTls, "true"},
               {TlsCertificateChain, ServerCertFile},
               {TlsPrivateKey, ServerKeyFile},
               {TlsVerifyClientCertificate, "true"},
               {TlsClientCAs, ClientCAFile}});

  auto noCert = tls();
  noCert->sslContext().load_verify_file(ServerCAFile);
  ASSERT_FALSE(connect(noCert));

  auto client = tls();
  client->sslContext().load_verify_file(ServerCAFile);
  client->sslContext().use_certificate_chain_file(ClientCertFile);
  client->sslContext().use_private_key_file(ClientKeyFile, boost::asio::ssl::context::pem);
  ASSERT_EQ(am::connect_return_code::accepted, connect(client));

  publish(client, "LinuxCNC/line", "7");
  ASSERT_TRUE(waitForValue("p3", "7"));
}

TEST_F(MqttBrokerAdapterTest, should_accept_websocket_connections)
{
  startBroker({{MqttWs, "true"}});

  auto client = ws();
  ASSERT_EQ(am::connect_return_code::accepted, connect(client));

  publish(client, "LinuxCNC/line", "406");
  ASSERT_TRUE(waitForValue("p3", "406"));
}

TEST_F(MqttBrokerAdapterTest, should_mirror_websocket_publications_to_subscribers)
{
  startBroker({{MqttWs, "true"}});

  auto subscriber = ws();
  ASSERT_EQ(am::connect_return_code::accepted, connect(subscriber));
  subscriber->subscribe("LinuxCNC/#");
  ASSERT_TRUE(waitFor(5s, [&]() { return subscriber->m_subscribed; }));

  auto publisher = ws();
  ASSERT_EQ(am::connect_return_code::accepted, connect(publisher));
  publish(publisher, "LinuxCNC/line", "408");

  ASSERT_TRUE(waitFor(5s, [&]() { return !subscriber->m_messages.empty(); }));
  ASSERT_TRUE(subscriber->received("LinuxCNC/line", "408"));
  ASSERT_TRUE(waitForValue("p3", "408"));
}

TEST_F(MqttBrokerAdapterTest, should_accept_websocket_tls_connections)
{
  startBroker({{MqttWs, "true"},
               {MqttTls, "true"},
               {TlsCertificateChain, ServerCertFile},
               {TlsPrivateKey, ServerKeyFile},
               {MqttUserName, "device"},
               {MqttPassword, "secret"}});

  auto client = wss();
  client->sslContext().load_verify_file(ServerCAFile);
  client->sslContext().set_verify_mode(boost::asio::ssl::verify_peer);
  ASSERT_EQ(am::connect_return_code::accepted, connect(client, "device"s, "secret"s));

  publish(client, "LinuxCNC/line", "407");
  ASSERT_TRUE(waitForValue("p3", "407"));
}

// A reload of the configuration waits for all the work on the agent's context to finish, so the
// adapter must not leave any timers running and must disconnect the devices when it stops.
TEST_F(MqttBrokerAdapterTest, should_not_hold_context_after_stop)
{
  startBroker({});

  ASSERT_TRUE(stopAndDrain());
}

TEST_F(MqttBrokerAdapterTest, should_disconnect_devices_when_stopped)
{
  startBroker({});
  auto client = device<TcpClient>();
  ASSERT_TRUE(connectDevice(client));

  ASSERT_TRUE(stopAndDrain());
}

TEST_F(MqttBrokerAdapterTest, should_disconnect_tls_devices_when_stopped)
{
  startBroker(
      {{MqttTls, "true"}, {TlsCertificateChain, ServerCertFile}, {TlsPrivateKey, ServerKeyFile}});
  auto client = device<TlsClient>();
  ASSERT_TRUE(connectDevice(client));

  ASSERT_TRUE(stopAndDrain());
}

TEST_F(MqttBrokerAdapterTest, should_disconnect_websocket_devices_when_stopped)
{
  startBroker({{MqttWs, "true"}});
  auto client = device<WsClient>();
  ASSERT_TRUE(connectDevice(client));

  ASSERT_TRUE(stopAndDrain());
}

TEST_F(MqttBrokerAdapterTest, should_disconnect_websocket_tls_devices_when_stopped)
{
  startBroker({{MqttWs, "true"},
               {MqttTls, "true"},
               {TlsCertificateChain, ServerCertFile},
               {TlsPrivateKey, ServerKeyFile}});
  auto client = device<WssClient>();
  ASSERT_TRUE(connectDevice(client));

  ASSERT_TRUE(stopAndDrain());
}

TEST_F(MqttBrokerAdapterTest, should_disconnect_unfinished_handshakes_when_stopped)
{
  startBroker(
      {{MqttTls, "true"}, {TlsCertificateChain, ServerCertFile}, {TlsPrivateKey, ServerKeyFile}});
  auto socket = openSocket();
  m_agentTestHelper->m_ioContext.run_for(200ms);

  ASSERT_TRUE(stopAndDrain());
}

// An MQTT 5 device can ask the broker to keep its session after it disconnects
TEST_F(MqttBrokerAdapterTest, should_not_wait_for_sessions_to_expire_when_stopped)
{
  startBroker({});
  // CONNECT, version 5, keep alive 60s, session expiry interval 3600s, client id "v5"
  auto socket =
      openSocket("\x10\x14\x00\x04MQTT\x05\x00\x00\x3c\x05\x11\x00\x00\x0e\x10\x00\x02v5"s);
  ASSERT_TRUE(waitFor(5s, [&]() { return socket.available() > 0; }));
  char connack[4] {};
  boost::asio::read(socket, boost::asio::buffer(connack));
  ASSERT_EQ(0x20, connack[0]);
  ASSERT_EQ(0, connack[3]) << "the connection was refused";

  ASSERT_TRUE(stopAndDrain());
}
