// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)

// Listing the folders of a datastore

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "vsphere-soap/Result.hpp"
#include "vsphere-soap/VmwareSoapDisk.hpp" // reuses ConnectParams

namespace VSphereSoap {

/// A folder on a datastore, or a datastore itself, as `listDatastoreFolders()` lists it.
struct DatastoreFolder {
    /// The folder's own name, or the datastore's name.
    std::string name;
    /// Its datastore path: "[datastore1] dir/sub", or "[datastore1]" for a datastore.
    std::string path;
};

/// Connects, logs in, and lists folders so that a caller can let its user pick one:
/// - `path` empty: every accessible datastore, sorted by name;
/// - "[datastore1]" or "[datastore1] dir/sub" (also "datastore1" and "datastore1/dir/sub"): the folders right
///   inside it, sorted by name, without hidden ones (a name that starts with '.').
/// The folders come from one `HostDatastoreBrowser.SearchDatastore_Task` with a `FolderFileQuery`, so files are
/// never listed.
/// `std::nullopt` when the datastore or the folder does not exist, or `path` is a file.
/// Works the same on vCenter and on a standalone ESXi host. On a vCenter with two datastores of one name in
/// different datacenters, the first one the inventory returns is listed.
/// Fails with `ErrorCode::InvalidArgument` when `path` names no datastore, `ErrorCode::IoError` on
/// connection, authentication or transport failure, or when the search fails for another reason.
/// One login per call.
Result<std::optional<std::vector<DatastoreFolder>>> listDatastoreFolders(const ConnectParams& params,
                                                                         const std::string& path);

/// The file that holds a VM disk's data, as `VSphereClient::describeDiskFiles()` found it.
struct VSphereDiskFile {
    std::string key;           ///< The disk's device key, e.g. "2000".
    std::string datastorePath; ///< "[datastore1] vm/vm-flat.vmdk"; empty for a disk without a datastore file.
    bool hasDeltas = false;    ///< The disk is on a snapshot: its data are in more files than this one.
    /// When the file last changed, as the server writes it. Compare it only with another one of the same file.
    /// Empty when the datastore lists no such file or cannot be browsed.
    std::string modified;
};

/// What tells whether the disks of a powered-off VM were written between two looks.
/// The time of a disk's file does not move while the VM runs, but it has moved once the VM is off again if the
/// guest wrote to that disk. So the disks are as they were when `powerState` is "poweredOff" at the second look
/// and every `modified` is the same. Taking and removing a snapshot of a powered-off VM moves no time.
struct VSphereDiskFiles {
    std::string powerState; ///< "poweredOn", "poweredOff", "suspended" or "unknown"
    std::vector<VSphereDiskFile> disks;
};

/// Splits a datastore folder path into {datastore name, path inside it}: "[ds] a/b" and "ds/a/b" give
/// {"ds", "a/b"}, "[ds]" and "ds" give {"ds", ""}. Backslashes become slashes, and slashes at either end of
/// the inner path are dropped. `std::nullopt` when no datastore name can be read. Pure.
[[nodiscard]] std::optional<std::pair<std::string, std::string>> splitDatastoreFolder(std::string_view path);

} // namespace VSphereSoap
