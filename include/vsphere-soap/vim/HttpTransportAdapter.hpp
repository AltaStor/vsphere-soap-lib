// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)

// HTTPS transport adapter over the REST client

#pragma once

// Concrete IHttpTransport backed by HttpsRestClient (Boost.Beast/Asio).
// See IHttpTransport.hpp for why this seam exists.

#include <cstdint>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>

#include "vsphere-soap/vim/HttpsRestClient.hpp"
#include "vsphere-soap/vim/IHttpTransport.hpp"

namespace VSphereSoap::Vim {

/// One connection. Threads may share it: their requests are sent one after another.
class HttpTransportAdapter final : public IHttpTransport {
public:
    HttpTransportAdapter(std::string host, std::uint16_t port, bool verifyTlsCertificate,
                          std::string pinnedThumbprint)
        : m_client(std::move(host), port, verifyTlsCertificate, std::move(pinnedThumbprint)) {}

    Result<HttpResponse> request(HttpMethod method, const std::string& target,
                                                  const std::vector<HttpHeader>& headers,
                                                  std::string body) override
    {
        const std::lock_guard lock(m_mutex);
        return m_client.request(method, target, headers, body);
    }

    Result<HttpResponse> requestPostRead(const std::string& target, const std::vector<HttpHeader>& headers,
                                         std::string body, const std::stop_token& stop) override
    {
        const std::lock_guard lock(m_mutex);
        HttpsRestClient::RequestOptions options;
        options.repeatable = true;
        options.stopToken = stop;
        return m_client.request(HttpMethod::Post, target, headers, body, options);
    }

    void setStopToken(std::stop_token token) override { m_client.setStopToken(std::move(token)); }

    Result<HttpResponse> requestPutFile(const std::string& target, const std::vector<HttpHeader>& headers,
                                                        const std::string& localFilePath,
                                                        std::chrono::seconds timeout) override
    {
        const std::lock_guard lock(m_mutex);
        return m_client.requestPutFile(target, headers, localFilePath, timeout);
    }

    Result<HttpResponse> requestPutStream(const std::string& target, const std::vector<HttpHeader>& headers,
                                                          HttpBodyChunkProducer producer, std::chrono::seconds timeout,
                                                          std::optional<std::uint64_t> contentLength) override
    {
        const std::lock_guard lock(m_mutex);
        return m_client.requestPutStream(target, headers, std::move(producer), timeout, contentLength);
    }

    Result<HttpResponse> requestPostStream(const std::string& target, const std::vector<HttpHeader>& headers,
                                                           HttpBodyChunkProducer producer, std::chrono::seconds timeout,
                                                           std::optional<std::uint64_t> contentLength) override
    {
        const std::lock_guard lock(m_mutex);
        return m_client.requestPostStream(target, headers, std::move(producer), timeout, contentLength);
    }

    Result<HttpResponse> requestGetStream(const std::string& target, const std::vector<HttpHeader>& headers,
                                          const HttpBodyChunkConsumer& consumer,
                                          std::chrono::seconds timeout) override
    {
        const std::lock_guard lock(m_mutex);
        return m_client.requestGetStream(target, headers, consumer, timeout);
    }

private:
    std::mutex m_mutex;
    VSphereSoap::Vim::HttpsRestClient m_client;
};

} // namespace VSphereSoap::Vim
