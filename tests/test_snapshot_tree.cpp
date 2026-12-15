// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ
//
// VirtualMachine.snapshot parsing (VSphereSnapshots.hpp)

#include <gtest/gtest.h>

#include <string>

#include "vsphere-soap/VSphereSnapshots.hpp"

namespace VSphereSoap {
namespace {

std::string node(const std::string& tag, const std::string& moref, const std::string& name, bool quiesced,
                 const std::string& kids = "")
{
    return "<" + tag + "><snapshot type=\"VirtualMachineSnapshot\">" + moref +
           "</snapshot><vm type=\"VirtualMachine\">vm-36</vm><name>" + name +
           "</name><description>d</description><id>1</id><createTime>2026-11-17T22:51:31Z</createTime>"
           "<state>poweredOn</state><quiesced>" +
           (quiesced ? "true" : "false") + "</quiesced>" + kids + "</" + tag + ">";
}

TEST(SnapshotTree, EmptyPropertyIsNoSnapshots)
{
    EXPECT_TRUE(Detail::parseSnapshotTreeXml("").empty());
    EXPECT_TRUE(Detail::parseSnapshotTreeXml("<val xsi:type=\"VirtualMachineSnapshotInfo\"/>").empty());
}

TEST(SnapshotTree, FlattensParentsBeforeChildrenAcrossRoots)
{
    const std::string xml =
        "<val><currentSnapshot type=\"VirtualMachineSnapshot\">snapshot-3</currentSnapshot>" +
        node("rootSnapshotList", "snapshot-1", "user-before-migration", false,
             node("childSnapshotList", "snapshot-2", "altaconverter-0f3a-S1", true,
                  node("childSnapshotList", "snapshot-3", "тёплый снимок", false))) +
        node("rootSnapshotList", "snapshot-9", "second root", false) + "</val>";
    const auto snaps = Detail::parseSnapshotTreeXml(xml);
    ASSERT_EQ(snaps.size(), 4u);
    EXPECT_EQ(snaps[0].moref, "snapshot-1");
    EXPECT_EQ(snaps[0].parentMoref, "");
    EXPECT_EQ(snaps[1].name, "altaconverter-0f3a-S1");
    EXPECT_TRUE(snaps[1].quiesced);
    EXPECT_EQ(snaps[1].parentMoref, "snapshot-1");
    EXPECT_EQ(snaps[2].name, "тёплый снимок");
    EXPECT_EQ(snaps[2].parentMoref, "snapshot-2");
    EXPECT_EQ(snaps[2].createTime, "2026-11-17T22:51:31Z");
    EXPECT_EQ(snaps[3].moref, "snapshot-9");
    EXPECT_EQ(snaps[3].parentMoref, "");
}

} // namespace
} // namespace VSphereSoap
