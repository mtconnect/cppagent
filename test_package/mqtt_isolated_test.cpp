
// Copyright 2009-2026, AMT – The Association For Manufacturing Technology (“AMT”)
// All rights reserved.

//   Licensed under the Apache License, Version 2.0 (the "License");
//   you may not use this file except in compliance with the License.
//   You may obtain a copy of the License at

//      http://www.apache.org/licenses/LICENSE-2.0

//   Unless required by applicable law or agreed to in writing, software
//   distributed under the License is distributed on an "AS IS" BASIS,
//   WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
//   See the License for the specific language governing permissions and
//   limitations under the License.

// Ensure that gtest is the first header otherwise Windows raises an error
#include <gtest/gtest.h>
// Keep this comment to keep gtest.h above. (clang-format off/on is not working here!)

#include <array>
#include <atomic>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "agent_test_helper.hpp"
#include "mqtt_test_client.hpp"
#include "mtconnect/buffer/checkpoint.hpp"
#include "mtconnect/device_model/data_item/data_item.hpp"
#include "mtconnect/entity/json_parser.hpp"
#include "mtconnect/mqtt/mqtt_authorization.hpp"
#include "mtconnect/mqtt/mqtt_client_impl.hpp"
#include "mtconnect/mqtt/mqtt_server_impl.hpp"
#include "mtconnect/printer//json_printer.hpp"
#include "mtconnect/sink/mqtt_sink/mqtt_service.hpp"

using namespace std;
using namespace mtconnect;
using namespace mtconnect::configuration;
using namespace mtconnect::device_model::data_item;
using namespace mtconnect::sink::mqtt_sink;
using namespace mtconnect::sink::rest_sink;
using namespace mtconnect::mqtt_client;
using namespace mtconnect::test_mqtt;

namespace am = async_mqtt;

using json = nlohmann::json;

const string MqttClientCACert(TEST_RESOURCE_DIR "/rootca.crt");
const string MqttClientCert(TEST_RESOURCE_DIR "/client.crt");
const string MqttClientKey {TEST_RESOURCE_DIR "/client.key"};

const string ServerCertFile(TEST_RESOURCE_DIR "/user.crt");
const string ServerKeyFile {TEST_RESOURCE_DIR "/user.key"};
const string ServerDhFile {TEST_RESOURCE_DIR "/dh2048.pem"};
const string ClientCA(TEST_RESOURCE_DIR "/clientca.crt");

