// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)

// HTTPS client for the vSphere SOAP endpoint and datastore transfers

#include "vsphere-soap/vim/HttpsRestClient.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <functional>
#include <system_error>

#include <boost/asio/connect.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/http/buffer_body.hpp>
#include <boost/beast/http/file_body.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/optional.hpp>

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include "SoapLog.hpp"

namespace VSphereSoap::Vim {

using Detail::httpLogger;
using Detail::redactNfcUrl;

namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using tcp = asio::ip::tcp;

std::string_view methodName(HttpMethod method)
{
    switch (method) {
    case HttpMethod::Get:
        return "GET";
    case HttpMethod::Post:
        return "POST";
    case HttpMethod::Put:
        return "PUT";
    case HttpMethod::Delete:
        return "DELETE";
    }
    return "?";
}

using Clock = std::chrono::steady_clock;
double elapsedMs(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

// Bounded, explicit timeouts rather than relying on the OS's own TCP connect timeout (often
// multi-minute) or an unbounded blocking read.
//
// NOTE: this is deliberately *not* implemented via beast::tcp_stream's own
// expires_after()/synchronous-call timeout support.
// That was tried first and empirically does not bound a synchronous connect()/http::read() on
// an ssl::stream<tcp_stream> in this codebase's usage (verified with a standalone repro against an RFC
// 5737 TEST-NET address that never responds: expires_after(15s) plus a synchronous connect() call
// blocked for well over 30s with no error).
// Instead, every operation below is driven explicitly as async_*, with a steady_timer racing it and
// closing the stream out from under it on expiry, rather than trusting a synchronous convenience API's
// internal timeout wiring a second time without being able to verify it.
//
constexpr std::chrono::seconds kConnectTimeout{15};
constexpr std::chrono::seconds kCertificateReadTimeout{5};

http::verb toBeastVerb(HttpMethod method)
{
    switch (method) {
    case HttpMethod::Get:
        return http::verb::get;
    case HttpMethod::Post:
        return http::verb::post;
    case HttpMethod::Put:
        return http::verb::put;
    case HttpMethod::Delete:
        return http::verb::delete_;
    }
    return http::verb::get;
}

// Strips ':'/whitespace and upper-cases, so "ab:CD:..." and "ABCD..." compare equal regardless of which
// form the caller pasted in.
std::string normalizeThumbprint(std::string_view in)
{
    std::string out;
    out.reserve(in.size());
    for (char c : in) {
        if (std::isxdigit(static_cast<unsigned char>(c))) {
            out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
        }
    }
    return out;
}

// Fingerprint of `cert`'s DER encoding, e.g. "AB:CD:EF:...".
std::string fingerprint(X509* cert, const EVP_MD* digestType)
{
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digestLen = 0;
    if (X509_digest(cert, digestType, digest, &digestLen) != 1) {
        return {};
    }
    std::string out;
    out.reserve(digestLen * 3);
    for (unsigned int i = 0; i < digestLen; ++i) {
        char buf[4];
        std::snprintf(buf, sizeof(buf), "%02X", digest[i]);
        if (i != 0) {
            out.push_back(':');
        }
        out += buf;
    }
    return out;
}

// `name` in RFC 2253 form, e.g. "CN=vcsa.example.com,O=VMware".
std::string nameText(const X509_NAME* name)
{
    BIO* bio = BIO_new(BIO_s_mem());
    if (bio == nullptr) {
        return {};
    }
    X509_NAME_print_ex(bio, name, 0, XN_FLAG_RFC2253);
    char* data = nullptr;
    const long length = BIO_get_mem_data(bio, &data);
    std::string out(data, static_cast<std::size_t>(length > 0 ? length : 0));
    BIO_free(bio);
    return out;
}

// `time` as UTC "YYYY-MM-DDThh:mm:ssZ"; empty if OpenSSL can't read it.
std::string utcText(const ASN1_TIME* time)
{
    std::tm tm{};
    if (ASN1_TIME_to_tm(time, &tm) != 1) {
        return {};
    }
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

#ifdef __linux__
// CA bundles of the Linux distributions, in the order they are tried.
// A bundled OpenSSL only looks in the certificate folder of the machine it was built on, which other distros lack.
constexpr const char* kDistroCaBundles[] = {
    "/etc/ssl/certs/ca-certificates.crt",                // Debian, Ubuntu
    "/etc/pki/tls/certs/ca-bundle.crt",                  // RHEL, Fedora
    "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem", // RHEL, Fedora without the legacy link above
    "/etc/ssl/ca-bundle.pem",                            // SUSE
};
#endif

// Loads the CAs that server certificates are verified against.
// SSL_CERT_FILE and SSL_CERT_DIR replace every other location when set, as they do in OpenSSL itself.
// Otherwise the first distro CA bundle found is used, and OpenSSL's compiled-in folder is the last resort.
void loadTrustedCertificates(asio::ssl::context& ctx)
{
    SSL_CTX* native = ctx.native_handle();
    const char* envFile = std::getenv("SSL_CERT_FILE");
    const char* envDir = std::getenv("SSL_CERT_DIR");
    const bool hasEnvFile = envFile != nullptr && envFile[0] != '\0';
    const bool hasEnvDir = envDir != nullptr && envDir[0] != '\0';
    if (hasEnvFile || hasEnvDir) {
        if (hasEnvFile && SSL_CTX_load_verify_locations(native, envFile, nullptr) != 1) {
            httpLogger()->warn("cannot load trusted certificates from SSL_CERT_FILE={}", envFile);
        }
        if (hasEnvDir && SSL_CTX_load_verify_locations(native, nullptr, envDir) != 1) {
            httpLogger()->warn("cannot use trusted certificate folder SSL_CERT_DIR={}", envDir);
        }
        ERR_clear_error();
        return;
    }
#ifdef __linux__
    for (const char* bundle : kDistroCaBundles) {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(bundle, ec)) {
            continue;
        }
        if (SSL_CTX_load_verify_locations(native, bundle, nullptr) == 1) {
            httpLogger()->debug("trusted certificates from {}", bundle);
            return;
        }
        httpLogger()->warn("cannot load trusted certificates from {}", bundle);
        ERR_clear_error();
    }
#endif
    // Right for a system OpenSSL, and on Windows until the system certificate store is read.
    ctx.set_default_verify_paths();
}

// Makes certificate verification also require that the certificate names `host`, as an IP address or a DNS name.
// A wildcard counts only as a whole leftmost label, such as "*.lab.local".
bool expectHostName(SSL* ssl, const std::string& host)
{
    X509_VERIFY_PARAM* param = SSL_get0_param(ssl);
    X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
    if (X509_VERIFY_PARAM_set1_ip_asc(param, host.c_str()) == 1) {
        return true;
    }
    return X509_VERIFY_PARAM_set1_host(param, host.c_str(), host.size()) == 1;
}

// Why OpenSSL did not accept the server's certificate, e.g. "hostname mismatch"; empty when it did.
std::string certificateProblem(const SSL* ssl)
{
    const long result = SSL_get_verify_result(ssl);
    return result == X509_V_OK ? std::string() : X509_verify_cert_error_string(result);
}

// `judgeChain` loads the trusted CAs also when the chain is not required to be trusted, so that
// SSL_get_verify_result() tells whether it is.
asio::ssl::context makeSslContext(bool verifyChain, bool judgeChain)
{
    // Built and fully configured before any ssl::stream references it: an ssl::stream's underlying SSL*
    // is created from the context's state at stream-construction time, so verify_mode and trusted
    // certificates set *after* a stream already exists would silently not apply to it.
    //
    asio::ssl::context ctx(asio::ssl::context::tls_client); // TLS 1.2 or, where the server has it, 1.3
    SSL_CTX_set_min_proto_version(ctx.native_handle(), TLS1_2_VERSION);
    ctx.set_verify_mode(verifyChain ? asio::ssl::verify_peer : asio::ssl::verify_none);
    if (verifyChain || judgeChain) {
        loadTrustedCertificates(ctx);
    }
    return ctx;
}

// How the last network operation of a connection ended.
enum class IoEnd {
    Done,
    Failed,   // closed by the server, reset, or an answer that is not HTTP
    TimedOut, // no byte moved for the whole timeout
    Stopped,  // the caller's stop token
};

// How often a running operation is looked at: the longest a stop waits.
constexpr std::chrono::milliseconds kOperationTick{250};

// A request that must not be sent twice does not go out over a connection that has been idle this long: the server
// may be closing it right then, and a request lost that way cannot be told from one that was carried out.
constexpr std::chrono::seconds kMaxIdleBeforeUnrepeatable{30};

Error stoppedError(const std::string& host)
{
    return Error(ErrorCode::Cancelled, "stopped while talking to " + host);
}

// `error` of an operation as a request reports it. A stop stays a stop.
Error ioFailure(const std::string& host, const char* what, const Error& error)
{
    return error.code() == ErrorCode::Cancelled ? stoppedError(host)
                                                : makeIoError(host, 0, what + error.toString());
}

// On a connection that has served requests it is usually the server closing an idle connection: no news.
void logRequestFailure(bool servedBefore, std::string_view what, const std::string& where, const Error& error)
{
    if (servedBefore || error.code() == ErrorCode::Cancelled) {
        httpLogger()->debug("{} {} failed: {}", what, where, error.toString());
    } else {
        httpLogger()->warn("{} {} failed: {}", what, where, error.toString());
    }
}

// Runs exactly one async operation on `conn` to completion.
// `starter(handler)` must kick off one async op that calls `handler(ec)` exactly once on completion.
// The operation fails when no byte has gone out or come in for `timeout`, however long it takes in all: a slow link
// is not a dead one. It is given up within kOperationTick of a stop on `stop`.
// `conn.end` says afterwards how it ended.
// Either way the stream's lowest layer is closed, which unblocks the pending op with an error (rather than trying to
// "cancel" it, since that name/behavior is exactly what didn't reliably bound things when left to a library's own
// synchronous wrapper).
// `conn.ioc` is restart()ed here so the same io_context can be reused across many of these calls (one per
// connect/handshake/write/read).
//
template <typename Conn, typename Starter>
Error runBounded(Conn& conn, std::chrono::milliseconds timeout, const std::stop_token& stop, std::string_view opLabel,
                 Starter&& starter)
{
    const auto start = Clock::now();
    if (stop.stop_requested()) {
        conn.end = IoEnd::Stopped;
        return Error(ErrorCode::Cancelled, "stopped");
    }
    conn.end = IoEnd::Done;
    conn.ioc.restart();

    // Declared before starter() runs so the operation's own completion handler (below) can cancel it:
    // io_context::run() doesn't return until *every* outstanding handler has run, a pending
    // steady_timer::async_wait() included.
    asio::steady_timer timer(conn.ioc);

    boost::system::error_code opEc;
    bool opDone = false;
    starter([&](boost::system::error_code ec) {
        opEc = ec;
        opDone = true;
        timer.cancel();
    });

    std::uint64_t moved = conn.bytesMoved();
    auto lastMoved = start;
    std::function<void(const boost::system::error_code&)> look = [&](const boost::system::error_code& timerEc) {
        // timerEc is operation_aborted when the op finished first and cancelled us.
        if (timerEc || opDone) {
            return;
        }
        const auto now = Clock::now();
        if (const std::uint64_t movedNow = conn.bytesMoved(); movedNow != moved) {
            moved = movedNow;
            lastMoved = now;
        }
        if (stop.stop_requested()) {
            conn.end = IoEnd::Stopped;
        } else if (now - lastMoved >= timeout) {
            conn.end = IoEnd::TimedOut;
        }
        if (conn.end != IoEnd::Done) {
            beast::error_code closeEc;
            beast::get_lowest_layer(conn.stream).close(closeEc);
            return;
        }
        timer.expires_after(std::min<Clock::duration>(kOperationTick, lastMoved + timeout - now));
        timer.async_wait([&look](const boost::system::error_code& ec) { look(ec); });
    };
    timer.expires_after(std::min<Clock::duration>(kOperationTick, timeout));
    timer.async_wait([&look](const boost::system::error_code& ec) { look(ec); });

    conn.ioc.run();

    if (conn.end == IoEnd::Stopped) {
        httpLogger()->debug("{} given up on a stop after {:.1f}ms", opLabel, elapsedMs(start));
        return Error(ErrorCode::Cancelled, "stopped");
    }
    if (conn.end == IoEnd::TimedOut) {
        const std::string limit = timeout.count() % 1000 == 0 ? std::to_string(timeout.count() / 1000) + "s"
                                                              : std::to_string(timeout.count()) + "ms";
        httpLogger()->warn("{} timed out: no data for {}", opLabel, limit);
        return Error(ErrorCode::IoError, "operation timed out: no data for " + limit);
    }
    if (opEc) {
        conn.end = IoEnd::Failed;
        httpLogger()->debug("{} failed after {:.1f}ms: {}", opLabel, elapsedMs(start), opEc.message());
        return Error(ErrorCode::IoError, opEc.message());
    }
    httpLogger()->trace("{} completed in {:.1f}ms", opLabel, elapsedMs(start));
    return {};
}

} // namespace

// One TCP+TLS connection, kept alive across HttpsRestClient::request() calls (see the class doc comment
// for why). io_context/ssl_context are held alongside the stream that was built from them, all torn down
// together when a connection is dropped/replaced.
struct HttpsRestClient::Connection {
    asio::io_context ioc;
    asio::ssl::context sslCtx;
    // Over a plain socket, not beast::tcp_stream: timeouts come from runBounded(), and tcp_stream's own
    // per-operation timer machinery capped one connection's async I/O at ~45 MiB/s on Windows (a plain
    // socket moves the same TLS stream at 250+ MiB/s).
    beast::ssl_stream<tcp::socket> stream;

