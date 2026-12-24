// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)

// The HTTPS client against a real TLS connection: timeouts, requests sent again, stops

#include <gtest/gtest.h>

#include <chrono>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>

#include "tls_test_server.hpp"
#include "vsphere-soap/vim/HttpsRestClient.hpp"

namespace VSphereSoap {
namespace {

using namespace std::chrono_literals;
using Test::TlsTestServer;
using Vim::HttpMethod;
using Vim::HttpsRestClient;
using Clock = std::chrono::steady_clock;

class HttpsClientTest : public ::testing::Test
{
protected:
    /// Handlers may use `server()`.
    HttpsRestClient& start(std::vector<TlsTestServer::Handler> handlers)
    {
        m_server.emplace(std::move(handlers));
        return m_client.emplace("127.0.0.1", m_server->port(), false);
    }

    TlsTestServer& server() { return *m_server; }

    static HttpsRestClient::RequestOptions options(std::chrono::milliseconds timeout, bool repeatable = true)
    {
        HttpsRestClient::RequestOptions out;
        out.timeout = timeout;
        out.repeatable = repeatable;
        return out;
    }

    // The client goes first: the server's thread may be waiting for its next request.
    std::optional<TlsTestServer> m_server;
    std::optional<HttpsRestClient> m_client;
};

void answerAll(TlsTestServer::Connection& connection)
{
    while (!connection.readRequest().empty()) {
        connection.answer("ok");
    }
}

TEST_F(HttpsClientTest, AnAnswerThatKeepsComingMayTakeLongerThanTheTimeout)
{
    HttpsRestClient& client = start({[](TlsTestServer::Connection& connection) {
        connection.readRequest();
        connection.send("HTTP/1.1 200 OK\r\nContent-Length: 12\r\n\r\n");
        for (int i = 0; i < 12; ++i) {
            std::this_thread::sleep_for(150ms);
            connection.send("x");
        }
    }});
    const auto started = Clock::now();
    auto answer = client.request(HttpMethod::Get, "/slow", {}, {}, options(1s));
    ASSERT_TRUE(answer) << answer.error().toString();
    EXPECT_EQ(answer.value().body, std::string(12, 'x'));
    EXPECT_GT(Clock::now() - started, 1500ms);
}

TEST_F(HttpsClientTest, ARequestIsNotSentAgainAfterATimeout)
{
    HttpsRestClient& client = start({[this](TlsTestServer::Connection& connection) {
        connection.readRequest();
        connection.answer("ok"); // the connection is a reused one from here on
        connection.readRequest();
        server().stayQuiet(1500ms);
    }});
    ASSERT_TRUE(client.request(HttpMethod::Get, "/first", {}));
    const auto started = Clock::now();
    auto answer = client.request(HttpMethod::Get, "/second", {}, {}, options(600ms));
    const auto took = Clock::now() - started;
    ASSERT_FALSE(answer);
    EXPECT_NE(answer.error().message().find("timed out"), std::string::npos) << answer.error().message();
    EXPECT_GE(took, 600ms);
    EXPECT_LT(took, 1500ms);
    EXPECT_EQ(server().requests().size(), 2u);
    EXPECT_EQ(server().connections(), 1);
}

// The server takes the request on a kept-alive connection and closes it without a word.
TEST_F(HttpsClientTest, OnlyARepeatableRequestIsSentAgainWhenTheConnectionCloses)
{
    const auto oneAnswer = [](TlsTestServer::Connection& connection) {
        connection.readRequest();
        connection.answer("ok");
        connection.readRequest();
    };
    HttpsRestClient& client = start({oneAnswer, oneAnswer, answerAll});
    ASSERT_TRUE(client.request(HttpMethod::Get, "/1", {}));
    auto again = client.request(HttpMethod::Get, "/2", {});
    ASSERT_TRUE(again) << again.error().toString();
    EXPECT_EQ(server().requests().size(), 3u);

    auto lost = client.request(HttpMethod::Post, "/3", {}, "change something");
    ASSERT_FALSE(lost);
    EXPECT_EQ(server().requests().size(), 4u);

    auto next = client.request(HttpMethod::Post, "/4", {}, "change something else");
    ASSERT_TRUE(next) << next.error().toString();
    EXPECT_EQ(server().requests().size(), 5u);
}

TEST_F(HttpsClientTest, ARequestIsNotSentAgainOnceAnAnswerHasStarted)
{
    HttpsRestClient& client = start({[](TlsTestServer::Connection& connection) {
                                         connection.readRequest();
                                         connection.answer("ok");
                                         connection.readRequest();
                                         connection.send("HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\npart");
                                     },
                                     answerAll});
    ASSERT_TRUE(client.request(HttpMethod::Get, "/1", {}));
    EXPECT_FALSE(client.request(HttpMethod::Get, "/2", {}));
    EXPECT_EQ(server().requests().size(), 2u);
}

// A request that must not be repeated is never risked on a connection the server has closed meanwhile.
TEST_F(HttpsClientTest, AConnectionClosedWhileIdleIsReplacedBeforeAPost)
{
    HttpsRestClient& client = start({[](TlsTestServer::Connection& connection) {
                                         connection.readRequest();
                                         connection.answer("ok");
                                     },
                                     answerAll});
    ASSERT_TRUE(client.request(HttpMethod::Get, "/1", {}));
    std::this_thread::sleep_for(200ms);
    auto posted = client.request(HttpMethod::Post, "/2", {}, "change something");
    ASSERT_TRUE(posted) << posted.error().toString();
    EXPECT_EQ(server().connections(), 2);
    EXPECT_EQ(server().requests().size(), 2u);
}

TEST_F(HttpsClientTest, AConnectionTheServerEndsWithItsAnswerIsNotUsedAgain)
{
    HttpsRestClient& client = start({[](TlsTestServer::Connection& connection) {
                                         connection.readRequest();
                                         connection.answer("ok", "Connection: close\r\n");
                                         connection.readRequest();
                                     },
                                     answerAll});
    ASSERT_TRUE(client.request(HttpMethod::Post, "/1", {}, "a"));
    auto second = client.request(HttpMethod::Post, "/2", {}, "b");
    ASSERT_TRUE(second) << second.error().toString();
    EXPECT_EQ(server().connections(), 2);
}

TEST_F(HttpsClientTest, AStopEndsARequestAtOnce)
{
    HttpsRestClient& client = start({[this](TlsTestServer::Connection& connection) {
                                         connection.readRequest();
                                         server().stayQuiet(3s);
                                     },
                                     answerAll});
    std::stop_source stop;
    client.setStopToken(stop.get_token());
    std::jthread stopper([&stop] {
        std::this_thread::sleep_for(200ms);
        stop.request_stop();
    });
    const auto started = Clock::now();
    auto stopped = client.request(HttpMethod::Get, "/1", {});
    ASSERT_FALSE(stopped);
    EXPECT_EQ(stopped.error().code(), ErrorCode::Cancelled) << stopped.error().toString();
    EXPECT_LT(Clock::now() - started, 1500ms);

    EXPECT_EQ(client.request(HttpMethod::Get, "/2", {}).error().code(), ErrorCode::Cancelled);
    client.setStopToken({});
    auto cleanup = client.request(HttpMethod::Get, "/3", {});
    ASSERT_TRUE(cleanup) << cleanup.error().toString();
}

TEST_F(HttpsClientTest, AStopEndsAStreamedDownload)
{
    HttpsRestClient& client = start({[this](TlsTestServer::Connection& connection) {
        connection.readRequest();
        connection.send("HTTP/1.1 200 OK\r\nContent-Length: 1000000\r\n\r\nsome");
        server().stayQuiet(3s);
    }});
    std::stop_source stop;
    client.setStopToken(stop.get_token());
    std::size_t received = 0;
    const auto started = Clock::now();
    std::jthread stopper([&stop] {
        std::this_thread::sleep_for(300ms);
        stop.request_stop();
    });
    auto stopped = client.requestGetStream(
        "/disk", {},
        [&received](std::span<const std::byte> bytes) {
            received += bytes.size();
            return Error{};
        },
        60s);
    ASSERT_FALSE(stopped);
    EXPECT_EQ(stopped.error().code(), ErrorCode::Cancelled) << stopped.error().toString();
    EXPECT_LT(Clock::now() - started, 1500ms);
}

TEST_F(HttpsClientTest, ARequestWithoutABodySaysSoUnlessItIsAGet)
{
    HttpsRestClient& client = start({answerAll});
    client.setUserAgent("a-tool");
    for (const HttpMethod method : {HttpMethod::Get, HttpMethod::Post, HttpMethod::Put, HttpMethod::Delete}) {
        auto answer = client.request(method, "/item", {});
        ASSERT_TRUE(answer) << answer.error().toString();
    }
    const auto requests = server().requests();
    ASSERT_EQ(requests.size(), 4u);
    EXPECT_EQ(requests[0].rfind("GET /item ", 0), 0u);
    EXPECT_EQ(requests[0].find("Content-Length"), std::string::npos);
    EXPECT_EQ(requests[3].rfind("DELETE /item ", 0), 0u);
    for (std::size_t i = 1; i < requests.size(); ++i) {
        EXPECT_NE(requests[i].find("Content-Length: 0\r\n"), std::string::npos) << requests[i];
    }
    EXPECT_NE(requests[0].find("User-Agent: a-tool\r\n"), std::string::npos) << requests[0];
}

TEST_F(HttpsClientTest, TheCertificateOfAnUntrustedServerCanBeReadAndPinned)
{
    start({[](TlsTestServer::Connection&) {}, [](TlsTestServer::Connection&) {}, answerAll});
    auto read = HttpsRestClient::readServerCertificate("127.0.0.1", server().port());
    ASSERT_TRUE(read) << read.error().toString();
    EXPECT_EQ(read.value().subject, "CN=localhost");
    EXPECT_EQ(read.value().issuer, "CN=localhost");
    EXPECT_EQ(read.value().thumbprint.size(), 59u);
    EXPECT_EQ(read.value().notAfter.size(), 20u);
    EXPECT_FALSE(read.value().trusted);
    EXPECT_FALSE(read.value().problem.empty());

    // 64 hex digits are taken as a SHA-256 fingerprint: the message shows what the server's is.
    HttpsRestClient wrong("127.0.0.1", server().port(), false, std::string(64, 'A'));
    auto refused = wrong.request(HttpMethod::Get, "/", {});
    ASSERT_FALSE(refused);
    const std::string message = refused.error().message();
    const auto got = message.rfind(' ');
    ASSERT_NE(got, std::string::npos);
    ASSERT_EQ(message.substr(got + 1).size(), 64u) << message;

    HttpsRestClient right("127.0.0.1", server().port(), false, message.substr(got + 1));
    auto answer = right.request(HttpMethod::Get, "/", {});
    EXPECT_TRUE(answer) << answer.error().toString();
}

} // namespace
} // namespace VSphereSoap
