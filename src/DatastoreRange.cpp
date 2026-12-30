// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)

// Ranged reads of a disk's flat file over the datastore's HTTPS access

#include "DatastoreRange.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <utility>
#include <vector>

#include "SoapLog.hpp"
#include "StopWait.hpp"
#include "vsphere-soap/Error.hpp"

namespace VSphereSoap::Detail {

using Vim::HttpHeader;
using Vim::HttpMethod;

namespace {
constexpr int kMaxRangeAttempts = 8;
// A read that the server is answering while it ends the session gets a 404. That can be before the session is seen to
// have ended, so the range is read again even with a live session.
constexpr int kNotFoundRepeats = 2;
constexpr std::chrono::milliseconds kNotFoundWait{1000};
} // namespace

Result<std::uint64_t> getRange(Vim::IHttpTransport& transport, const std::string& target, Vim::VimSession& session,
                               std::uint64_t offset, std::span<std::byte> out,
                               const RangeReadAhead::ServerBusy& busy, const std::stop_token& stop)
{
    const std::uint64_t want = out.size();
    const std::uint64_t endInclusive = offset + want - 1;
    const HttpHeader range{"Range", "bytes=" + std::to_string(offset) + "-" + std::to_string(endInclusive)};
    std::string cookie = session.sessionCookie();
    // 0.25, 0.5, 1, 2, 4, 8, 8 s between the attempts.
    auto backoff = [](int attempt) {
        return std::chrono::milliseconds(std::min(8000, 250 << std::min(attempt - 1, 5)));
    };

    int notFound = 0;
    for (int attempt = 1; attempt <= kMaxRangeAttempts; ++attempt) {
        std::vector<HttpHeader> headers{range};
        if (!cookie.empty()) {
            headers.push_back({"Cookie", cookie});
        }
        auto responseResult = transport.request(HttpMethod::Get, target, headers, {});
        if (!responseResult) {
            logger()->debug("readAt offset={} len={} attempt {}/{} failed: {}", offset, want, attempt,
                             kMaxRangeAttempts, responseResult.error().toString());
            if (attempt == kMaxRangeAttempts || responseResult.error().code() == ErrorCode::Cancelled) {
                return std::move(responseResult).error();
            }
            busy();
            if (!sleepUnlessStopped(backoff(attempt), stop)) {
                return Error(ErrorCode::Cancelled, "stopped while reading " + target);
            }
            continue;
        }

        const auto& response = responseResult.value();
        if (response.status == 206) {
            if (response.body.size() != want) {
                return Error(ErrorCode::IoError, "datastore GET " + target + " returned " +
                                                      std::to_string(response.body.size()) + " bytes, expected " +
                                                      std::to_string(want));
            }
            std::memcpy(out.data(), response.body.data(), want);
            return want;
        }
        if (response.status >= 500 && response.status < 600 && attempt < kMaxRangeAttempts) {
            logger()->debug("readAt offset={} len={} attempt {}/{} got HTTP {} ({}), retrying", offset, want, attempt,
                             kMaxRangeAttempts, response.status, response.body.substr(0, 300));
            busy();
            if (!sleepUnlessStopped(backoff(attempt), stop)) {
                return Error(ErrorCode::Cancelled, "stopped while reading " + target);
            }
            continue;
        }
        if ((response.status == 401 || response.status == 404) && attempt < kMaxRangeAttempts) {
            Result<std::string> renewed = session.renewCookie(cookie);
            if (!renewed) {
                return Error(renewed.error().code(), "datastore GET " + target +
                                                         " failed: the session has ended and cannot be renewed: " +
                                                         renewed.error().message());
            }
            if (renewed.value() != cookie) {
                logger()->info("the session was renewed; reading offset {} again", offset);
                cookie = std::move(renewed).value();
                continue;
            }
            if (response.status == 404 && notFound < kNotFoundRepeats) {
                ++notFound;
                logger()->debug("readAt offset={} len={} got HTTP 404 with a live session, reading again", offset, want);
                if (!sleepUnlessStopped(kNotFoundWait, stop)) {
                    return Error(ErrorCode::Cancelled, "stopped while reading " + target);
                }
                continue;
            }
        }
        logger()->warn("readAt offset={} len={} failed: HTTP {}", offset, want, response.status);
        return Error(ErrorCode::IoError,
                     "datastore GET " + target + " failed: HTTP " + std::to_string(response.status));
    }
    return Error(ErrorCode::IoError, "datastore GET " + target + " failed after " +
                                          std::to_string(kMaxRangeAttempts) + " attempts");
}

} // namespace VSphereSoap::Detail
