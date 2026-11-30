// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)
//
// Parallel read-ahead of a disk read through ranged requests

#include "RangeReadAhead.hpp"

#include <algorithm>
#include <cstring>
#include <string>
#include <utility>

namespace VSphereSoap::Detail {

namespace {
RangeReadAhead::Options normalized(RangeReadAhead::Options options)
{
    if (options.windowBytes == 0) {
        options.windowBytes = RangeReadAhead::Options{}.windowBytes;
    }
    options.windowsAhead = std::max(0, options.windowsAhead);
    options.growAfterWindows = std::max(1, options.growAfterWindows);
    return options;
}
} // namespace

RangeReadAhead::RangeReadAhead(std::uint64_t size, Options options, std::vector<Fetch> fetchers, KnownZero knownZero)
    : m_size(size), m_options(normalized(options)), m_knownZero(std::move(knownZero))
{
    m_maxConcurrency = static_cast<int>(fetchers.size());
    m_stats.concurrency = std::max(1, m_maxConcurrency / 2);
    m_stats.minConcurrency = m_stats.concurrency;
    for (auto& fetch : fetchers) {
        m_workers.emplace_back([this, f = std::move(fetch)]() mutable { worker(std::move(f)); });
    }
}

RangeReadAhead::~RangeReadAhead()
{
    {
        std::lock_guard lock(m_mutex);
        m_stopping = true;
        m_queue.clear();
    }
    m_cv.notify_all();
    for (auto& t : m_workers) {
        t.join();
    }
}

void RangeReadAhead::schedule(std::uint64_t windowStart)
{
    if (windowStart >= m_size || m_windows.count(windowStart) != 0) {
        return;
    }
    Window& w = m_windows[windowStart];
    const std::uint64_t len = std::min(m_options.windowBytes, m_size - windowStart);
    if (m_knownZero && m_knownZero(windowStart, len)) {
        w.done = true;
        w.zero = true;
        m_stats.zeroBytes += len;
        return;
    }
    m_queue.push_back(windowStart);
    m_cv.notify_one();
}

void RangeReadAhead::worker(Fetch fetch)
{
    for (;;) {
        std::uint64_t start = 0;
        {
            std::unique_lock lock(m_mutex);
            m_cv.wait(lock, [&] { return m_stopping || (!m_queue.empty() && m_active < m_stats.concurrency); });
            if (m_stopping) {
                return;
            }
            start = m_queue.front();
            m_queue.pop_front();
            ++m_active;
        }
        const std::uint64_t len = std::min(m_options.windowBytes, m_size - start);
        std::vector<std::byte> data(static_cast<std::size_t>(len));
        bool busyHere = false;
        Result<std::uint64_t> got = fetch(start, data, [&] {
            busyHere = true;
            serverBusy();
        });

        std::lock_guard lock(m_mutex);
        --m_active;
        if (got && !busyHere && ++m_cleanWindows >= m_options.growAfterWindows &&
            m_stats.concurrency < m_maxConcurrency) {
            ++m_stats.concurrency;
            m_cleanWindows = 0;
        }
        m_cv.notify_all(); // a slot is free, and maybe one more
        auto it = m_windows.find(start);
        if (it == m_windows.end()) {
            continue; // dropped while it was being fetched
        }
        Window& w = it->second;
        w.done = true;
        if (!got) {
            w.error = std::move(got).error();
        } else if (got.value() != len) {
            w.error = Error(ErrorCode::IoError, "read " + std::to_string(got.value()) + " of " + std::to_string(len) +
                                                    " bytes at offset " + std::to_string(start));
        } else {
            m_stats.fetchedBytes += len;
            w.data = std::move(data);
        }
        m_cv.notify_all();
    }
}

Result<std::uint64_t> RangeReadAhead::readAt(std::uint64_t offset, std::span<std::byte> out)
{
    if (out.empty() || offset >= m_size) {
        return std::uint64_t{0};
    }
    if (m_workers.empty()) {
        return Error(ErrorCode::InvalidArgument, "RangeReadAhead has no fetchers");
    }
    const std::uint64_t want = std::min<std::uint64_t>(out.size(), m_size - offset);
    const std::uint64_t windowBytes = m_options.windowBytes;
    std::uint64_t done = 0;
    std::unique_lock lock(m_mutex);
    while (done < want) {
        const std::uint64_t pos = offset + done;
        const std::uint64_t windowStart = pos / windowBytes * windowBytes;
        for (int i = 0; i <= m_options.windowsAhead; ++i) {
            schedule(windowStart + static_cast<std::uint64_t>(i) * windowBytes);
        }
        // Windows behind the reader are no longer needed; those still in flight go once they land.
        while (!m_windows.empty() && m_windows.begin()->first < windowStart && m_windows.begin()->second.done) {
            m_windows.erase(m_windows.begin());
        }
        if (!m_windows.at(windowStart).done) {
            const auto t0 = std::chrono::steady_clock::now();
            m_cv.wait(lock, [&] { return m_windows.at(windowStart).done; });
            m_stats.waited += std::chrono::steady_clock::now() - t0;
        }
        Window& w = m_windows.at(windowStart);
        if (w.error) {
            Error e = std::move(*w.error);
            m_windows.erase(windowStart);
            return e;
        }
        const std::uint64_t inWindow = pos - windowStart;
        const std::uint64_t windowLen = std::min(windowBytes, m_size - windowStart);
        const std::uint64_t n = std::min(windowLen - inWindow, want - done);
        if (w.zero) {
            std::memset(out.data() + done, 0, static_cast<std::size_t>(n));
        } else {
            std::memcpy(out.data() + done, w.data.data() + inWindow, static_cast<std::size_t>(n));
        }
        done += n;
    }
    m_stats.servedBytes += done;
    return done;
}

void RangeReadAhead::serverBusy()
{
    std::lock_guard lock(m_mutex);
    ++m_stats.busyAnswers;
    m_cleanWindows = 0;
    // The fetches already running see the same overload: one cut per cooldown, not one per answer.
    const auto now = std::chrono::steady_clock::now();
    if (m_lastBusyCut.time_since_epoch().count() != 0 && now - m_lastBusyCut < m_options.busyCooldown) {
        return;
    }
    m_lastBusyCut = now;
    m_stats.concurrency = std::max(1, m_stats.concurrency / 2);
    m_stats.minConcurrency = std::min(m_stats.minConcurrency, m_stats.concurrency);
}

RangeReadAhead::Stats RangeReadAhead::stats()
{
    std::lock_guard lock(m_mutex);
    return m_stats;
}

} // namespace VSphereSoap::Detail
