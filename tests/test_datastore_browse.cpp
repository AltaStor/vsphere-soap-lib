// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)

// Unit tests for datastore folder paths

#include <gtest/gtest.h>

#include "vsphere-soap/VSphereDatastoreBrowse.hpp"

namespace VSphereSoap {
namespace {

using Split = std::optional<std::pair<std::string, std::string>>;

TEST(SplitDatastoreFolderTest, ReadsTheBracketedForm)
{
    EXPECT_EQ(splitDatastoreFolder("[datastore1] imported/web"), Split({"datastore1", "imported/web"}));
    EXPECT_EQ(splitDatastoreFolder("[datastore 2]   a "), Split({"datastore 2", "a"}));
}

TEST(SplitDatastoreFolderTest, ReadsADatastoreAlone)
{
    EXPECT_EQ(splitDatastoreFolder("[datastore1]"), Split({"datastore1", ""}));
    EXPECT_EQ(splitDatastoreFolder("datastore1"), Split({"datastore1", ""}));
}

TEST(SplitDatastoreFolderTest, ReadsTheSlashForm)
{
    EXPECT_EQ(splitDatastoreFolder("datastore1/imported/web/"), Split({"datastore1", "imported/web"}));
    EXPECT_EQ(splitDatastoreFolder("datastore1\\imported\\web"), Split({"datastore1", "imported/web"}));
}

TEST(SplitDatastoreFolderTest, DropsSlashesAroundTheInnerPath)
{
    EXPECT_EQ(splitDatastoreFolder("[ds] /a/b/"), Split({"ds", "a/b"}));
    EXPECT_EQ(splitDatastoreFolder("[ds] a\\b"), Split({"ds", "a/b"}));
}

TEST(SplitDatastoreFolderTest, RefusesAPathWithNoDatastore)
{
    EXPECT_EQ(splitDatastoreFolder(""), std::nullopt);
    EXPECT_EQ(splitDatastoreFolder("   "), std::nullopt);
    EXPECT_EQ(splitDatastoreFolder("[] a"), std::nullopt);
    EXPECT_EQ(splitDatastoreFolder("[ds a"), std::nullopt);
    EXPECT_EQ(splitDatastoreFolder("/a/b"), std::nullopt);
}

} // namespace
} // namespace VSphereSoap
