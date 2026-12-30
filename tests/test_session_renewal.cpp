// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)

// Unit tests for keeping a session alive, and for datastore reads that outlive one

#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "DatastoreRange.hpp"
#include "TaskWait.hpp"
#include "fake_http_transport.hpp"
#include "vsphere-soap/vim/SoapClient.hpp"
#include "vsphere-soap/vim/VimSession.hpp"

namespace VSphereSoap::Detail {
namespace {

using namespace VSphereSoap::Vim;
using namespace std::chrono_literals;

// A server whose sessions can end. Knows the cookie of the live one, and answers everything else as a real server
// does: a NotAuthenticated fault to a call, a 401 to a datastore read.
class Server
{
public:
    HttpResponse answer(const std::vector<HttpHeader>& headers, const std::string& body)
    {
        const std::lock_guard lock(m_mutex);
        std::string cookie;
        for (const HttpHeader& header : headers) {
            cookie = header.name == "Cookie" ? header.value : cookie;
        }
        const bool alive = !m_live.empty() && cookie == "vmware_soap_session=\"" + m_live + "\"";
        const std::string operation = body.empty() ? "GET" : Test::FakeHttpTransport::operationOf(body);
        if (operation == "RetrieveServiceContent") {
            return soap(200, "<RetrieveServiceContentResponse xmlns=\"urn:vim25\"><returnval>"
                             "<rootFolder type=\"Folder\">group-d1</rootFolder>"
                             "<propertyCollector type=\"PropertyCollector\">pc</propertyCollector>"
                             "<about><apiVersion>8.0.3.0</apiVersion></about>"
                             "<sessionManager type=\"SessionManager\">SessionManager</sessionManager>"
                             "<searchIndex type=\"SearchIndex\">SearchIndex</searchIndex>"
                             "</returnval></RetrieveServiceContentResponse>");
        }
        if (operation == "Login") {
            ++m_logins;
            if (m_refuseLogin) {
                return fault("InvalidLogin");
            }
            m_live = "s" + std::to_string(m_logins);
            HttpResponse response = soap(200, "<LoginResponse xmlns=\"urn:vim25\"><returnval/></LoginResponse>");
            response.headers.push_back({"Set-Cookie", "vmware_soap_session=\"" + m_live + "\"; Path=/"});
            return response;
        }
        if (operation == "GET") {
            ++m_reads;
            HttpResponse response;
            if (m_notFoundReads > 0) {
                --m_notFoundReads;
                response.status = 404;
                return response;
            }
            response.status = alive && !m_refuseReads ? 206 : 401;
            response.body = response.status == 206 ? std::string(4, 'x') : "";
            return response;
        }
        m_calls += operation == "CurrentTime" ? 1 : 0;
        if (operation == "CurrentTime" && alive && m_endAfterNextCall.exchange(false)) {
            m_live.clear();
        }
        if (alive && m_refuseCalls) {
            return fault("NoPermission");
        }
        if (operation == "RetrievePropertiesEx") {
            ++m_propertyReads;
            // No fault for a caller without a session, only the reason why each property is missing.
            const std::string property =
                alive && !m_withholdProperties
                    ? "<propSet><name>info.state</name><val>success</val></propSet>"
                    : "<missingSet><path>info.state</path><fault><fault xsi:type=\"NotAuthenticated\">"
                      "<privilegeId>System.View</privilegeId></fault><localizedMessage/></fault></missingSet>";
            return soap(200, "<RetrievePropertiesExResponse xmlns=\"urn:vim25\"><returnval><objects>"
                             "<obj type=\"Task\">task-1</obj>" + property +
                             "</objects></returnval></RetrievePropertiesExResponse>");
        }
        return alive ? soap(200, "<" + operation + "Response xmlns=\"urn:vim25\"/>") : fault("NotAuthenticated");
    }

    void endSession()
    {
        const std::lock_guard lock(m_mutex);
        m_live.clear();
    }

    std::atomic<int> m_logins = 0;
    std::atomic<int> m_calls = 0; // CurrentTime
    std::atomic<int> m_reads = 0;
    std::atomic<int> m_propertyReads = 0;
    std::atomic<bool> m_withholdProperties = false;
    std::atomic<bool> m_refuseLogin = false;
    std::atomic<bool> m_refuseReads = false;
    std::atomic<bool> m_refuseCalls = false;
    std::atomic<bool> m_endAfterNextCall = false; // the next CurrentTime succeeds, then the session is gone
    std::atomic<int> m_notFoundReads = 0;         // so many reads get a 404, whatever the session

private:
    static HttpResponse soap(int status, const std::string& element)
    {
        HttpResponse response;
        response.status = status;
        response.body = "<soapenv:Envelope xmlns:soapenv=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                        "xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\"><soapenv:Body>" +
                        element + "</soapenv:Body></soapenv:Envelope>";
        return response;
    }

