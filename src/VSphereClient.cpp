// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)

// One reusable vSphere SOAP session for several operations

#include "vsphere-soap/VSphereClient.hpp"

#include <utility>

#include "ClientOperations.hpp"
#include "SoapLog.hpp"
#include "VimConnection.hpp"

namespace VSphereSoap {

class VSphereClient::Impl {
public:
    explicit Impl(const ConnectParams& params) : m_connection(params) {}

    Detail::ClientConnection m_connection;
    bool m_vcenter = false;
};

VSphereClient::VSphereClient(std::unique_ptr<Impl> impl) noexcept : m_impl(std::move(impl)) {}
VSphereClient::~VSphereClient() = default;

Result<std::unique_ptr<VSphereClient>> VSphereClient::open(const ConnectParams& params)
{
    Detail::logger()->debug("opening vSphere client session on {}:{}", params.host, params.port);
    auto impl = std::make_unique<Impl>(params);
    auto connected = impl->m_connection.get();
    if (!connected) {
        return std::move(connected).error();
    }
    impl->m_vcenter = connected.value()->session->isVcenter();
    return std::unique_ptr<VSphereClient>(new VSphereClient(std::move(impl)));
}

bool VSphereClient::isVcenter() const noexcept
{
    return m_impl->m_vcenter;
}

Result<std::vector<VSphereNetworkAdapterInfo>> VSphereClient::listVmNetworkAdapters(const VmLocator& vm)
{
    return Detail::listVmNetworkAdapters(m_impl->m_connection, vm);
}

Result<std::string> VSphereClient::getVmNotes(const VmLocator& vm)
{
    return Detail::getVmNotes(m_impl->m_connection, vm);
}

Result<std::vector<VSphereDiskSummary>> VSphereClient::listVmDisks(const VmLocator& vm)
{
    return Detail::listVmDisks(m_impl->m_connection, vm);
}

Result<std::string> VSphereClient::getVmPowerState(const VmLocator& vm)
{
    return Detail::getVmPowerState(m_impl->m_connection, vm);
}

Error VSphereClient::powerOnVm(const VmLocator& vm) { return Detail::powerOnVm(m_impl->m_connection, vm); }

Error VSphereClient::powerOffVm(const VmLocator& vm) { return Detail::powerOffVm(m_impl->m_connection, vm); }

Error VSphereClient::shutdownGuest(const VmLocator& vm) { return Detail::shutdownGuest(m_impl->m_connection, vm); }

Error VSphereClient::destroyVm(const VmLocator& vm) { return Detail::destroyVm(m_impl->m_connection, vm); }

Error VSphereClient::checkDatastoreWriteAccess(const std::string& datastoreName, const std::string& resourcePoolMoref)
{
    return Detail::checkDatastoreWriteAccess(m_impl->m_connection, datastoreName, resourcePoolMoref);
}

Result<std::string> VSphereClient::findVmMoref(const VmLocator& vm)
{
    return Detail::findVmMoref(m_impl->m_connection, vm);
}

Result<std::vector<std::string>> VSphereClient::findVmsByName(const std::string& name)
{
    return Detail::findVmsByName(m_impl->m_connection, name);
}

Result<VSphereDiskFiles> VSphereClient::describeDiskFiles(const VmLocator& vm)
{
    return Detail::describeDiskFiles(m_impl->m_connection, vm);
}

Result<std::vector<VSphereSnapshotInfo>> VSphereClient::listSnapshots(const VmLocator& vm)
{
    return Detail::listSnapshots(m_impl->m_connection, vm);
}

Result<std::string> VSphereClient::createSnapshot(const VmLocator& vm, const VSphereSnapshotSpec& spec)
{
    return Detail::createSnapshot(m_impl->m_connection, vm, spec);
}

Result<VSphereSnapshotRemoval> VSphereClient::removeSnapshot(const VmLocator& vm, const std::string& snapshotMoref)
{
    return Detail::removeSnapshot(m_impl->m_connection, vm, snapshotMoref);
}

Result<bool> VSphereClient::consolidateDisksIfNeeded(const VmLocator& vm)
{
    return Detail::consolidateDisksIfNeeded(m_impl->m_connection, vm);
}

Result<VSphereCbtVm> VSphereClient::describeChangeTracking(const VmLocator& vm)
{
    return Detail::describeChangeTracking(m_impl->m_connection, vm);
}

Result<std::vector<VSphereCbtDisk>> VSphereClient::describeSnapshotChangeTracking(const VmLocator& vm,
                                                                                  const std::string& snapshotMoref)
{
    return Detail::describeSnapshotChangeTracking(m_impl->m_connection, vm, snapshotMoref);
}

Error VSphereClient::enableChangeTracking(const VmLocator& vm)
{
    return Detail::enableChangeTracking(m_impl->m_connection, vm);
}

Result<std::vector<DiskExtent>> VSphereClient::queryChangedDiskAreas(const VmLocator& vm,
                                                                     const std::string& snapshotMoref,
                                                                     const std::string& deviceKey,
                                                                     const std::string& changeId,
                                                                     std::uint64_t capacityBytes)
{
    return Detail::queryChangedDiskAreas(m_impl->m_connection, vm, snapshotMoref, deviceKey, changeId, capacityBytes);
}

Result<VSpherePlacement> VSphereClient::resolvePlacement(const VSpherePlacementSpec& spec)
{
    return Detail::resolvePlacement(m_impl->m_connection, spec);
}

Result<VSphereAttachResult> VSphereClient::attachImportedDisk(const VSphereAttachSpec& spec)
{
    return Detail::attachImportedDisk(m_impl->m_connection, spec);
}

Result<std::string> VSphereClient::releaseImportedDisk(const std::string& placeholderVmId,
                                                       const std::string& datastorePath,
                                                       const std::string& diskProvisioning)
{
    return Detail::releaseImportedDisk(m_impl->m_connection, placeholderVmId, datastorePath, diskProvisioning);
}

Result<bool> VSphereClient::datastoreDiskExists(const std::string& datastorePath)
{
    return Detail::datastoreDiskExists(m_impl->m_connection, datastorePath);
}

Result<std::vector<VSphereDatastoreSpace>> VSphereClient::listDatastoreSpace(const std::vector<std::string>& refresh)
{
    return Detail::listDatastoreSpace(m_impl->m_connection, refresh);
}

Error VSphereClient::checkAttachPoint(const VmLocator& targetVm, const VSphereAttachControllerSpec& controller)
{
    return Detail::checkAttachPoint(m_impl->m_connection, targetVm, controller);
}

Error VSphereClient::eagerZeroAllDisks(const VmLocator& vm)
{
    return Detail::eagerZeroAllDisks(m_impl->m_connection, vm);
}

Result<VSphereFolderPutPrepResult> VSphereClient::prepareFolderPutImport(const VSphereFolderPutPrepSpec& spec)
{
    return Detail::prepareFolderPutImport(m_impl->m_connection, spec);
}

Result<VSphereFolderPutPrepResult> VSphereClient::prepareFolderPutOverwrite(const VmLocator& vm,
                                                                            const DiskSelector& disk)
{
    return Detail::prepareFolderPutOverwrite(m_impl->m_connection, vm, disk);
}

Error VSphereClient::finishFolderPutOverwrite(const VmLocator& vm)
{
    return Detail::finishFolderPutOverwrite(m_impl->m_connection, vm);
}

Result<VSphereAttachResult> VSphereClient::finishFolderPutImport(const VmLocator& targetVm,
                                                                 const std::string& descriptorDatastorePath,
                                                                 std::uint64_t virtualSizeBytes,
                                                                 const VSphereAttachControllerSpec& controller)
{
    return Detail::finishFolderPutImport(m_impl->m_connection, targetVm, descriptorDatastorePath, virtualSizeBytes,
                                         controller);
}

Error VSphereClient::cleanupFolderPutImport(const VmLocator& targetVm, const std::string& descriptorDatastorePath)
{
    return Detail::cleanupFolderPutImport(m_impl->m_connection, targetVm, descriptorDatastorePath);
}

Error VSphereClient::validateImport(const VSphereImportVmSpec& spec)
{
    return Detail::validateImport(m_impl->m_connection, spec);
}

} // namespace VSphereSoap
