// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)

// Unit tests for VmwareSoapDisk::open()'s checks of the direct-read settings in ConnectParams

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <tuple>

#include "vsphere-soap/VmwareSoapDisk.hpp"

namespace VSphereSoap {
namespace {

constexpr std::uint64_t kMib = std::uint64_t{1} << 20;

// open() checks the settings before it connects: with no host and no VM, a good set of settings fails on the
// missing VM instead.
Error openWith(const ConnectParams& params)
{
    auto disk = VmwareSoapDisk::open(params, VmLocator{}, DiskSelector::byKey("2000"));
    EXPECT_FALSE(disk.hasValue());
    return disk.hasValue() ? Error{} : disk.error();
}

TEST(VmwareSoapDiskParamsTest, DefaultsAreTheTunedValues)
{
    const ConnectParams params;
    EXPECT_EQ(params.readConnections, 8);
    EXPECT_EQ(params.readWindowBytes, 8 * kMib);
    EXPECT_EQ(params.readWindowsAhead, 16);
}

TEST(VmwareSoapDiskParamsTest, GoodSettingsPassTheCheck)
{
    for (const auto& [connections, window, ahead] :
         {std::tuple{1, 1 * kMib, 0}, std::tuple{8, 8 * kMib, 16}, std::tuple{32, 64 * kMib, 64}}) {
        ConnectParams params;
        params.readConnections = connections;
        params.readWindowBytes = window;
        params.readWindowsAhead = ahead;
        const Error error = openWith(params);
        EXPECT_EQ(error.code(), ErrorCode::InvalidArgument);
        EXPECT_NE(error.message().find("VmLocator"), std::string::npos) << error.message();
    }
}

TEST(VmwareSoapDiskParamsTest, OutOfRangeSettingsAreRefused)
{
    struct Case {
        int connections;
        std::uint64_t window;
        int ahead;
        const char* named;
    };
    for (const Case& c : {Case{0, 8 * kMib, 16, "readConnections"}, Case{33, 8 * kMib, 16, "readConnections"},
                          Case{8, 0, 16, "readWindowBytes"}, Case{8, 65 * kMib, 16, "readWindowBytes"},
                          Case{8, 8 * kMib + 4096, 16, "readWindowBytes"}, Case{8, 8 * kMib, -1, "readWindowsAhead"},
                          Case{8, 8 * kMib, 65, "readWindowsAhead"}}) {
        ConnectParams params;
        params.readConnections = c.connections;
        params.readWindowBytes = c.window;
        params.readWindowsAhead = c.ahead;
        const Error error = openWith(params);
        EXPECT_EQ(error.code(), ErrorCode::InvalidArgument);
        EXPECT_NE(error.message().find(c.named), std::string::npos) << error.message();
    }
}

} // namespace
} // namespace VSphereSoap