    // Answers read over this connection. A failure on one that has served requests is usually the server
    // closing an idle keep-alive connection.
    std::size_t served = 0;
    Clock::time_point lastUsed = Clock::now();
    IoEnd end = IoEnd::Done;     // of the last operation
    bool answerStarted = false;  // the server has sent some of the answer to the last request
    bool keepAlive = true;       // false once the server said it closes the connection after its answer

    // Bytes TLS has taken from and handed to the socket so far.
    std::uint64_t bytesMoved()
    {
        SSL* ssl = stream.native_handle();
        BIO* in = SSL_get_rbio(ssl);
        BIO* out = SSL_get_wbio(ssl);
        return (in != nullptr ? BIO_number_read(in) : 0) + (out != nullptr ? BIO_number_written(out) : 0);
    }

    // Whether the server has left the connection open and silent, as it must be between two requests.
    // Anything there to read is its goodbye.
    bool usable()
    {
        if (!keepAlive || end != IoEnd::Done || !beast::get_lowest_layer(stream).is_open()) {
            return false;
        }
        tcp::socket& socket = beast::get_lowest_layer(stream);
        boost::system::error_code ec;
        socket.non_blocking(true, ec);
        if (ec) {
            return false;
        }
        char byte = 0;
        socket.receive(asio::buffer(&byte, 1), tcp::socket::message_peek, ec);
        return ec == asio::error::would_block || ec == asio::error::try_again;
    }