    static HttpResponse fault(const std::string& type)
    {
        return soap(500, "<soapenv:Fault><faultstring>refused</faultstring><detail><" + type +
                             "Fault xmlns=\"urn:vim25\" xsi:type=\"" + type + "\"/></detail></soapenv:Fault>");
    }

    std::mutex m_mutex;
    std::string m_live;
};

class ServerTransport final : public IHttpTransport
{
public:
    explicit ServerTransport(Server& server) : m_server(server) {}

    Result<HttpResponse> request(HttpMethod, const std::string&, const std::vector<HttpHeader>& headers,
                                 std::string body) override
    {
        return m_server.answer(headers, body);
    }
    Result<HttpResponse> requestPostRead(const std::string& target, const std::vector<HttpHeader>& headers,
                                         std::string body, const std::stop_token&) override
    {
        return request(HttpMethod::Post, target, headers, std::move(body));
    }
    Result<HttpResponse> requestPutFile(const std::string&, const std::vector<HttpHeader>&, const std::string&,
                                        std::chrono::seconds) override
    {
        return Error(ErrorCode::NotImplemented, "not used");
    }
    Result<HttpResponse> requestPutStream(const std::string&, const std::vector<HttpHeader>&, HttpBodyChunkProducer,
                                          std::chrono::seconds, std::optional<std::uint64_t>) override
    {
        return Error(ErrorCode::NotImplemented, "not used");
    }
    Result<HttpResponse> requestPostStream(const std::string&, const std::vector<HttpHeader>&, HttpBodyChunkProducer,
                                           std::chrono::seconds, std::optional<std::uint64_t>) override
    {
        return Error(ErrorCode::NotImplemented, "not used");
    }
    Result<HttpResponse> requestGetStream(const std::string&, const std::vector<HttpHeader>&,
                                          const HttpBodyChunkConsumer&, std::chrono::seconds) override
    {
        return Error(ErrorCode::NotImplemented, "not used");
    }

private:
    Server& m_server;
};

class SessionRenewalTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        auto opened = VimSession::open(m_soap, "user", "pass");
        ASSERT_TRUE(opened.hasValue()) << opened.error().toString();
        m_session = std::move(opened).value();
    }

    Result<std::uint64_t> read()
    {
        ServerTransport transport(m_server);
        std::vector<std::byte> out(4);
        return getRange(transport, "/folder/disk-flat.vmdk", *m_session, 0, out, [] {}, {});
    }

    // Whether `reached` came true, given up on after a while so that a failure does not hang the run.
    template <typename Condition>
    static bool waitFor(Condition reached)
    {
        const auto end = std::chrono::steady_clock::now() + 20s;
        while (!reached() && std::chrono::steady_clock::now() < end) {
            std::this_thread::sleep_for(1ms);
        }
        return reached();
    }

    Server m_server;
    ServerTransport m_transport{m_server};
    SoapClient m_soap{m_transport, "vcenter.example.com"};
    std::unique_ptr<VimSession> m_session;
};

TEST_F(SessionRenewalTest, KeepAliveCallsTheServerAgainAndAgain)
{
    m_session->startKeepAlive(5ms);
    m_session->startKeepAlive(5ms);
    EXPECT_TRUE(waitFor([&] { return m_server.m_calls >= 3; }));
    m_session->stopKeepAlive();
    const int calls = m_server.m_calls;
    std::this_thread::sleep_for(50ms);
    EXPECT_EQ(m_server.m_calls, calls);
    EXPECT_EQ(m_server.m_logins, 1);
}

TEST_F(SessionRenewalTest, KeepAliveLogsInAgainWhenTheSessionHasEnded)
{
    const std::string first = m_session->sessionCookie();
    m_server.endSession();
    m_session->startKeepAlive(5ms);
    EXPECT_TRUE(waitFor([&] { return m_session->sessionCookie() != first; }));
    EXPECT_EQ(m_server.m_logins, 2);
    EXPECT_TRUE(read().hasValue());
}

TEST_F(SessionRenewalTest, KeepAliveStopsWhenTheLoginIsRefused)
{
    m_server.m_refuseLogin = true;
    m_server.endSession();
    m_session->startKeepAlive(5ms);
    EXPECT_TRUE(waitFor([&] { return m_server.m_logins >= 2; }));
    std::this_thread::sleep_for(100ms);
    EXPECT_EQ(m_server.m_logins, 2) << "a refused password must not be tried again and again";
}

TEST_F(SessionRenewalTest, EndingTheSessionDoesNotWaitForTheInterval)
{
    m_session->startKeepAlive();
    const auto start = std::chrono::steady_clock::now();
    m_session.reset();
    EXPECT_LT(std::chrono::steady_clock::now() - start, 30s);
}

