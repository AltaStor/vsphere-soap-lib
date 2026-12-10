// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)

// Internal named loggers behind the public Log sink

#pragma once

// Keeps the spdlog-shaped call sites the code was written with (logger()->warn("{} failed: {}", ...)),
// but formats through std::format and hands the line to whatever sink the consuming tool installed.
// A message below the current level is dropped before any formatting work is done.

#include <format>
#include <string>
#include <string_view>
#include <utility>

#include "vsphere-soap/Log.hpp"

namespace VSphereSoap::Detail {

class Logger {
public:
    explicit constexpr Logger(std::string_view channel) noexcept : m_channel(channel) {}

    template <typename... Args>
    void trace(std::format_string<Args...> format, Args&&... args) const
    {
        write(Log::Level::Trace, format, std::forward<Args>(args)...);
    }

    template <typename... Args>
    void debug(std::format_string<Args...> format, Args&&... args) const
    {
        write(Log::Level::Debug, format, std::forward<Args>(args)...);
    }

    template <typename... Args>
    void info(std::format_string<Args...> format, Args&&... args) const
    {
        write(Log::Level::Info, format, std::forward<Args>(args)...);
    }

    template <typename... Args>
    void warn(std::format_string<Args...> format, Args&&... args) const
    {
        write(Log::Level::Warn, format, std::forward<Args>(args)...);
    }

    template <typename... Args>
    void error(std::format_string<Args...> format, Args&&... args) const
    {
        write(Log::Level::Error, format, std::forward<Args>(args)...);
    }

    bool enabled(Log::Level level) const noexcept;

private:
    template <typename... Args>
    void write(Log::Level level, std::format_string<Args...> format, Args&&... args) const
    {
        if (enabled(level)) {
            emit(level, std::format(format, std::forward<Args>(args)...));
        }
    }

    void emit(Log::Level level, std::string_view message) const;

    std::string_view m_channel;
};

/// The vSphere API calls: sessions, inventory, snapshots, leases, uploads.
inline const Logger* logger()
{
    static constexpr Logger instance("soap");
    return &instance;
}

/// The HTTPS transport: connects, TLS handshakes, request timings.
inline const Logger* httpLogger()
{
    static constexpr Logger instance("http");
    return &instance;
}

/// `url` (or a request target) with the lease ticket of an NFC upload/download URL replaced by "***":
/// "https://h/ha-nfc/52a1.../vm-0.vmdk" -> "https://h/ha-nfc/***/vm-0.vmdk", the same for "/nfc/".
/// While its lease runs, such a URL lets anyone who has it write into the VM being imported, without
/// credentials, so it is never logged whole. Anything else is returned as it is.
inline std::string redactNfcUrl(std::string_view url)
{
    std::string out(url);
    for (const std::string_view marker : {std::string_view("/ha-nfc/"), std::string_view("/nfc/")}) {
        std::size_t pos = 0;
        while ((pos = out.find(marker, pos)) != std::string::npos) {
            const std::size_t start = pos + marker.size();
            const std::size_t end = out.find('/', start);
            if (end == std::string::npos || end == start) {
                break;
            }
            out.replace(start, end - start, "***");
            pos = start + 3;
        }
    }
    return out;
}

} // namespace VSphereSoap::Detail
