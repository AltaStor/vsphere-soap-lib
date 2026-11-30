// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)
//
// Parallel read-ahead of a disk read through ranged requests

#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <vector>

#include "vsphere-soap/Result.hpp"

namespace VSphereSoap::Detail {

/// Serves reads of a disk from fixed-size windows that worker threads fetch ahead of the reader, each on its
/// own connection, so the transfer is not one request-response round trip after another.
///
/// readAt() fetches the window it needs and the next `windowsAhead`, and returns once its own windows are in;
/// the reader is expected to move forward, but any order works (windows behind the reader are dropped).
/// A window that `knownZero` reports as holding only zeros is never fetched.
///
/// How many fetches run at once adapts to the server: it starts at half the workers, halves (at most once per
/// `busyCooldown`, never below 1) whenever a fetcher reports the server busy, and grows by one after every
/// `growAfterWindows` windows fetched without that, up to the number of workers. vCenter's datastore proxy
/// answers an empty HTTP 500 when the host behind it is overloaded, and how much it takes varies, so no fixed
/// number of connections is both fast and safe.
///
/// readAt() is meant for one thread; the workers are internal.
///
class RangeReadAhead {
public:
    /// Called by a fetcher each time the server shows it is overloaded (an HTTP 5xx, a dropped connection),
    /// before it waits and retries.
    using ServerBusy = std::function<void()>;
    /// Reads exactly `out.size()` bytes at `offset`, or fails. Called on a worker thread; each worker has its
    /// own, so a fetcher needs no locking.
    using Fetch =
        std::function<Result<std::uint64_t>(std::uint64_t offset, std::span<std::byte> out, const ServerBusy& busy)>;
    /// True when `[offset, offset + length)` is known to hold only zeros without reading it.
    using KnownZero = std::function<bool(std::uint64_t offset, std::uint64_t length)>;

    struct Options {
        std::uint64_t windowBytes = 8ull * 1024 * 1024;
        int windowsAhead = 16;
        int growAfterWindows = 8;
        std::chrono::milliseconds busyCooldown{1000};
    };

    /// Starts one worker per fetcher.
    RangeReadAhead(std::uint64_t size, Options options, std::vector<Fetch> fetchers, KnownZero knownZero = {});
    ~RangeReadAhead();

    RangeReadAhead(const RangeReadAhead&) = delete;
    RangeReadAhead& operator=(const RangeReadAhead&) = delete;

    /// Reads up to `out.size()` bytes at `offset` (fewer only at the end of the disk). A window's fetch error is
    /// returned to the read that needs that window; the window is then dropped, so reading it again refetches.
    Result<std::uint64_t> readAt(std::uint64_t offset, std::span<std::byte> out);

    /// What crossed the network, what was skipped as known zeros, how long readAt() waited for it, and how the
    /// server's load shaped the number of fetches at once.
    struct Stats {
        std::uint64_t fetchedBytes = 0;
        std::uint64_t zeroBytes = 0;
        std::uint64_t servedBytes = 0;
        std::chrono::steady_clock::duration waited{};
        std::uint64_t busyAnswers = 0;
        int concurrency = 0;    ///< fetches allowed at once now
        int minConcurrency = 0; ///< the lowest it went
    };
    [[nodiscard]] Stats stats();

private:
    struct Window {
        bool done = false;
        bool zero = false;
        std::vector<std::byte> data;
        std::optional<Error> error;
    };

    void schedule(std::uint64_t windowStart);
    void worker(Fetch fetch);
    void serverBusy();

    const std::uint64_t m_size;
    const Options m_options;
    KnownZero m_knownZero;

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::map<std::uint64_t, Window> m_windows;
    std::deque<std::uint64_t> m_queue;
    bool m_stopping = false;
    Stats m_stats;
    int m_maxConcurrency = 0;
    int m_active = 0;         // fetches running now
    int m_cleanWindows = 0;   // fetched since the last change of m_stats.concurrency
    std::chrono::steady_clock::time_point m_lastBusyCut{};
    std::vector<std::thread> m_workers;
};

} // namespace VSphereSoap::Detail
