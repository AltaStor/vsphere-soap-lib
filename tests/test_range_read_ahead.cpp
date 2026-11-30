// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)
//
// Unit tests for the parallel read-ahead behind VmwareSoapDisk's direct reads

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include "RangeReadAhead.hpp"

namespace VSphereSoap::Detail {
namespace {

constexpr std::uint64_t kWindow = 64 * 1024;

std::byte patternByte(std::uint64_t pos) { return static_cast<std::byte>((pos * 131 + pos / 251) & 0xff); }

/// A disk whose byte at `pos` is patternByte(pos), served by fetchers that record what they were asked for.
struct FakeDisk {
    std::uint64_t size = 0;
    std::chrono::milliseconds delay{0};
    std::atomic<int> inFlight{0};
    std::atomic<int> maxInFlight{0};
    std::mutex mutex;
    std::vector<std::uint64_t> fetched;     // window offsets, in fetch order
    std::set<std::uint64_t> failOnce;       // these offsets fail the first time they are fetched
    std::set<std::uint64_t> shortAt;        // these offsets return one byte too few
    std::set<std::uint64_t> busyAt;         // these offsets report the server busy once, then succeed

    RangeReadAhead::Fetch fetcher()
    {
        return [this](std::uint64_t offset, std::span<std::byte> out,
                      const RangeReadAhead::ServerBusy& busy) -> Result<std::uint64_t> {
            const int now = ++inFlight;
            int seen = maxInFlight.load();
            while (now > seen && !maxInFlight.compare_exchange_weak(seen, now)) {
            }
            if (delay.count() > 0) {
                std::this_thread::sleep_for(delay);
            }
            --inFlight;
            {
                std::lock_guard lock(mutex);
                fetched.push_back(offset);
                if (busyAt.erase(offset) != 0) {
                    busy();
                }
                if (failOnce.erase(offset) != 0) {
                    return Error(ErrorCode::IoError, "injected failure at " + std::to_string(offset));
                }
            }
            for (std::size_t i = 0; i < out.size(); ++i) {
                out[i] = patternByte(offset + i);
            }
            std::lock_guard lock(mutex);
            return shortAt.count(offset) != 0 ? out.size() - 1 : out.size();
        };
    }

    std::vector<RangeReadAhead::Fetch> fetchers(int n)
    {
        std::vector<RangeReadAhead::Fetch> out;
        for (int i = 0; i < n; ++i) {
            out.push_back(fetcher());
        }
        return out;
    }