    // The answer to a request has been read whole.
    void answered(bool staysOpen)
    {
        ++served;
        lastUsed = Clock::now();
        keepAlive = staysOpen;
    }

    Connection(bool verifyChain, bool judgeChain)
        : sslCtx(makeSslContext(verifyChain, judgeChain)), stream(ioc, sslCtx)
    {
    }
};

HttpsRestClient::HttpsRestClient(const std::string& host, std::uint16_t port, bool verifyTlsCertificate)
    : HttpsRestClient(host, port, verifyTlsCertificate, {}) {}

HttpsRestClient::HttpsRestClient(const std::string& host, std::uint16_t port, bool verifyTlsCertificate,
                                  const std::string& pinnedThumbprint)
    : m_host{host}, m_port(port), m_verifyTlsCertificate(verifyTlsCertificate),
      m_pinnedThumbprint(normalizeThumbprint(pinnedThumbprint)) {}

// Defined here, not defaulted in the header: Connection must be a complete type for unique_ptr's
// destructor to be instantiated.
// Deliberately doesn't attempt stream_.shutdown(): a clean TLS close_notify is a nicety, not
// a correctness requirement, and attempting one on a connection that might already be in a bad state
// (the reason we're being destroyed, sometimes) risks throwing/blocking during teardown for no real
// benefit; the peer sees an abrupt close either way, same as a crashed client.
//
HttpsRestClient::~HttpsRestClient() = default;

Result<ServerCertificate> HttpsRestClient::readServerCertificate(const std::string& host, std::uint16_t port)
{
    const HttpsRestClient client(host, port, false);
    auto conn = client.connect({}, true);
    if (!conn) {
        return std::move(conn).error();
    }
    SSL* ssl = conn.value()->stream.native_handle();
    X509* cert = SSL_get_peer_certificate(ssl);
    if (cert == nullptr) {
        return Error(ErrorCode::IoError, host + " presented no TLS certificate");
    }
    ServerCertificate out;
    out.thumbprint = fingerprint(cert, EVP_sha1());
    out.subject = nameText(X509_get_subject_name(cert));
    out.issuer = nameText(X509_get_issuer_name(cert));
    out.notAfter = utcText(X509_get0_notAfter(cert));
    out.problem = certificateProblem(ssl);
    out.trusted = out.problem.empty();
    X509_free(cert);
    return out;
}

Result<std::unique_ptr<HttpsRestClient::Connection>> HttpsRestClient::connect(const std::stop_token& stop,
                                                                              bool readOnly) const
{
    const auto start = Clock::now();
    const auto connectTimeout = readOnly ? kCertificateReadTimeout : kConnectTimeout;
    httpLogger()->debug("connecting to {}:{} (verifyTls={}, pinned={})", m_host, m_port, m_verifyTlsCertificate,
                     !m_pinnedThumbprint.empty());
    try {
        const bool verifyChain = m_verifyTlsCertificate && m_pinnedThumbprint.empty();
        auto conn = std::make_unique<Connection>(verifyChain, readOnly);

        if (!SSL_set_tlsext_host_name(conn->stream.native_handle(), m_host.c_str())) {
            httpLogger()->warn("failed to set TLS SNI hostname for {}", m_host);
            return makeIoError(m_host, 0, "failed to set TLS SNI hostname");
        }
        if ((verifyChain || readOnly) && !expectHostName(conn->stream.native_handle(), m_host)) {
            httpLogger()->warn("failed to set the expected TLS host name for {}", m_host);
            return makeIoError(m_host, 0, "failed to set the expected TLS host name");
        }

        tcp::resolver resolver(conn->ioc);
        boost::system::error_code resolveEc;
        const auto endpoints = resolver.resolve(m_host, std::to_string(m_port), resolveEc);
        if (resolveEc) {
            httpLogger()->warn("DNS resolve failed for {}:{}: {}", m_host, m_port, resolveEc.message());
            return makeIoError(m_host, 0, "DNS resolve failed: " + resolveEc.message());
        }
        httpLogger()->trace("resolved {}:{} to {} endpoint(s)", m_host, m_port, std::distance(endpoints.begin(), endpoints.end()));

        if (auto result = runBounded(*conn, connectTimeout, stop, "TCP connect", [&](auto handler) {
                asio::async_connect(beast::get_lowest_layer(conn->stream), endpoints,
                                    [handler = std::move(handler)](const beast::error_code& ec, const tcp::endpoint&) {
                                        handler(ec);
                                    });
            });
            !result.ok()) {
            if (result.code() == ErrorCode::Cancelled) {
                return stoppedError(m_host);
            }
            httpLogger()->warn("TCP connect to {}:{} failed: {}", m_host, m_port, result.toString());
            return makeIoError(m_host, 0, "connect: " + result.toString());
        }

        if (auto result = runBounded(*conn, connectTimeout, stop, "TLS handshake", [&](auto handler) {
                conn->stream.async_handshake(asio::ssl::stream_base::client, std::move(handler));
            });
            !result.ok()) {
            if (result.code() == ErrorCode::Cancelled) {
                return stoppedError(m_host);
            }
            std::string reason = result.toString();
            if (const std::string problem = certificateProblem(conn->stream.native_handle());
                verifyChain && !problem.empty()) {
                reason += ": " + problem;
            }
            httpLogger()->warn("TLS handshake with {}:{} failed: {}", m_host, m_port, reason);
            return makeIoError(m_host, 0, "TLS handshake: " + reason);
        }

        if (!m_pinnedThumbprint.empty()) {
            X509* peerCert = SSL_get_peer_certificate(conn->stream.native_handle());
            if (peerCert == nullptr) {
                httpLogger()->warn("TLS thumbprint pinning failed for {}: no peer certificate presented", m_host);
                return Error(ErrorCode::IoError, "TLS thumbprint pinning failed: " + m_host +
                                                      " presented no peer certificate");
            }
            // Compared in the pinned form, without separators.
            const std::string actual = normalizeThumbprint(
                fingerprint(peerCert, m_pinnedThumbprint.size() == 64 ? EVP_sha256() : EVP_sha1()));
            X509_free(peerCert);
            if (actual != m_pinnedThumbprint) {
                httpLogger()->warn("TLS thumbprint mismatch for {}: expected {}, got {}", m_host, m_pinnedThumbprint, actual);
                return Error(ErrorCode::IoError, "TLS thumbprint mismatch for " + m_host + ": expected " +
                                                      m_pinnedThumbprint + ", got " + actual);
            }
        }

        httpLogger()->info("connected to {}:{} in {:.1f}ms", m_host, m_port, elapsedMs(start));
        return conn;
    } catch (const std::exception& e) {
        httpLogger()->warn("HTTPS connect to {}:{} failed: {}", m_host, m_port, e.what());
        return makeIoError(m_host, 0, std::string("HTTPS connect failed: ") + e.what());
    }
}

Result<HttpResponse> HttpsRestClient::requestOnce(Connection& conn, HttpMethod method, const std::string& target,
                                                   const std::vector<HttpHeader>& headers, std::string_view body,
                                                   const RequestOptions& options) const
{
    const std::stop_token& stop = options.stopToken;
    const auto start = Clock::now();
    httpLogger()->debug("-> {} {} ({} byte body)", methodName(method), redactNfcUrl(target), body.size());
    try {
        auto req = std::make_shared<http::request<http::span_body<const char>>>(toBeastVerb(method), target, 11);
        req->set(http::field::host, m_host);
        req->set(http::field::user_agent, m_userAgent);
        for (const auto& header : headers) {
            req->set(header.name, header.value);
        }
        // A POST, PUT or DELETE without a body still says Content-Length: 0: some servers (http.sys) answer 411 to
        // one that does not.
        if (!body.empty() || method != HttpMethod::Get) {
            req->body() = {body.data(), body.size()}; // the caller's bytes, which outlive the request
            req->content_length(body.size());
        }

        if (auto result = runBounded(conn, options.timeout, stop, "HTTPS write", [&](auto handler) {
                http::async_write(conn.stream, *req, [req, handler = std::move(handler)](
                                                          const beast::error_code& ec, std::size_t) { handler(ec); });
            });
            !result.ok()) {
            logRequestFailure(conn.served > 0, "HTTPS write to", m_host + redactNfcUrl(target), result);
            return ioFailure(m_host, "HTTPS write: ", result);
        }

        // A plain http::response<string_body> read via the free async_read overload is stuck with
        // Beast's built-in 8MB response body_limit, with no way to raise it: fine for the small JSON
        // REST bodies this client was written for, but VmwareSoapDisk's ranged-GET disk reads (chunk
        // size configurable, 32MB by default) blow right through it and fail with "body limit exceeded".
        // Using an explicit response_parser instead exposes body_limit() to override.
        //
        auto buffer = std::make_shared<beast::flat_buffer>();
        auto parser = std::make_shared<http::response_parser<http::string_body>>();
        // trusted endpoint (the caller-supplied vCenter/ESXi host); response size is already bounded by
        // the Range we asked for
        parser->body_limit(boost::none);
        if (auto result = runBounded(conn, options.timeout, stop, "HTTPS read", [&](auto handler) {
                http::async_read(conn.stream, *buffer, *parser,
                                  [buffer, parser, handler = std::move(handler)](const beast::error_code& ec,
                                                                                  std::size_t) { handler(ec); });
            });
            !result.ok()) {
            conn.answerStarted = parser->got_some();
            logRequestFailure(conn.served > 0, "HTTPS read from", m_host + redactNfcUrl(target), result);
            return ioFailure(m_host, "HTTPS read: ", result);
        }

        // Deliberately no stream shutdown here; see the class doc comment: this connection stays open
        // for the next request().

        auto res = parser->release();
        conn.answered(res.keep_alive());
        HttpResponse response;
        response.status = res.result_int();
        response.body = std::move(res.body());
        response.headers.reserve(std::distance(res.begin(), res.end()));
        for (const auto& field : res) {
            response.headers.push_back({std::string(field.name_string()), std::string(field.value())});
        }
        httpLogger()->debug("<- {} {} ({} bytes) in {:.1f}ms", response.status, redactNfcUrl(target), response.body.size(),
                         elapsedMs(start));
        return response;
    } catch (const std::exception& e) {
        httpLogger()->warn("HTTPS request {} {} failed: {}", methodName(method), redactNfcUrl(target), e.what());
        return makeIoError(m_host, 0, std::string("HTTPS request failed: ") + e.what());
    }
}

Result<HttpResponse> HttpsRestClient::request(HttpMethod method, const std::string& target,
                                               const std::vector<HttpHeader>& headers, std::string_view body) const
{
    RequestOptions options;
    options.repeatable = method != HttpMethod::Post;
    options.stopToken = m_stopToken;
    return request(method, target, headers, body, options);
}

Result<HttpResponse> HttpsRestClient::request(HttpMethod method, const std::string& target,
                                               const std::vector<HttpHeader>& headers, std::string_view body,
                                               const RequestOptions& options) const
{
    return overConnection(options.repeatable, options.stopToken, [&](Connection& conn) {
        return requestOnce(conn, method, target, headers, body, options);
    });
}

template <typename Send>
Result<HttpResponse> HttpsRestClient::overConnection(bool repeatable, const std::stop_token& stop, Send&& send) const
{
    for (bool again = false;; again = true) {
        if (Error unavailable = readyConnection(repeatable, stop); !unavailable.ok()) {
            return unavailable;
        }
        Connection& conn = *m_connection;
        const bool reused = conn.served > 0;
        conn.answerStarted = false;
        auto result = send(conn);
        if (result) {
            return result;
        }
        // Sent once more only when the server closed a connection that had been idle, before any answer, and the
        // request may reach it twice: it could have been carried out before the connection went. A timeout is never
        // that case, since the server may still be at work on the request.
        const bool sendAgain = !again && reused && repeatable && conn.end == IoEnd::Failed && !conn.answerStarted;
        m_connection.reset();
        if (!sendAgain) {
            if (reused && result.error().code() != ErrorCode::Cancelled) {
                httpLogger()->warn("request to {}:{} failed: {}", m_host, m_port, result.error().toString());
            }
            return result;
        }
        httpLogger()->info("{}:{} closed the connection ({}), sending the request again on a new one", m_host, m_port,
                           result.error().toString());
    }
}

Error HttpsRestClient::readyConnection(bool repeatable, const std::stop_token& stop) const
{
    if (m_connection) {
        const auto idle = Clock::now() - m_connection->lastUsed;
        if (!m_connection->usable() || (!repeatable && idle > kMaxIdleBeforeUnrepeatable)) {
            httpLogger()->debug("connection to {}:{} was closed or idle for {:.0f}s, opening a new one", m_host, m_port,
                                std::chrono::duration<double>(idle).count());
            m_connection.reset();
        }
    }
    if (!m_connection) {
        auto connected = connect(stop);
        if (!connected) {
            return std::move(connected).error();
        }
        m_connection = std::move(connected).value();
    }
    return {};
}

Result<HttpResponse> HttpsRestClient::requestOnceFile(Connection& conn, const std::string& target,
                                                        const std::vector<HttpHeader>& headers,
                                                        const std::string& localFilePath,
                                                        std::chrono::seconds timeout) const
{
    const auto start = Clock::now();
    const std::stop_token& stop = m_stopToken;
    try {
        beast::error_code fileEc;
        http::file_body::value_type fileBody;
        fileBody.open(localFilePath.c_str(), beast::file_mode::scan, fileEc);
        if (fileEc) {
            return Error(ErrorCode::IoError, "failed to open '" + localFilePath + "' for upload: " + fileEc.message());
        }
        const auto fileSize = fileBody.size();
        httpLogger()->debug("-> PUT {} ({} byte file body from {})", redactNfcUrl(target), fileSize, localFilePath);

        auto req = std::make_shared<http::request<http::file_body>>(http::verb::put, target, 11, std::move(fileBody));
        req->set(http::field::host, m_host);
        req->set(http::field::user_agent, m_userAgent);
        for (const auto& header : headers) {
            req->set(header.name, header.value);
        }
        req->prepare_payload();

        if (auto result = runBounded(conn, timeout, stop, "HTTPS file PUT write", [&](auto handler) {
                http::async_write(conn.stream, *req, [req, handler = std::move(handler)](
                                                          const beast::error_code& ec, std::size_t) { handler(ec); });
            });
            !result.ok()) {
            httpLogger()->warn("HTTPS file PUT write to {}{} failed: {}", m_host, redactNfcUrl(target), result.toString());
            return ioFailure(m_host, "HTTPS write: ", result);
        }

        auto buffer = std::make_shared<beast::flat_buffer>();
        auto parser = std::make_shared<http::response_parser<http::string_body>>();
        // trusted endpoint; response is just a status/error body, not disk data
        parser->body_limit(boost::none);
        if (auto result = runBounded(conn, timeout, stop, "HTTPS file PUT read", [&](auto handler) {
                http::async_read(conn.stream, *buffer, *parser,
                                  [buffer, parser, handler = std::move(handler)](const beast::error_code& ec,
                                                                                  std::size_t) { handler(ec); });
            });
            !result.ok()) {
            conn.answerStarted = parser->got_some();
            httpLogger()->warn("HTTPS file PUT read from {}{} failed: {}", m_host, redactNfcUrl(target), result.toString());
            return ioFailure(m_host, "HTTPS read: ", result);
        }

        // Deliberately no stream shutdown here; see the class doc comment: this connection stays open
        // for the next request().

        auto res = parser->release();
        conn.answered(res.keep_alive());
        HttpResponse response;
        response.status = res.result_int();
        response.body = std::move(res.body());
        response.headers.reserve(std::distance(res.begin(), res.end()));
        for (const auto& field : res) {
            response.headers.push_back({std::string(field.name_string()), std::string(field.value())});
        }
        httpLogger()->debug("<- {} {} ({} bytes) in {:.1f}ms", response.status, redactNfcUrl(target), response.body.size(),
                         elapsedMs(start));
        return response;
    } catch (const std::exception& e) {
        httpLogger()->warn("HTTPS file PUT {} failed: {}", redactNfcUrl(target), e.what());
        return makeIoError(m_host, 0, std::string("HTTPS file PUT failed: ") + e.what());
    }
}

Result<HttpResponse> HttpsRestClient::requestPutFile(const std::string& target, const std::vector<HttpHeader>& headers,
                                                        const std::string& localFilePath,
                                                        std::chrono::seconds timeout) const
{
    return overConnection(true, m_stopToken, [&](Connection& conn) {
        return requestOnceFile(conn, target, headers, localFilePath, timeout);
    });
}

Result<HttpResponse> HttpsRestClient::requestOnceStream(Connection& conn, HttpMethod method, const std::string& target,
                                                          const std::vector<HttpHeader>& headers,
                                                          const HttpBodyChunkProducer& producer,
                                                          std::chrono::seconds timeout,
                                                          std::optional<std::uint64_t> contentLength) const
{
    const auto start = Clock::now();
    const std::stop_token& stop = m_stopToken;
    httpLogger()->debug("-> {} {} ({} stream body, no local staging)", methodName(method), redactNfcUrl(target),
                     contentLength ? "Content-Length " + std::to_string(*contentLength) : std::string("chunked"));
    try {
        http::request<http::buffer_body> req{toBeastVerb(method), target, 11};
        req.set(http::field::host, m_host);
        req.set(http::field::user_agent, m_userAgent);
        for (const auto& header : headers) {
            req.set(header.name, header.value);
        }
        // See requestPutStream's doc comment: chunked encoding was tried first and confirmed live to not
        // be universally accepted, so a caller that can precompute the exact total passes it here
        // instead, getting a plain Content-Length request with no Transfer-Encoding header at all.
        if (contentLength) {
            req.content_length(*contentLength);
        } else {
            req.chunked(true);
        }
        req.body().data = nullptr;
        req.body().size = 0;
        req.body().more = true; // there IS a body coming, just not fetched yet

        http::request_serializer<http::buffer_body> sr{req};

        // Kept alive across write_some calls: buffer_body's writer only points at these bytes, it
        // doesn't own/copy them, so this must outlive every write that references it.
        std::vector<std::byte> currentChunk;
        beast::error_code lastWriteEc; // default-constructed = success

        while (!sr.is_done()) {
            if (lastWriteEc == http::error::need_buffer) {
                auto chunk = producer();
                if (!chunk) {
                    return std::move(chunk).error();
                }
                currentChunk = std::move(chunk).value();
                if (currentChunk.empty()) {
                    req.body().data = nullptr;
                    req.body().size = 0;
                    req.body().more = false; // signals true end-of-body, not "need more"
                } else {
                    req.body().data = currentChunk.data();
                    req.body().size = currentChunk.size();
                    req.body().more = true;
                }
            } else if (lastWriteEc) {
                httpLogger()->warn("HTTPS streamed {} write to {}{} failed: {}", methodName(method), m_host, redactNfcUrl(target), lastWriteEc.message());
                return makeIoError(m_host, 0, "HTTPS write: " + lastWriteEc.message());
            }

            if (auto result = runBounded(conn, timeout, stop, "HTTPS streamed upload write",
                    [&](auto handler) {
                        http::async_write_some(conn.stream, sr,
                                                [handler = std::move(handler), &lastWriteEc](beast::error_code ec,
                                                                                              std::size_t) mutable {
                                                    lastWriteEc = ec;
                                                    if (ec == http::error::need_buffer) {
                                                        // not a real failure: see the loop above
                                                        ec = {};
                                                    }
                                                    handler(ec);
                                                });
                    });
                !result.ok()) {
                // A real transport-level failure (not need_buffer, which never reaches here since it's
                // translated to success above).
                httpLogger()->warn("HTTPS streamed {} write to {}{} failed: {}", methodName(method), m_host, redactNfcUrl(target), result.toString());
                return ioFailure(m_host, "HTTPS write: ", result);
            }
        }

        auto buffer = std::make_shared<beast::flat_buffer>();
        auto parser = std::make_shared<http::response_parser<http::string_body>>();
        parser->body_limit(boost::none); // trusted endpoint; response is just a status/error body
        if (auto result = runBounded(conn, timeout, stop, "HTTPS streamed upload read", [&](auto handler) {
                http::async_read(conn.stream, *buffer, *parser,
                                  [buffer, parser, handler = std::move(handler)](const beast::error_code& ec,
                                                                                  std::size_t) { handler(ec); });
            });
            !result.ok()) {
            httpLogger()->warn("HTTPS streamed {} read from {}{} failed: {}", methodName(method), m_host, redactNfcUrl(target), result.toString());
            return ioFailure(m_host, "HTTPS read: ", result);
        }

        // Deliberately no stream shutdown here; see the class doc comment: this connection stays open
        // for the next request().

        auto res = parser->release();
        conn.answered(res.keep_alive());
        HttpResponse response;
        response.status = res.result_int();
        response.body = std::move(res.body());
        response.headers.reserve(std::distance(res.begin(), res.end()));
        for (const auto& field : res) {
            response.headers.push_back({std::string(field.name_string()), std::string(field.value())});
        }
        httpLogger()->debug("<- {} {} ({} bytes) in {:.1f}ms", response.status, redactNfcUrl(target), response.body.size(),
                         elapsedMs(start));
        return response;
    } catch (const std::exception& e) {
        httpLogger()->warn("HTTPS streamed {} {} failed: {}", methodName(method), redactNfcUrl(target), e.what());
        return makeIoError(m_host, 0, std::string("HTTPS streamed upload failed: ") + e.what());
    }
}

Result<HttpResponse> HttpsRestClient::requestPutStream(const std::string& target,
                                                          const std::vector<HttpHeader>& headers,
                                                          HttpBodyChunkProducer producer, std::chrono::seconds timeout,
                                                          std::optional<std::uint64_t> contentLength) const
{
    return requestStream(HttpMethod::Put, target, headers, std::move(producer), timeout, contentLength);
}

Result<HttpResponse> HttpsRestClient::requestPostStream(const std::string& target,
                                                           const std::vector<HttpHeader>& headers,
                                                           HttpBodyChunkProducer producer, std::chrono::seconds timeout,
                                                           std::optional<std::uint64_t> contentLength) const
{
    return requestStream(HttpMethod::Post, target, headers, std::move(producer), timeout, contentLength);
}

Result<HttpResponse> HttpsRestClient::requestStream(HttpMethod method, const std::string& target,
                                                       const std::vector<HttpHeader>& headers,
                                                       HttpBodyChunkProducer producer, std::chrono::seconds timeout,
                                                       std::optional<std::uint64_t> contentLength) const
{
    // Deliberately no "retry on a fresh connection if the reused one turned out to be dead" fallback,
    // unlike request()/requestPutFile(): `producer` is a one-shot, non-replayable
    // stream (it drains a queue fed by whatever's generating the upload bytes), and a failure partway
    // through this method's write loop may already have pulled and discarded some of it; silently
    // retrying from a fresh connection would call `producer` again from wherever it now is, not from
    // the start, corrupting the upload rather than resending it.
    // A single connection attempt (reusing one already open, or establishing one fresh) means a failure
    // here is always reported as-is; the caller decides whether/how to retry the whole upload with
    // a fresh producer.
    //
    if (Error unavailable = readyConnection(false, m_stopToken); !unavailable.ok()) {
        return unavailable;
    }
    auto result = requestOnceStream(*m_connection, method, target, headers, producer, timeout, contentLength);
    if (!result) {
        // Whatever state this connection is in now, it's not safe to reuse for the next call regardless
        // of what that call turns out to be.
        m_connection.reset();
    }
    return result;
}

Result<HttpResponse> HttpsRestClient::requestGetStream(const std::string& target,
                                                       const std::vector<HttpHeader>& headers,
                                                       const HttpBodyChunkConsumer& consumer,
                                                       std::chrono::seconds timeout) const
{
    // A connection of its own: a consumer that stops early leaves the rest of the body unread on it.
    const std::stop_token& stop = m_stopToken;
    auto connectResult = connect(stop);
    if (!connectResult) {
        return std::move(connectResult).error();
    }
    Connection& conn = *connectResult.value();

    const auto start = Clock::now();
    httpLogger()->debug("-> GET {} (streamed)", redactNfcUrl(target));
    try {
        http::request<http::empty_body> req(http::verb::get, target, 11);
        req.set(http::field::host, m_host);
        req.set(http::field::user_agent, m_userAgent);
        for (const auto& header : headers) {
            req.set(header.name, header.value);
        }
        if (auto result = runBounded(conn, RequestOptions{}.timeout, stop, "HTTPS write", [&](auto handler) {
                http::async_write(conn.stream, req, [handler = std::move(handler)](const beast::error_code& ec,
                                                                                   std::size_t) { handler(ec); });
            });
            !result.ok()) {
            return ioFailure(m_host, "HTTPS write: ", result);
        }

        beast::flat_buffer buffer;
        http::response_parser<http::buffer_body> parser;
        parser.body_limit(boost::none);
        if (auto result = runBounded(conn, timeout, stop, "HTTPS read header", [&](auto handler) {
                http::async_read_header(conn.stream, buffer, parser,
                                        [handler = std::move(handler)](const beast::error_code& ec, std::size_t) {
                                            handler(ec);
                                        });
            });
            !result.ok()) {
            return ioFailure(m_host, "HTTPS read: ", result);
        }

        HttpResponse response;
        response.status = parser.get().result_int();
        for (const auto& field : parser.get()) {
            response.headers.push_back({std::string(field.name_string()), std::string(field.value())});
        }
        const bool streamed = response.status >= 200 && response.status < 300;

        std::vector<std::byte> chunk(1 << 20);
        std::uint64_t total = 0;
        while (!parser.is_done()) {
            parser.get().body().data = chunk.data();
            parser.get().body().size = chunk.size();
            if (auto result = runBounded(conn, timeout, stop, "HTTPS read body", [&](auto handler) {
                    http::async_read(conn.stream, buffer, parser,
                                     [handler = std::move(handler)](const beast::error_code& ec, std::size_t) {
                                         // need_buffer only means the chunk is full.
                                         handler(ec == http::error::need_buffer ? beast::error_code{} : ec);
                                     });
                });
                !result.ok()) {
                return ioFailure(m_host, "HTTPS read: ", result);
            }
            const std::size_t filled = chunk.size() - parser.get().body().size;
            total += filled;
            if (filled == 0) {
                continue;
            }
            if (!streamed) {
                // An error page: kept, within reason, for the caller's message.
                if (response.body.size() < 64 * 1024) {
                    response.body.append(reinterpret_cast<const char*>(chunk.data()), filled);
                }
                continue;
            }
            if (Error consumed = consumer(std::span<const std::byte>(chunk.data(), filled)); !consumed.ok()) {
                httpLogger()->debug("GET {} stopped by its consumer after {} bytes", redactNfcUrl(target), total);
                return consumed;
            }
        }
        httpLogger()->debug("<- {} {} ({} bytes streamed) in {:.1f}ms", response.status, redactNfcUrl(target), total,
                            elapsedMs(start));
        return response;
    } catch (const std::exception& e) {
        httpLogger()->warn("HTTPS streamed GET {} failed: {}", redactNfcUrl(target), e.what());
        return makeIoError(m_host, 0, std::string("HTTPS streamed GET failed: ") + e.what());
    }
}

} // namespace VSphereSoap::Vim
