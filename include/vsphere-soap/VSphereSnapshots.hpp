// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ
//
// Snapshots of a vSphere VM: list, create, remove

#pragma once

// Part of vsphere-soap-lib's public API, used through `VSphereClient` (one session for many calls).
// Warm migration (docs/warm-migration.md in the v2v repository) takes and removes its own snapshots of
// a running source VM with these, and its cleanup lists what is left on the VM. Unlike the internal
// `SnapshotScope` (an RAII baseline snapshot of a powered-off VM), nothing here removes a snapshot
// implicitly: the caller records each snapshot it creates and removes it explicitly.

#include <string>
#include <vector>

namespace VSphereSoap {

/// One snapshot of a VM, as `VirtualMachine.snapshot` reports it.
struct VSphereSnapshotInfo {
    std::string moref;       ///< "snapshot-123"
    std::string name;
    std::string description;
    std::string createTime;  ///< xsd:dateTime as the server sent it
    bool quiesced = false;
    std::string parentMoref; ///< the snapshot it was taken on top of; empty for a root
};

/// What `VSphereClient::createSnapshot()` takes.
struct VSphereSnapshotSpec {
    std::string name;
    std::string description;
    /// Quiesce the guest file systems through VMware Tools. A powered-off VM ignores it.
    /// When quiescing fails the task fails and no snapshot is left; the caller decides whether to retry
    /// without it.
    bool quiesce = false;
};

/// What `VSphereClient::removeSnapshot()` did.
struct VSphereSnapshotRemoval {
    /// `runtime.consolidationNeeded` was set after the removal, so `ConsolidateVMDisks_Task` ran.
    bool consolidated = false;
};

namespace Detail {

/// Flattens a `VirtualMachineSnapshotInfo` value (the `<val>` of `VirtualMachine.snapshot`, given as XML
/// text) into its snapshots, parents before children, in the server's order. Empty text (a VM with no
/// snapshots does not return the property at all) gives an empty list. Exposed for unit tests.
std::vector<VSphereSnapshotInfo> parseSnapshotTreeXml(const std::string& xml);

} // namespace Detail

} // namespace VSphereSoap