    std::size_t fetchCount(std::uint64_t offset)
    {
        std::lock_guard lock(mutex);
        return static_cast<std::size_t>(std::count(fetched.begin(), fetched.end(), offset));
    }
};

void expectPattern(const std::vector<std::byte>& buf, std::uint64_t offset, std::uint64_t n)
{
    for (std::uint64_t i = 0; i < n; ++i) {
        ASSERT_EQ(buf[i], patternByte(offset + i)) << "at " << offset + i;
    }
}

RangeReadAhead::Options options(int ahead = 4)
{
    RangeReadAhead::Options o;
    o.windowBytes = kWindow;
    o.windowsAhead = ahead;
    return o;
}

TEST(RangeReadAhead, SequentialReadsReturnTheDiskAndFetchInParallel)
{
    FakeDisk disk;
    disk.size = 40 * kWindow + 12345; // a short last window
    disk.delay = std::chrono::milliseconds(20);
    RangeReadAhead reader(disk.size, options(8), disk.fetchers(4));

    std::vector<std::byte> buf(3 * kWindow + 7); // chunks that straddle windows
    std::uint64_t offset = 0;
    while (offset < disk.size) {
        auto got = reader.readAt(offset, buf);
        ASSERT_TRUE(got) << got.error().toString();
        const std::uint64_t expected = std::min<std::uint64_t>(buf.size(), disk.size - offset);
        ASSERT_EQ(got.value(), expected);
        expectPattern(buf, offset, expected);
        offset += got.value();
    }
    EXPECT_GT(disk.maxInFlight.load(), 1) << "windows ahead of the reader are fetched concurrently";
    const auto stats = reader.stats();
    EXPECT_EQ(stats.fetchedBytes, disk.size);
    EXPECT_EQ(stats.servedBytes, disk.size);
    for (std::uint64_t w = 0; w < disk.size; w += kWindow) {
        EXPECT_EQ(disk.fetchCount(w), 1u) << "window " << w << " fetched exactly once";
    }
}

TEST(RangeReadAhead, ReadsPastTheEndReturnWhatIsLeft)
{
    FakeDisk disk;
    disk.size = 2 * kWindow + 100;
    RangeReadAhead reader(disk.size, options(), disk.fetchers(2));
    std::vector<std::byte> buf(kWindow);
    auto got = reader.readAt(disk.size - 50, buf);
    ASSERT_TRUE(got);
    EXPECT_EQ(got.value(), 50u);
    expectPattern(buf, disk.size - 50, 50);
    auto past = reader.readAt(disk.size, buf);
    ASSERT_TRUE(past);
    EXPECT_EQ(past.value(), 0u);
}

TEST(RangeReadAhead, RandomAndBackwardReadsWork)
{
    FakeDisk disk;
    disk.size = 32 * kWindow;
    RangeReadAhead reader(disk.size, options(2), disk.fetchers(3));
    std::vector<std::byte> buf(kWindow / 2);
    for (std::uint64_t offset : {20 * kWindow + 5, 3 * kWindow, 31 * kWindow + kWindow / 2, kWindow - 10, std::uint64_t{0},
                                 20 * kWindow + 5}) {
        auto got = reader.readAt(offset, buf);
        ASSERT_TRUE(got) << got.error().toString();
        const std::uint64_t expected = std::min<std::uint64_t>(buf.size(), disk.size - offset);
        ASSERT_EQ(got.value(), expected);
        expectPattern(buf, offset, expected);
    }
}

TEST(RangeReadAhead, AFailedWindowFailsItsReadAndIsRefetchedNextTime)
{
    FakeDisk disk;
    disk.size = 8 * kWindow;
    disk.failOnce = {3 * kWindow};
    RangeReadAhead reader(disk.size, options(), disk.fetchers(2));
    std::vector<std::byte> buf(kWindow);

    for (std::uint64_t w = 0; w < 3; ++w) {
        ASSERT_TRUE(reader.readAt(w * kWindow, buf)) << "windows before the failed one are not affected";
    }
    auto failed = reader.readAt(3 * kWindow, buf);
    ASSERT_FALSE(failed);
    EXPECT_NE(failed.error().message().find("injected failure"), std::string::npos) << failed.error().toString();

    auto retried = reader.readAt(3 * kWindow, buf);
    ASSERT_TRUE(retried) << retried.error().toString();
    expectPattern(buf, 3 * kWindow, kWindow);
    EXPECT_EQ(disk.fetchCount(3 * kWindow), 2u);
}

TEST(RangeReadAhead, AShortFetchIsAnError)
{
    FakeDisk disk;
    disk.size = 4 * kWindow;
    disk.shortAt = {kWindow};
    RangeReadAhead reader(disk.size, options(), disk.fetchers(2));
    std::vector<std::byte> buf(2 * kWindow);
    auto got = reader.readAt(0, buf);
    ASSERT_FALSE(got);
    EXPECT_EQ(got.error().code(), ErrorCode::IoError);
}

TEST(RangeReadAhead, KnownZeroWindowsAreNotFetched)
{
    FakeDisk disk;
    disk.size = 10 * kWindow;
    // Windows 2..5 hold nothing; window 6 is partly allocated, so it is fetched.
    auto knownZero = [](std::uint64_t offset, std::uint64_t length) {
        return offset >= 2 * kWindow && offset + length <= 6 * kWindow;
    };
    RangeReadAhead reader(disk.size, options(3), disk.fetchers(2), knownZero);
    std::vector<std::byte> buf(kWindow);
    for (std::uint64_t w = 0; w < 10; ++w) {
        std::fill(buf.begin(), buf.end(), std::byte{0x5a});
        auto got = reader.readAt(w * kWindow, buf);
        ASSERT_TRUE(got);
        if (w >= 2 && w < 6) {
            EXPECT_TRUE(std::all_of(buf.begin(), buf.end(), [](std::byte b) { return b == std::byte{0}; }));
            EXPECT_EQ(disk.fetchCount(w * kWindow), 0u);
        } else {
            expectPattern(buf, w * kWindow, kWindow);
        }
    }
    EXPECT_EQ(reader.stats().zeroBytes, 4 * kWindow);
    EXPECT_EQ(reader.stats().fetchedBytes, 6 * kWindow);
}

TEST(RangeReadAhead, DestroyingItWithFetchesInFlightDoesNotHang)
{
    FakeDisk disk;
    disk.size = 64 * kWindow;
    disk.delay = std::chrono::milliseconds(30);
    {
        RangeReadAhead reader(disk.size, options(16), disk.fetchers(4));
        std::vector<std::byte> buf(kWindow);
        ASSERT_TRUE(reader.readAt(0, buf));
    }
    // Only what was already in flight finished; the queue was dropped.
    std::lock_guard lock(disk.mutex);
    EXPECT_LT(disk.fetched.size(), 17u);
}

TEST(RangeReadAhead, StartsAtHalfTheWorkersAndGrowsToAllOfThemWhileTheServerCopes)
{
    FakeDisk disk;
    disk.size = 64 * kWindow;
    disk.delay = std::chrono::milliseconds(5);
    RangeReadAhead::Options o = options(16);
    o.growAfterWindows = 2;
    RangeReadAhead reader(disk.size, o, disk.fetchers(8));
    EXPECT_EQ(reader.stats().concurrency, 4);
    std::vector<std::byte> buf(kWindow);
    for (std::uint64_t w = 0; w < 64; ++w) {
        ASSERT_TRUE(reader.readAt(w * kWindow, buf));
    }
    const auto stats = reader.stats();
    EXPECT_EQ(stats.concurrency, 8) << "never more than the workers";
    EXPECT_EQ(stats.minConcurrency, 4);
    EXPECT_EQ(stats.busyAnswers, 0u);
    EXPECT_LE(disk.maxInFlight.load(), 8);
}

TEST(RangeReadAhead, AServerBusyAnswerHalvesTheFetchesAtOnceButNotBelowOne)
{
    FakeDisk disk;
    disk.size = 32 * kWindow;
    RangeReadAhead::Options o = options(8);
    o.busyCooldown = std::chrono::milliseconds(0); // every answer cuts, to reach the floor
    o.growAfterWindows = 1000;                     // no growth in this test
    disk.busyAt = {0, kWindow, 2 * kWindow, 3 * kWindow, 4 * kWindow};
    RangeReadAhead reader(disk.size, o, disk.fetchers(8));
    std::vector<std::byte> buf(kWindow);
    for (std::uint64_t w = 0; w < 32; ++w) {
        auto got = reader.readAt(w * kWindow, buf);
        ASSERT_TRUE(got) << "busy answers slow the reads down, they don't fail them";
        expectPattern(buf, w * kWindow, kWindow);
    }
    const auto stats = reader.stats();
    EXPECT_EQ(stats.busyAnswers, 5u);
    EXPECT_EQ(stats.minConcurrency, 1);
    EXPECT_EQ(stats.concurrency, 1);
}

TEST(RangeReadAhead, BusyAnswersWithinTheCooldownCutOnlyOnce)
{
    FakeDisk disk;
    disk.size = 16 * kWindow;
    RangeReadAhead::Options o = options(8);
    o.busyCooldown = std::chrono::hours(1);
    o.growAfterWindows = 1000;
    disk.busyAt = {0, kWindow, 2 * kWindow, 3 * kWindow};
    RangeReadAhead reader(disk.size, o, disk.fetchers(8));
    std::vector<std::byte> buf(kWindow);
    for (std::uint64_t w = 0; w < 16; ++w) {
        ASSERT_TRUE(reader.readAt(w * kWindow, buf));
    }
    const auto stats = reader.stats();
    EXPECT_EQ(stats.busyAnswers, 4u);
    EXPECT_EQ(stats.concurrency, 2) << "4 halved once, not four times";
}

TEST(RangeReadAhead, NoFetchersIsAnErrorNotAHang)
{
    RangeReadAhead reader(kWindow, options(), {});
    std::vector<std::byte> buf(16);
    auto got = reader.readAt(0, buf);
    ASSERT_FALSE(got);
    EXPECT_EQ(got.error().code(), ErrorCode::InvalidArgument);
}

} // namespace
} // namespace VSphereSoap::Detail
