// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)

// A scripted HTTPS server on the loopback interface

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <openssl/evp.h>
#include <openssl/x509.h>

namespace VSphereSoap::Test {

/// Serves one connection at a time, each with the next of its handlers; the last one serves all that follow.
/// The certificate is self-signed, so clients must not verify it.
class TlsTestServer
{
public:
    class Connection
    {
    public:
        Connection(boost::asio::ip::tcp::socket socket, boost::asio::ssl::context& context, TlsTestServer& server)
            : m_stream(std::move(socket), context), m_server(server) {}

        /// The next request, head and body; empty once the client has gone.
        std::string readRequest()
        {
            boost::system::error_code ec;
            const std::size_t head = boost::asio::read_until(m_stream, boost::asio::dynamic_buffer(m_pending),
                                                             "\r\n\r\n", ec);
            if (ec) {
                return {};
            }
            std::size_t length = 0;
            if (const auto at = m_pending.find("Content-Length: "); at < head) {
                length = std::stoul(m_pending.substr(at + 16));
            }
            if (m_pending.size() < head + length) {
                boost::asio::read(m_stream, boost::asio::dynamic_buffer(m_pending),
                                  boost::asio::transfer_exactly(head + length - m_pending.size()), ec);
                if (ec) {
                    return {};
                }
            }
            std::string request = m_pending.substr(0, head + length);
            m_pending.erase(0, head + length);
            const std::lock_guard lock(m_server.m_mutex);
            m_server.m_requests.push_back(request);
            return request;
        }

        /// The next request with a chunked body, up to the chunk that ends it; empty when the client goes before.
        std::string readChunkedRequest()
        {
            boost::system::error_code ec;
            const std::size_t length = boost::asio::read_until(m_stream, boost::asio::dynamic_buffer(m_pending),
                                                               "\r\n0\r\n\r\n", ec);
            if (ec) {
                return {};
            }
            std::string request = m_pending.substr(0, length);
            m_pending.erase(0, length);
            const std::lock_guard lock(m_server.m_mutex);
            m_server.m_requests.push_back(request);
            return request;
        }

        void send(std::string_view text)
        {
            boost::system::error_code ec;
            boost::asio::write(m_stream, boost::asio::buffer(text), ec);
        }

        void answer(const std::string& body, const std::string& extraHeader = {})
        {
            send("HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\n" + extraHeader +
                 "\r\n" + body);
        }

        void handshake()
        {
            boost::system::error_code ec;
            m_stream.handshake(boost::asio::ssl::stream_base::server, ec);
        }

    private:
        boost::asio::ssl::stream<boost::asio::ip::tcp::socket> m_stream;
        TlsTestServer& m_server;
        std::string m_pending;
    };

    using Handler = std::function<void(Connection&)>;

    explicit TlsTestServer(std::vector<Handler> handlers)
        : m_context(boost::asio::ssl::context::tls_server),
          m_acceptor(m_io, {boost::asio::ip::address_v4::loopback(), 0}), m_handlers(std::move(handlers))
    {
        useNewCertificate();
        m_thread = std::thread([this] { serve(); });
    }

    ~TlsTestServer()
    {
        m_ending = true;
        {
            boost::asio::io_context io;
            boost::asio::ip::tcp::socket wake(io);
            boost::system::error_code ec;
            wake.connect(m_acceptor.local_endpoint(), ec);
        }
        m_thread.join();
    }

    TlsTestServer(const TlsTestServer&) = delete;
    TlsTestServer& operator=(const TlsTestServer&) = delete;

    std::uint16_t port() const { return m_acceptor.local_endpoint().port(); }
    int connections() const { return m_connections; }
    std::vector<std::string> requests() const
    {
        const std::lock_guard lock(m_mutex);
        return m_requests;
    }

    /// Says nothing for `time`, or until the test is over.
    void stayQuiet(std::chrono::milliseconds time = std::chrono::minutes(1)) const
    {
        const auto until = std::chrono::steady_clock::now() + time;
        while (!m_ending && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

private:
    void useNewCertificate()
    {
        const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(EVP_RSA_gen(2048), &EVP_PKEY_free);
        const std::unique_ptr<X509, decltype(&X509_free)> cert(X509_new(), &X509_free);
        ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1);
        X509_gmtime_adj(X509_getm_notBefore(cert.get()), -3600);
        X509_gmtime_adj(X509_getm_notAfter(cert.get()), 3600);
        X509_set_pubkey(cert.get(), key.get());
        X509_NAME* name = X509_get_subject_name(cert.get());
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("localhost"), -1,
                                   -1, 0);
        X509_set_issuer_name(cert.get(), name);
        X509_sign(cert.get(), key.get(), EVP_sha256());
        SSL_CTX_use_certificate(m_context.native_handle(), cert.get());
        SSL_CTX_use_PrivateKey(m_context.native_handle(), key.get());
    }

    void serve()
    {
        for (;;) {
            boost::system::error_code ec;
            boost::asio::ip::tcp::socket socket(m_io);
            m_acceptor.accept(socket, ec);
            if (m_ending || ec) {
                return;
            }
            const std::size_t index = static_cast<std::size_t>(m_connections++);
            Connection connection(std::move(socket), m_context, *this);
            connection.handshake();
            m_handlers[std::min(index, m_handlers.size() - 1)](connection);
        }
    }

    boost::asio::io_context m_io;
    boost::asio::ssl::context m_context;
    boost::asio::ip::tcp::acceptor m_acceptor;
    std::vector<Handler> m_handlers;
    std::atomic<bool> m_ending{false};
    std::atomic<int> m_connections{0};
    mutable std::mutex m_mutex;
    std::vector<std::string> m_requests;
    std::thread m_thread;
};

} // namespace VSphereSoap::Test