// main
int main(int argc, char* argv[])
{
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

// A TCP transport that reports a write as complete some time after the data has been sent, so the
// broker's reply is handled first. Windows can report completions in this order.
struct LateWriteSocket : boost::asio::basic_stream_socket<boost::asio::ip::tcp>
{
  using base = boost::asio::basic_stream_socket<boost::asio::ip::tcp>;
  using base::base;
};

namespace async_mqtt {
  template <>
  struct layer_customize<LateWriteSocket>
  {
    template <typename Buffers, typename Token>
    static auto async_write(LateWriteSocket& socket, const Buffers& buffers, Token&& token)
    {
      auto timer = std::make_shared<boost::asio::steady_timer>(socket.get_executor());
      return boost::asio::async_compose<Token, void(boost::system::error_code, std::size_t)>(
          [&socket, buffers, timer, size = std::size_t(0), started = false, sent = false](
              auto& self, boost::system::error_code ec = {}, std::size_t length = 0) mutable {
            if (!started)
            {
              started = true;
              boost::asio::async_write(static_cast<LateWriteSocket::base&>(socket), buffers,
                                       std::move(self));
            }
            else if (!sent && !ec)
            {
              sent = true;
              size = length;
              auto& delay = *timer;
              delay.expires_after(20ms);
              delay.async_wait(std::move(self));
            }
            else
            {
              self.complete(ec, size);
            }
          },
          token, socket);
    }
  };
}  // namespace async_mqtt

class LateWriteClient;

namespace mtconnect::mqtt_client {
  template <>
  struct MqttClientTransport<LateWriteClient> : MqttClientType<LateWriteSocket>
  {};
}  // namespace mtconnect::mqtt_client

class LateWriteClient : public MqttClientImpl<LateWriteClient>
{
public:
  using base = MqttClientImpl<LateWriteClient>;
  using base::base;
  using base::client_t;

  std::shared_ptr<client_t> makeClient(const boost::asio::any_io_executor& executor)
  {
    return std::make_shared<client_t>(executor);
  }

  template <typename Handler>
  void asyncHandshake(Handler&& handler)
  {
    using boost::asio::ip::tcp;
    LateWriteSocket::base& socket = m_client->next_layer();
    socket.async_connect(
        tcp::endpoint(boost::asio::ip::address_v4::loopback(), uint16_t(m_port)),
        [client = m_client,
         handler = std::forward<Handler>(handler)](boost::system::error_code ec) mutable {
          if (!ec)
            client->get_endpoint().underlying_accepted();
          handler(ec);
        });
  }
};

TEST(MqttAuthorizationTest, constructs_permissions_without_dynamic_allocation)
{
  ConfigOptions options {{MqttClientId, "authorization-test"s}};
  const MqttAuthorization authorization(options);

  EXPECT_TRUE(authorization.getPermissionsForClient("topic/a").hasAuthorization());
  const std::list<std::string> topics {"topic/a", "topic/b"};
  EXPECT_EQ(2u, authorization.getPermissionsForClient(topics).size());
}

class MqttIsolatedUnitTest : public testing::Test
{
protected:
  void SetUp() override
  {
    m_agentTestHelper = make_unique<AgentTestHelper>();
    m_jsonPrinter = std::make_unique<printer::JsonPrinter>(2, true);
  }

  void TearDown() override
  {
    try
    {
      if (m_client)
      {
        m_client->stop();
        while (m_agentTestHelper->m_ioContext.run_one_for(100ms))
          ;
        m_client.reset();
      }

      if (m_server)
      {
        m_server->stop();
        m_agentTestHelper->m_ioContext.run_for(1000ms);
        m_server.reset();
      }

      m_agentTestHelper.reset();
      m_jsonPrinter.reset();
    }

    catch (...)
    {
      cerr << "Exception occurred in TearDown, ignoring" << endl;
    }
  }

  void createServer(const ConfigOptions& options)
  {
    bool withTlsOption = IsOptionSet(options, configuration::MqttTls);

    if (withTlsOption)
    {
      m_server = make_shared<mtconnect::mqtt_server::MqttTlsServer>(m_agentTestHelper->m_ioContext,
                                                                    options);
    }
    else
    {
      m_server = make_shared<mtconnect::mqtt_server::MqttTcpServer>(m_agentTestHelper->m_ioContext,
                                                                    options);
    }
  }

  template <typename Rep, typename Period, typename Predicate>
  bool waitFor(const chrono::duration<Rep, Period>& time, Predicate&& pred)
  {
    boost::asio::steady_timer timer(m_agentTestHelper->m_ioContext);
    timer.expires_after(time);
    bool timeout = false;
    timer.async_wait([&timeout](boost::system::error_code ec) {
      if (!ec)
      {
        timeout = true;
      }
    });

    while (!timeout && !pred())
    {
      m_agentTestHelper->m_ioContext.run_for(500ms);
    }
    timer.cancel();

    return pred();
  }

  void startServer()
  {
    if (m_server)
    {
      bool start = m_server->start();
      if (start)
      {
        m_port = m_server->getPort();
        m_agentTestHelper->m_ioContext.run_for(500ms);
      }
    }
  }

  void createClient(const ConfigOptions& options, unique_ptr<ClientHandler>&& handler,
                    const std::optional<std::string> willTopic = std::nullopt,
                    const std::optional<std::string> willPayload = std::nullopt)
  {
    bool withTlsOption = IsOptionSet(options, configuration::MqttTls);

    ConfigOptions opts(options);

    MergeOptions(opts, {{MqttPort, m_port}});

    if (withTlsOption)
    {
      m_client = make_shared<mtconnect::mqtt_client::MqttTlsClient>(
          m_agentTestHelper->m_ioContext, opts, std::move(handler), willTopic, willPayload);
    }
    else
    {
      m_client = make_shared<mtconnect::mqtt_client::MqttTcpClient>(
          m_agentTestHelper->m_ioContext, opts, std::move(handler), willTopic, willPayload);
    }
  }

  bool startClient()
  {
    bool started = m_client && m_client->start();
    if (started)
    {
      return waitFor(5s, [this]() { return m_client->isConnected(); });
    }
    return started;
  }

  std::unique_ptr<printer::JsonPrinter> m_jsonPrinter;
  std::shared_ptr<mtconnect::mqtt_server::MqttServer> m_server;
  std::shared_ptr<MqttClient> m_client;
  std::shared_ptr<MqttService> m_service;
  std::unique_ptr<AgentTestHelper> m_agentTestHelper;
  uint16_t m_port {0};
};

TEST_F(MqttIsolatedUnitTest, mqtt_client_should_connect_to_broker)
{
  ConfigOptions options {
      {ServerIp, "127.0.0.1"s},       {MqttPort, 0},    {MqttTls, false}, {AutoAvailable, false},
      {MqttCaCert, MqttClientCACert}, {RealTime, false}};

  createServer(options);

  startServer();

  ASSERT_NE(0, m_port);

  auto handler = make_unique<ClientHandler>();

  createClient(options, std::move(handler));

  ASSERT_TRUE(startClient());

  ASSERT_TRUE(m_client->isConnected());
}

TEST_F(MqttIsolatedUnitTest, mqtt_tcp_client_should_receive_loopback_publication)
{
  ConfigOptions options {{ServerIp, "127.0.0.1"s},
                         {MqttPort, 0},
                         {MqttTls, false},
                         {AutoAvailable, false},
                         {RealTime, false}};

  createServer(options);
  startServer();

  ASSERT_NE(0, m_port);

  auto client = make_shared<TcpClient>(m_agentTestHelper->m_ioContext, "127.0.0.1", m_port);
  client->m_clientId = "cliendId1";
  client->startConnect(std::nullopt, std::nullopt);
  ASSERT_TRUE(waitFor(5s, [&]() { return client->m_connackCode.has_value() || client->m_closed; }));
  ASSERT_EQ(am::connect_return_code::accepted, client->m_connackCode);

  client->subscribe("mqtt_tcp_client_cpp/topic1");
  ASSERT_TRUE(waitFor(5s, [&]() { return client->m_subscribed; }));

  client->publish("mqtt_tcp_client_cpp/topic1", "test1", am::qos::at_most_once);
  ASSERT_TRUE(waitFor(5s, [&]() { return !client->m_messages.empty(); }));

  EXPECT_EQ("mqtt_tcp_client_cpp/topic1", client->m_messages.front().first);
  EXPECT_EQ("test1", client->m_messages.front().second);
}

TEST_F(MqttIsolatedUnitTest, should_connect_using_tls)
{
  ConfigOptions options {{ServerIp, "127.0.0.1"s},
                         {MqttPort, 0},
                         {MqttTls, true},
                         {AutoAvailable, false},
                         {TlsCertificateChain, ServerCertFile},
                         {TlsPrivateKey, ServerKeyFile},
                         {TlsDHKey, ServerDhFile},
                         /*{TlsVerifyClientCertificate, true},
                         {TlsClientCAs, ClientCA},*/
                         {MqttCaCert, MqttClientCACert},
                         /* {MqttCert, MqttClientCert},
                          {MqttPrivateKey, MqttClientKey},*/
                         {RealTime, false}};

  createServer(options);

  startServer();

  ASSERT_NE(0, m_port);

  auto handler = make_unique<ClientHandler>();

  createClient(options, std::move(handler));

  ASSERT_TRUE(startClient());

  ASSERT_TRUE(m_client->isConnected());
}

TEST_F(MqttIsolatedUnitTest, should_connect_using_tls_ws)
{
  ConfigOptions options {{ServerIp, "127.0.0.1"s},
                         {MqttPort, 0},
                         {MqttTls, true},
                         {AutoAvailable, false},
                         {TlsCertificateChain, ServerCertFile},
                         {TlsPrivateKey, ServerKeyFile},
                         {MqttCaCert, MqttClientCACert},
                         {RealTime, false}};

  m_server =
      make_shared<mtconnect::mqtt_server::MqttTlsWSServer>(m_agentTestHelper->m_ioContext, options);

  startServer();

  ASSERT_NE(0, m_port);

  auto handler = make_unique<ClientHandler>();

  ConfigOptions opts(options);
  MergeOptions(opts, {{MqttPort, m_port}});

  m_client = make_shared<mtconnect::mqtt_client::MqttTlsWSClient>(m_agentTestHelper->m_ioContext,
                                                                  opts, std::move(handler));

  ASSERT_TRUE(startClient());

  ASSERT_TRUE(m_client->isConnected());
}

TEST_F(MqttIsolatedUnitTest, should_connect_using_tls_authentication)
{
  ConfigOptions options {{ServerIp, "127.0.0.1"s},
                         {MqttPort, 0},
                         {MqttTls, true},
                         {AutoAvailable, false},
                         {TlsCertificateChain, ServerCertFile},
                         {TlsPrivateKey, ServerKeyFile},
                         {TlsDHKey, ServerDhFile},
                         {TlsVerifyClientCertificate, true},
                         {TlsClientCAs, ClientCA},
                         {MqttCaCert, MqttClientCACert},
                         {MqttCert, MqttClientCert},
                         {MqttPrivateKey, MqttClientKey},
                         {RealTime, false}};

  createServer(options);

  startServer();

  ASSERT_NE(0, m_port);

  auto handler = make_unique<ClientHandler>();

  ConfigOptions opts(options);
  MergeOptions(opts, {{MqttPort, m_port}});

  createClient(opts, std::move(handler));

  ASSERT_TRUE(startClient());

  ASSERT_TRUE(m_client->isConnected());
}

TEST_F(MqttIsolatedUnitTest, mqtt_tcp_client_authenticates_with_credentials)
{
  ConfigOptions options {{ServerIp, "127.0.0.1"s},
                         {MqttPort, 0},
                         {MqttTls, false},
                         {MqttUserName, "MQTT-SINK"s},
                         {MqttPassword, "mtconnect"s},
                         {MqttClientId, "cliendId1"s},
                         {AutoAvailable, false},
                         {RealTime, false}};

  createServer(options);

  startServer();

  ASSERT_NE(0, m_port);

  auto client = make_shared<TcpClient>(m_agentTestHelper->m_ioContext, "127.0.0.1", m_port);
  client->m_clientId = "cliendId1";
  client->startConnect("MQTT-SINK"s, "mtconnect"s);
  ASSERT_TRUE(waitFor(5s, [&]() { return client->m_connackCode.has_value() || client->m_closed; }));
  ASSERT_EQ(am::connect_return_code::accepted, client->m_connackCode);

  // The sink-side authentication and authorization helpers gate access before publishing.
  MqttAuthentication authentication(options);
  ASSERT_TRUE(authentication.checkCredentials());
  MqttAuthorization authorization(options);
  ASSERT_TRUE(
      authorization.getPermissionsForClient("mqtt_tcp_client_cpp/topic1").hasAuthorization());

  client->subscribe("mqtt_tcp_client_cpp/topic1");
  ASSERT_TRUE(waitFor(5s, [&]() { return client->m_subscribed; }));

  client->publish("mqtt_tcp_client_cpp/topic1", "test1", am::qos::at_most_once);
  ASSERT_TRUE(waitFor(5s, [&]() { return !client->m_messages.empty(); }));

  EXPECT_EQ("mqtt_tcp_client_cpp/topic1", client->m_messages.front().first);
  EXPECT_EQ("test1", client->m_messages.front().second);
}

TEST_F(MqttIsolatedUnitTest, mqtt_client_should_publish_last_will)
{
  ConfigOptions options {
      {ServerIp, "127.0.0.1"s},       {MqttPort, 0},    {MqttTls, false}, {AutoAvailable, false},
      {MqttCaCert, MqttClientCACert}, {RealTime, false}};

  createServer(options);

  startServer();

  ASSERT_NE(0, m_port);

  // A subscriber watches the last-will topic so we can observe both an explicit publish and the
  // will the broker delivers on an ungraceful disconnect.
  auto subscriber = make_shared<TcpClient>(m_agentTestHelper->m_ioContext, "127.0.0.1", m_port);
  subscriber->m_clientId = "will-subscriber";
  subscriber->startConnect(std::nullopt, std::nullopt);
  ASSERT_TRUE(
      waitFor(5s, [&]() { return subscriber->m_connackCode.has_value() || subscriber->m_closed; }));
  ASSERT_EQ(am::connect_return_code::accepted, subscriber->m_connackCode);
  subscriber->subscribe("LastWill");
  ASSERT_TRUE(waitFor(5s, [&]() { return subscriber->m_subscribed; }));

  // The production client connects with a last will configured and publishes an initial value.
  auto handler = make_unique<ClientHandler>();
  createClient(options, std::move(handler), "LastWill", "unavailable");
  ASSERT_TRUE(startClient());
  ASSERT_TRUE(m_client->isConnected());

  m_client->publish("LastWill", "available");
  ASSERT_TRUE(waitFor(5s, [&]() { return subscriber->received("LastWill", "available"); }));

  // A client that connects with a will and then drops the connection without a DISCONNECT must
  // cause the broker to deliver its will to the subscriber.
  auto willClient = make_shared<TcpClient>(m_agentTestHelper->m_ioContext, "127.0.0.1", m_port);
  willClient->m_clientId = "will-client";
  willClient->m_willTopic = "LastWill";
  willClient->m_willPayload = "unavailable";
  willClient->startConnect(std::nullopt, std::nullopt);
  ASSERT_TRUE(
      waitFor(5s, [&]() { return willClient->m_connackCode.has_value() || willClient->m_closed; }));
  ASSERT_EQ(am::connect_return_code::accepted, willClient->m_connackCode);

  willClient->forceClose();
  ASSERT_TRUE(waitFor(5s, [&]() { return subscriber->received("LastWill", "unavailable"); }));
}

// The agent runs its io_context, and the client, on several worker threads. async_mqtt clients may
// only be used by one thread at a time. Otherwise, acknowledgements are lost, which silently ends the
// stream of publishes that waits for them. Every stream must keep completing.
TEST_F(MqttIsolatedUnitTest, publish_streams_should_not_stall_with_multiple_worker_threads)
{
  constexpr int StreamCount = 3;
  constexpr int WorkerCount = 4;

  ConfigOptions options {{ServerIp, "127.0.0.1"s}, {MqttPort, 0}, {MqttTls, false}};

  // Run the broker by itself on one thread so only the client is exercised by many threads.
  boost::asio::io_context brokerContext;
  auto brokerWork = boost::asio::make_work_guard(brokerContext);
  auto broker = make_shared<mtconnect::mqtt_server::MqttTcpServer>(brokerContext, options);
  ASSERT_TRUE(broker->start());
  std::thread brokerThread([&brokerContext]() { brokerContext.run(); });

  boost::asio::io_context workerContext;
  auto workerWork = boost::asio::make_work_guard(workerContext);

  ConfigOptions clientOptions(options);
  clientOptions[MqttPort] = int(broker->getPort());
  auto client = make_shared<MqttTcpClient>(workerContext, clientOptions,
                                           make_unique<ClientHandler>());

  std::vector<std::thread> workers;
  for (int i = 0; i < WorkerCount; i++)
    workers.emplace_back([&workerContext]() { workerContext.run(); });

  client->start();
  for (int i = 0; i < 500 && !client->isConnected(); i++)
    std::this_thread::sleep_for(10ms);
  EXPECT_TRUE(client->isConnected());

  const string payload(20000, 'x');
  std::atomic<bool> publishing {true};
  std::array<std::atomic<int>, StreamCount> completed {};
  std::function<void(int)> publishNext = [&](int stream) {
    client->asyncPublish("stream/" + to_string(stream), payload, [&, stream](std::error_code ec) {
      if (!ec)
        completed[stream]++;
      if (publishing)
        publishNext(stream);
    });
  };
  for (int i = 0; i < StreamCount; i++)
    boost::asio::post(workerContext, [&publishNext, i]() { publishNext(i); });

  std::this_thread::sleep_for(3s);
  std::array<int, StreamCount> before;
  for (int i = 0; i < StreamCount; i++)
    before[i] = completed[i];
  std::this_thread::sleep_for(1s);
  for (int i = 0; i < StreamCount; i++)
    EXPECT_GT(completed[i], before[i]) << "stream " << i << " stalled";

  publishing = false;
  std::this_thread::sleep_for(200ms);
  client->stop();

  workerWork.reset();
  workerContext.stop();
  for (auto& w : workers)
    w.join();
  client.reset();

  boost::asio::post(brokerContext, [&broker]() { broker->stop(); });
  brokerWork.reset();
  std::this_thread::sleep_for(100ms);
  brokerContext.stop();
  brokerThread.join();
}

// The acknowledgement can be handled before the completion of the write it answers, even when one
// thread runs the client. The publish must still complete.
TEST_F(MqttIsolatedUnitTest, should_complete_publish_acknowledged_before_write_completes)
{
  ConfigOptions options {{ServerIp, "127.0.0.1"s}, {MqttPort, 0}, {MqttTls, false}};
  createServer(options);
  startServer();

  ConfigOptions clientOptions(options);
  clientOptions[MqttPort] = int(m_port);
  auto client = make_shared<LateWriteClient>(m_agentTestHelper->m_ioContext, clientOptions,
                                             make_unique<ClientHandler>());
  client->start();
  // The broker and the callbacks run on this thread, the client on its own.
  ASSERT_TRUE(waitFor(5s, [&]() { return client->isConnected(); }));

  std::map<MqttClient::QOS, int> completed;
  for (auto qos : {MqttClient::QOS::at_most_once, MqttClient::QOS::at_least_once,
                   MqttClient::QOS::exactly_once})
  {
    for (int i = 0; i < 5; i++)
      ASSERT_TRUE(client->asyncPublish(
          "late/" + to_string(int(qos)), "payload",
          [&completed, qos](std::error_code ec) {
            EXPECT_FALSE(ec) << ec.message();
            completed[qos]++;
          },
          false, qos));
  }

  waitFor(5s, [&]() {
    return completed[MqttClient::QOS::at_most_once] == 5 &&
           completed[MqttClient::QOS::at_least_once] == 5 &&
           completed[MqttClient::QOS::exactly_once] == 5;
  });
  EXPECT_EQ(5, completed[MqttClient::QOS::at_most_once]);
  EXPECT_EQ(5, completed[MqttClient::QOS::at_least_once]);
  EXPECT_EQ(5, completed[MqttClient::QOS::exactly_once]);

  client->stop();
}

// When Devices.xml changes the agent stops its worker threads, rebuilds the device model, and
// restarts them without stopping the sinks. Nothing may call back into the agent during the pause.
// The connection must survive it and send what was queued when the workers are running again.
TEST_F(MqttIsolatedUnitTest, client_should_resume_after_agent_context_is_paused)
{
  ConfigOptions options {{ServerIp, "127.0.0.1"s}, {MqttPort, 0}, {MqttTls, false}};
  createServer(options);
  startServer();

  auto subscriber = make_shared<TcpClient>(m_agentTestHelper->m_ioContext, "127.0.0.1", m_port);
  subscriber->m_clientId = "pause-subscriber";
  subscriber->startConnect(std::nullopt, std::nullopt);
  ASSERT_TRUE(waitFor(5s, [&]() { return subscriber->m_connackCode.has_value(); }));
  subscriber->subscribe("paused");
  ASSERT_TRUE(waitFor(5s, [&]() { return subscriber->m_subscribed; }));

  // The broker runs on the helper's context, the client on its own agent context.
  boost::asio::io_context agentContext;
  auto work = boost::asio::make_work_guard(agentContext);
  std::thread worker([&]() { agentContext.run(); });

  ConfigOptions clientOptions(options);
  clientOptions[MqttPort] = int(m_port);
  auto client = make_shared<MqttTcpClient>(agentContext, clientOptions,
                                           make_unique<ClientHandler>());
  client->start();
  EXPECT_TRUE(waitFor(5s, [&]() { return client->isConnected(); }));

  // Pause the agent, as AsyncContext::pause() does.
  agentContext.stop();
  worker.join();

  std::atomic<int> callbacks {0};
  client->asyncPublish("paused", "still connected", [&](std::error_code ec) {
    EXPECT_FALSE(ec);
    callbacks++;
  });
  EXPECT_FALSE(waitFor(1s, [&]() { return subscriber->received("paused", "still connected"); }));
  EXPECT_EQ(0, callbacks);

  // Resume the agent.
  agentContext.restart();
  worker = std::thread([&]() { agentContext.run(); });
  EXPECT_TRUE(waitFor(3s, [&]() { return callbacks == 1; }));
  EXPECT_TRUE(waitFor(3s, [&]() { return subscriber->received("paused", "still connected"); }));

  client->stop();
  work.reset();
  agentContext.stop();
  worker.join();
}

// On an agent.cfg change the agent stops every sink and then waits, without a limit, for its
// io_context to run out of work. A client with publishes in flight must not hold that up.
TEST_F(MqttIsolatedUnitTest, stopping_client_should_release_agent_context)
{
  ConfigOptions options {{ServerIp, "127.0.0.1"s}, {MqttPort, 0}, {MqttTls, false}};
  createServer(options);
  startServer();

  boost::asio::io_context agentContext;
  auto work = boost::asio::make_work_guard(agentContext);
  std::atomic<bool> finished {false};
  std::thread worker([&]() {
    agentContext.run();
    finished = true;
  });

  ConfigOptions clientOptions(options);
  clientOptions[MqttPort] = int(m_port);
  auto client = make_shared<MqttTcpClient>(agentContext, clientOptions,
                                           make_unique<ClientHandler>());
  client->start();
  EXPECT_TRUE(waitFor(5s, [&]() { return client->isConnected(); }));

  // The broker is not being run here, so these are never acknowledged.
  for (int i = 0; i < 20; i++)
    client->asyncPublish("inflight", "x", [](std::error_code) {});

  // The agent stops its sinks from one of its own workers.
  boost::asio::post(agentContext, [&]() {
    client->stop();
    work.reset();
  });

  for (int i = 0; i < 300 && !finished; i++)
    std::this_thread::sleep_for(10ms);
  EXPECT_TRUE(finished) << "client left work on the agent context after stop";

  agentContext.stop();
  worker.join();
}

// Closing the socket does not stop the lookup of the host, which opens the socket again when it
// completes. A client that was stopped at that time must still let go of the agent's io_context.
TEST_F(MqttIsolatedUnitTest, stopping_client_should_release_agent_context_while_connecting)
{
  using boost::asio::ip::tcp;

  // Nothing accepts from this listener. When its queue is full, connections are never established.
  boost::asio::io_context serverContext;
  tcp::acceptor listener(serverContext);
  listener.open(tcp::v4());
  listener.bind(tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0));
  listener.listen(0);
  std::list<tcp::socket> queued;
  for (int i = 0; i < 8; i++)
  {
    queued.emplace_back(serverContext);
    queued.back().async_connect(listener.local_endpoint(), [](boost::system::error_code) {});
  }
  serverContext.run_for(200ms);

  boost::asio::io_context agentContext;
  auto work = boost::asio::make_work_guard(agentContext);
  std::atomic<int> finished {0};
  std::list<std::thread> workers;
  for (int i = 0; i < 4; i++)
  {
    workers.emplace_back([&]() {
      agentContext.run();
      finished++;
    });
  }

  ConfigOptions options {{MqttHost, "127.0.0.1"s},
                         {MqttPort, int(listener.local_endpoint().port())}};
  for (int i = 0; i < 200; i++)
  {
    auto client =
        make_shared<MqttTcpClient>(agentContext, options, make_unique<ClientHandler>());
    client->start();
    std::this_thread::sleep_for(std::chrono::microseconds((i % 20) * 20));
    client->stop();
  }
  work.reset();

  EXPECT_TRUE(waitFor(5s, [&]() { return finished == 4; }))
      << "client left work on the agent context after stop";

  agentContext.stop();
  for (auto& worker : workers)
    worker.join();
}

TEST_F(MqttIsolatedUnitTest, client_should_reconnect_when_started_again_after_stop)
{
  ConfigOptions options {{ServerIp, "127.0.0.1"s}, {MqttPort, 0}, {MqttTls, false}};
  createServer(options);
  startServer();
  createClient(options, make_unique<ClientHandler>());
  ASSERT_TRUE(startClient());

  m_client->stop();
  EXPECT_FALSE(m_client->isConnected());
  EXPECT_FALSE(m_client->isRunning());

  ASSERT_TRUE(startClient());
}
