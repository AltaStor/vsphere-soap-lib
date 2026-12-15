// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ
//
// Changed Block Tracking state of a vSphere VM, for an incremental (warm) reader

#pragma once

// Part of vsphere-soap-lib's public API, used through `VSphereClient`. Warm migration (docs/warm-migration.md
// in the v2v repository) copies a running VM once, then only what changed since, so it needs, beyond
// snapshots (VSphereSnapshots.hpp): whether CBT is on and covers each disk, each disk's change id now and
// at a snapshot, a way to turn CBT on, and the changed areas since a change id, at a snapshot or (VM off)
// at the VM's current state. Reading the data itself stays with `VmwareSoapDisk`.

#include <cstdint>
#include <string>
#include <vector>

namespace VSphereSoap {

/// One virtual disk, as change tracking sees it.
struct VSphereCbtDisk {
    std::string key; ///< device key, e.g. "2000"
    std::uint64_t capacityBytes = 0;
    std::string fileName;    ///< backing.fileName, e.g. "[ds-01] vm/vm.vmdk" (a delta's while a snapshot exists)
    std::string backingType; ///< e.g. "VirtualDiskFlatVer2BackingInfo"
    std::string diskMode;    ///< e.g. "persistent", "independent_persistent"
    /// backing.changeId: empty when CBT has no baseline for this disk (CBT off, or on but not yet applied
    /// by a stun such as a snapshot).
    std::string changeId;
    /// The backing has snapshot deltas (a parent chain).
    bool hasDeltas = false;
    /// Why CBT cannot cover this disk even when it is on (an old hardware version, an RDM, an independent
    /// disk); empty when it can.
    std::string cbtUnsupportedReason;
};

/// The parts of a VM change tracking depends on.
struct VSphereCbtVm {
    std::string moref;
    std::string name;
    std::string configUuid;
    std::string powerState; ///< "poweredOn", "poweredOff", "suspended"
    std::string hwVersion;  ///< e.g. "vmx-19"
    bool changeTrackingEnabled = false;
    /// guest.toolsRunningStatus, e.g. "guestToolsRunning"; empty when not reported.
    std::string toolsRunningStatus;
    bool consolidationNeeded = false;
    std::vector<VSphereCbtDisk> disks;
};

} // namespace VSphereSoap