TEST_F(SessionRenewalTest, ReadGoesOnAfterTheSessionHasEnded)
{
    ASSERT_TRUE(read().hasValue());
    m_server.endSession();
    auto again = read();
    ASSERT_TRUE(again.hasValue()) << again.error().toString();
    EXPECT_EQ(again.value(), 4u);
    EXPECT_EQ(m_server.m_logins, 2);
    EXPECT_EQ(m_server.m_reads, 3); // the refused one is made again, once
}

TEST_F(SessionRenewalTest, ReadGoesOnWhenOnlyTheCallIsNotPermitted)
{
    m_server.m_refuseCalls = true;
    m_server.endSession();
    auto again = read();
    ASSERT_TRUE(again.hasValue()) << again.error().toString();
    EXPECT_EQ(m_server.m_logins, 2);
}

TEST_F(SessionRenewalTest, ReadersShareOneNewLogin)
{
    for (int round = 0; round < 20; ++round) {
        m_server.endSession();
        std::atomic<int> good = 0;
        {
            std::vector<std::jthread> readers;
            for (int i = 0; i < 8; ++i) {
                readers.emplace_back([&] { good += read().hasValue() ? 1 : 0; });
            }
        }
        ASSERT_EQ(good, 8);
        ASSERT_EQ(m_server.m_logins, round + 2);
        // One call finds the session ended and is made again after the login; nobody else asks.
        ASSERT_EQ(m_server.m_calls, 2 * (round + 1));
    }
}

TEST_F(SessionRenewalTest, ReadersTryARefusedLoginOnce)
{
    m_server.m_refuseLogin = true;
    m_server.endSession();
    for (int i = 0; i < 3; ++i) {
        auto refused = read();
        ASSERT_FALSE(refused.hasValue());
        EXPECT_NE(refused.error().message().find("InvalidLogin"), std::string::npos) << refused.error().toString();
    }
    EXPECT_EQ(m_server.m_logins, 2);
}

TEST_F(SessionRenewalTest, ATaskIsWaitedForAfterTheSessionHasEnded)
{
    m_server.endSession();
    const auto start = std::chrono::steady_clock::now();
    auto done = waitForVimTask(*m_session, MoRef{"Task", "task-1"});
    ASSERT_TRUE(done) << done.error().toString();
    EXPECT_LT(std::chrono::steady_clock::now() - start, 20s);
    EXPECT_EQ(m_server.m_logins, 2);
    EXPECT_EQ(m_server.m_propertyReads, 2);
}

TEST_F(SessionRenewalTest, PropertiesWithheldFromANewSessionTooAreAnError)
{
    m_server.m_withholdProperties = true;
    const pugi::xml_document request = makeVimRequest("RetrievePropertiesEx", m_session->propertyCollector());
    auto refused = m_session->call(request.document_element());
    ASSERT_FALSE(refused.hasValue());
    EXPECT_NE(refused.error().message().find("NotAuthenticated"), std::string::npos) << refused.error().toString();
    EXPECT_EQ(m_server.m_logins, 2);
}

TEST_F(SessionRenewalTest, ReadRefusedForAnotherReasonFailsAtOnce)
{
    m_server.m_refuseReads = true;
    auto refused = read();
    ASSERT_FALSE(refused.hasValue());
    EXPECT_NE(refused.error().message().find("HTTP 401"), std::string::npos) << refused.error().toString();
    EXPECT_EQ(m_server.m_logins, 1);
    EXPECT_EQ(m_server.m_reads, 1);
}

TEST_F(SessionRenewalTest, ReadAnsweredNotFoundAsTheSessionEndsIsMadeAgain)
{
    m_server.m_notFoundReads = 1;
    m_server.endSession();
    auto again = read();
    ASSERT_TRUE(again.hasValue()) << again.error().toString();
    EXPECT_EQ(again.value(), 4u);
    EXPECT_EQ(m_server.m_logins, 2);
    EXPECT_EQ(m_server.m_reads, 2);
}

TEST_F(SessionRenewalTest, ReadAnsweredNotFoundJustBeforeTheSessionEndsIsMadeAgain)
{
    m_server.m_notFoundReads = 1;
    m_server.m_endAfterNextCall = true;
    auto again = read();
    ASSERT_TRUE(again.hasValue()) << again.error().toString();
    EXPECT_EQ(m_server.m_logins, 2);
    EXPECT_EQ(m_server.m_reads, 3); // not found, refused, read
}

TEST_F(SessionRenewalTest, MissingFileFailsWithANewSessionToo)
{
    m_server.m_notFoundReads = 1000;
    m_server.endSession();
    auto missing = read();
    ASSERT_FALSE(missing.hasValue());
    EXPECT_NE(missing.error().message().find("HTTP 404"), std::string::npos) << missing.error().toString();
    EXPECT_EQ(m_server.m_logins, 2);
    EXPECT_EQ(m_server.m_reads, 4); // the first, the one after the login, and two more
}

} // namespace
} // namespace VSphereSoap::Detail
