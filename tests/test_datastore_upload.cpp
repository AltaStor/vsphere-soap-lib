// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)

// How an upload to a datastore ends when it is stopped or given up, against a real TLS connection

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <random>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#include "tls_test_server.hpp"
#include "vsphere-soap/VSphereDatastoreBackend.hpp"

namespace VSphereSoap {
namespace {

using namespace std::chrono_literals;
using Test::TlsTestServer;
using Clock = std::chrono::steady_clock;

constexpr std::uint64_t kMiB = 1024 * 1024;

class DatastoreUploadTest : public ::testing::Test
{
protected:
    void start(TlsTestServer::Handler handler)
    {
        m_server.emplace(std::vector<TlsTestServer::Handler>{std::move(handler)});
        VSphereDatastoreBackendParams params;
        params.deviceUrl = "https://127.0.0.1:" + std::to_string(m_server->port()) + "/nfc/disk-0.vmdk";
        params.virtualSizeBytes = 256 * kMiB;
        params.vmdkDescriptor = makeStreamOptimizedDescriptor(params.virtualSizeBytes, "disk-0.vmdk", "lsilogic");
        params.compressGrains = true;
        params.verifyTlsCertificate = false;
        params.stopToken = m_stop.get_token();
        auto opened = VSphereDatastoreBackend::open(std::move(params));
        ASSERT_TRUE(opened) << opened.error().toString();
        m_upload = std::move(opened).value();

        std::mt19937_64 random(1);
        m_data.resize(kMiB);
        for (std::byte& b : m_data) {
            b = static_cast<std::byte>(random());
        }
    }

    /// Writes on until a write fails or the disk is full.
    Error writeAll(std::uint64_t from = 0)
    {
        for (std::uint64_t at = from; at < m_upload->virtualSize(); at += kMiB) {
            if (auto written = m_upload->writeAt(at, m_data); !written) {
                return written.error();
            }
        }
        return {};
    }

    std::chrono::duration<double> giveUp()
    {
        const auto start = Clock::now();
        m_upload.reset();
        return Clock::now() - start;
    }

    std::stop_source m_stop;
    std::vector<std::byte> m_data;
    std::optional<TlsTestServer> m_server;
    std::unique_ptr<VSphereDatastoreBackend> m_upload;
};

// Takes an upload up to its end and refuses it, as ESXi does with one that is not complete.
void refuseWhenEnded(TlsTestServer::Connection& connection)
{
    if (!connection.readChunkedRequest().empty()) {
        connection.send("HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\n\r\n");
    }
}

TEST_F(DatastoreUploadTest, AStoppedUploadEndsItsBodyInsteadOfCuttingTheConnection)
{
    start(refuseWhenEnded);
    ASSERT_TRUE(m_upload->writeAt(0, m_data));
    m_stop.request_stop();
    const Error stopped = writeAll(kMiB);
    EXPECT_EQ(stopped.code(), ErrorCode::Cancelled) << stopped.toString();
    EXPECT_LT(giveUp(), 2s);
    EXPECT_EQ(m_server->requests().size(), 1u) << "the server did not see the end of the upload";
}

TEST_F(DatastoreUploadTest, AnUploadGivenUpWithoutAStopEndsItsBodyToo)
{
    start(refuseWhenEnded);
    ASSERT_TRUE(m_upload->writeAt(0, m_data));
    EXPECT_LT(giveUp(), 2s);
    EXPECT_EQ(m_server->requests().size(), 1u) << "the server did not see the end of the upload";
}

TEST_F(DatastoreUploadTest, AServerThatTakesNoDataDelaysNeitherTheStopNorTheEnd)
{
    start([this](TlsTestServer::Connection&) { m_server->stayQuiet(); });
    Clock::time_point asked;
    std::jthread stopper([&] {
        std::this_thread::sleep_for(300ms);
        asked = Clock::now();
        m_stop.request_stop();
    });
    const Error stopped = writeAll(); // blocks once the connection's buffers are full
    stopper.join();
    EXPECT_EQ(stopped.code(), ErrorCode::Cancelled) << stopped.toString();
    EXPECT_LT(Clock::now() - asked, 1s);
    EXPECT_LT(giveUp(), 7s);
}

TEST_F(DatastoreUploadTest, AStopWhileTheServerFinishesTheDiskIsReportedAtOnce)
{
    start([this](TlsTestServer::Connection& connection) {
        connection.readChunkedRequest();
        m_server->stayQuiet(1500ms);
        connection.answer("");
    });
    ASSERT_TRUE(m_upload->writeAt(0, m_data));
    std::jthread stopper([this] {
        std::this_thread::sleep_for(300ms);
        m_stop.request_stop();
    });
    const auto before = Clock::now();
    const Error stopped = m_upload->flush();
    EXPECT_EQ(stopped.code(), ErrorCode::Cancelled) << stopped.toString();
    EXPECT_LT(Clock::now() - before, 1s);
    EXPECT_LT(giveUp(), 3s);
}

TEST_F(DatastoreUploadTest, AStopAfterTheEndChangesNothing)
{
    start([](TlsTestServer::Connection& connection) {
        connection.readChunkedRequest();
        connection.answer("");
    });
    ASSERT_TRUE(m_upload->writeAt(0, m_data));
    const Error finished = m_upload->flush();
    EXPECT_TRUE(finished.ok()) << finished.toString();
    m_stop.request_stop();
    EXPECT_LT(giveUp(), 1s);
}

} // namespace
} // namespace VSphereSoap
