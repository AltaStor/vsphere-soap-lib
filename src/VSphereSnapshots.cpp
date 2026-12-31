// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ
//
// Snapshots of a vSphere VM: list, create, remove

#include "vsphere-soap/VSphereSnapshots.hpp"

#include <pugixml.hpp>

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ClientOperations.hpp"
#include "SoapLog.hpp"
#include "TaskWait.hpp"
#include "VmLookup.hpp"
#include "vsphere-soap/Error.hpp"
#include "vsphere-soap/VSphereChangeTracking.hpp"
#include "vsphere-soap/vim/CbtQuery.hpp"
#include "vsphere-soap/vim/SoapClient.hpp"
#include "vsphere-soap/vim/VimInventory.hpp"

namespace VSphereSoap::Detail {

namespace {

void flatten(pugi::xml_node node, const std::string& parent, std::vector<VSphereSnapshotInfo>& out)
{
    VSphereSnapshotInfo info;
    info.moref = node.child("snapshot").text().as_string();
    info.name = node.child("name").text().as_string();
    info.description = node.child("description").text().as_string();
    info.createTime = node.child("createTime").text().as_string();
    info.quiesced = node.child("quiesced").text().as_bool();
    info.parentMoref = parent;
    const std::string self = info.moref;
    out.push_back(std::move(info));
    for (pugi::xml_node kid = node.child("childSnapshotList"); kid; kid = kid.next_sibling("childSnapshotList")) {
        flatten(kid, self, out);
    }
}

std::vector<VSphereSnapshotInfo> parseSnapshotTree(pugi::xml_node val)
{
    std::vector<VSphereSnapshotInfo> out;
    for (pugi::xml_node root = val.child("rootSnapshotList"); root; root = root.next_sibling("rootSnapshotList")) {
        flatten(root, "", out);
    }
    return out;
}

/// The `<val>` of each property in `paths` of one VM, copied into `storage` (absent properties: null).
/// Fails with `ErrorCode::InvalidArgument` when the VM does not exist.
Result<std::vector<pugi::xml_node>> vmProperties(Vim::VimSession& session, const Vim::MoRef& vm,
                                                 const std::vector<std::string>& paths, pugi::xml_document& storage)
{
    pugi::xml_document request = Vim::makeVimRequest("RetrievePropertiesEx", session.propertyCollector());
    pugi::xml_node op = request.document_element();
    pugi::xml_node specSet = op.append_child("specSet");
    pugi::xml_node propSet = specSet.append_child("propSet");
    propSet.append_child("type").text() = "VirtualMachine";
    propSet.append_child("all").text() = "false";
    for (const std::string& path : paths) {
        propSet.append_child("pathSet").text() = path.c_str();
    }
    pugi::xml_node obj = specSet.append_child("objectSet").append_child("obj");
    obj.append_attribute("type") = vm.type.c_str();
    obj.text() = vm.value.c_str();
    op.append_child("options");

    auto callResult = session.call(op);
    if (!callResult) {
        return std::move(callResult).error();
    }
    storage.reset(callResult.value());
    const pugi::xml_node objects = Vim::returnval(Vim::soapBodyContent(storage)).child("objects");
    if (!objects) {
        return Error(ErrorCode::InvalidArgument, "no such VirtualMachine: " + vm.value);
    }
    std::vector<pugi::xml_node> values(paths.size());
    for (pugi::xml_node prop = objects.child("propSet"); prop; prop = prop.next_sibling("propSet")) {
        const std::string_view name = prop.child("name").text().as_string();
        for (std::size_t i = 0; i < paths.size(); ++i) {
            if (name == paths[i]) {
                values[i] = prop.child("val");
            }
        }
    }
    return values;
}

/// Starts `request` (a `_Task` method) and waits for it; returns its result MoRef.
Result<Vim::MoRef> runTask(Vim::VimSession& session, pugi::xml_document& request, std::string_view method,
                           const TaskWaitLimits& limits = {})
{
    auto callResult = session.call(request.document_element());
    if (!callResult) {
        return std::move(callResult).error();
    }
    const Vim::MoRef task = Vim::parseMoRef(Vim::soapBodyContent(callResult.value()).child("returnval"));
    if (task.empty()) {
        return Error(ErrorCode::InvalidFormat, std::string(method) + " response missing task MoRef");
    }
    return waitForVimTask(session, task, limits);
}

/// Runs `ConsolidateVMDisks_Task` when the VM's `runtime.consolidationNeeded` is set; true when it ran.
Result<bool> consolidateIfNeeded(Vim::VimSession& session, const Vim::MoRef& vm)
{
    pugi::xml_document storage;
    auto values = vmProperties(session, vm, {"runtime.consolidationNeeded"}, storage);
    if (!values) {
        return std::move(values).error();
    }
    if (!values.value()[0].text().as_bool()) {
        return false;
    }
    logger()->warn("VM {} needs its disks consolidated; consolidating", vm.value);
    pugi::xml_document request = Vim::makeVimRequest("ConsolidateVMDisks_Task", vm);
    if (auto done = runTask(session, request, "ConsolidateVMDisks_Task", TaskWaitLimits::forDiskWork()); !done) {
        return Error(done.error().code(), "consolidating the VM's disks failed: " + done.error().message());
    }
    return true;
}

struct Opened {
    Vim::VimSession* session = nullptr;
    Vim::MoRef vm;
};

Result<Opened> openVm(ClientConnection& connection, const PublicVmLocator& vm)
{
    if (Error invalid = checkVmLocator(vm, "VmLocator"); !invalid.ok()) {
        return invalid;
    }
    auto open = connection.get();
    if (!open) {
        return std::move(open).error();
    }
    Vim::VimSession& session = *open.value()->session;
    Vim::VimInventory inventory(session);
    auto moref = findVm(inventory, vm);
    if (!moref) {
        return std::move(moref).error();
    }
    return Opened{&session, std::move(moref).value()};
}

} // namespace

std::vector<VSphereSnapshotInfo> parseSnapshotTreeXml(const std::string& xml)
{
    pugi::xml_document doc;
    if (xml.empty() || !doc.load_string(xml.c_str())) {
        return {};
    }
    return parseSnapshotTree(doc.document_element());
}

Result<std::vector<VSphereSnapshotInfo>> listSnapshots(ClientConnection& connection, const PublicVmLocator& vm)
{
    auto opened = openVm(connection, vm);
    if (!opened) {
        return std::move(opened).error();
    }
    pugi::xml_document storage;
    auto values = vmProperties(*opened.value().session, opened.value().vm, {"snapshot"}, storage);
    if (!values) {
        return std::move(values).error();
    }
    return parseSnapshotTree(values.value()[0]);
}

Result<std::string> createSnapshot(ClientConnection& connection, const PublicVmLocator& vm,
                                   const VSphereSnapshotSpec& spec)
{
    if (spec.name.empty()) {
        return Error(ErrorCode::InvalidArgument, "a snapshot needs a name");
    }
    auto opened = openVm(connection, vm);
    if (!opened) {
        return std::move(opened).error();
    }
    logger()->info("creating snapshot '{}' of VM {} (quiesce {})", spec.name, opened.value().vm.value,
                   spec.quiesce ? "on" : "off");
    pugi::xml_document request = Vim::makeVimRequest("CreateSnapshot_Task", opened.value().vm);
    pugi::xml_node op = request.document_element();
    op.append_child("name").text() = spec.name.c_str();
    op.append_child("description").text() = spec.description.c_str();
    op.append_child("memory").text() = "false";
    op.append_child("quiesce").text() = spec.quiesce ? "true" : "false";
    auto result = runTask(*opened.value().session, request, "CreateSnapshot_Task");
    if (!result) {
        return Error(result.error().code(), "creating snapshot '" + spec.name + "' failed: " + result.error().message());
    }
    if (result.value().empty()) {
        return Error(ErrorCode::InvalidFormat, "CreateSnapshot_Task completed without a snapshot result");
    }
    return std::move(result).value().value;
}

Result<VSphereSnapshotRemoval> removeSnapshot(ClientConnection& connection, const PublicVmLocator& vm,
                                              const std::string& snapshotMoref)
{
    if (snapshotMoref.empty()) {
        return Error(ErrorCode::InvalidArgument, "no snapshot moref to remove");
    }
    auto opened = openVm(connection, vm);
    if (!opened) {
        return std::move(opened).error();
    }
    Vim::VimSession& session = *opened.value().session;
    const Vim::VimSession::IgnoreStop cleanup(session);
    logger()->info("removing snapshot {} of VM {}", snapshotMoref, opened.value().vm.value);
    pugi::xml_document request = Vim::makeVimRequest("RemoveSnapshot_Task", Vim::MoRef{"VirtualMachineSnapshot",
                                                                                       snapshotMoref});
    pugi::xml_node op = request.document_element();
    op.append_child("removeChildren").text() = "false";
    op.append_child("consolidate").text() = "true";
    if (auto removed = runTask(session, request, "RemoveSnapshot_Task", TaskWaitLimits::forDiskWork()); !removed) {
        return Error(removed.error().code(),
                     "removing snapshot " + snapshotMoref + " failed: " + removed.error().message());
    }

    // A merge the host could not finish leaves the VM running on delta files with no snapshot to show for
    // them; vSphere flags it, and ConsolidateVMDisks_Task finishes the job.
    auto consolidated = consolidateIfNeeded(session, opened.value().vm);
    if (!consolidated) {
        return Error(consolidated.error().code(),
                     "snapshot " + snapshotMoref + " was removed but " + consolidated.error().message());
    }
    VSphereSnapshotRemoval outcome;
    outcome.consolidated = consolidated.value();
    return outcome;
}

Result<bool> consolidateDisksIfNeeded(ClientConnection& connection, const PublicVmLocator& vm)
{
    auto opened = openVm(connection, vm);
    if (!opened) {
        return std::move(opened).error();
    }
    Vim::VimSession& session = *opened.value().session;
    const Vim::VimSession::IgnoreStop cleanup(session);
    return consolidateIfNeeded(session, opened.value().vm);
}

Result<std::string> findVmMoref(ClientConnection& connection, const PublicVmLocator& vm)
{
    auto opened = openVm(connection, vm);
    if (!opened) {
        return std::move(opened).error();
    }
    return opened.value().vm.value;
}

Result<std::vector<std::string>> findVmsByName(ClientConnection& connection, const std::string& name)
{
    if (name.empty()) {
        return Error(ErrorCode::InvalidArgument, "no VM name to look up");
    }
    auto open = connection.get();
    if (!open) {
        return std::move(open).error();
    }
    Vim::VimInventory inventory(*open.value()->session);
    auto listed = inventory.listObjects("VirtualMachine", {"name"});
    if (!listed) {
        return std::move(listed).error();
    }
    std::vector<std::string> morefs;
    for (const Vim::VimObjectProperties& object : listed.value()) {
        if (object.get("name") == name) {
            morefs.push_back(object.moref.value);
        }
    }
    return morefs;
}

namespace {

const char* powerStateName(Vim::VimPowerState state)
{
    switch (state) {
        case Vim::VimPowerState::PoweredOn: return "poweredOn";
        case Vim::VimPowerState::PoweredOff: return "poweredOff";
        case Vim::VimPowerState::Suspended: return "suspended";
        case Vim::VimPowerState::Unknown: break;
    }
    return "unknown";
}

/// `disk` as change tracking sees it; `vm` gives the hardware version its eligibility depends on.
VSphereCbtDisk toCbtDisk(Vim::VimSession& session, const Vim::VimVmInfo& vm, const Vim::VimDiskInfo& disk)
{
    VSphereCbtDisk out;
    out.key = disk.key;
    out.capacityBytes = disk.capacityBytes;
    out.fileName = disk.rawFileName;
    out.backingType = disk.backingType;
    out.diskMode = disk.diskMode;
    out.changeId = disk.changeId.value_or("");
    out.hasDeltas = !disk.parents.empty();
    // Whether CBT could cover the disk once it is on: checkEligible() with the VM's switch taken as on.
    Vim::VimVmInfo enabled = vm;
    enabled.changeTrackingEnabled = true;
    if (const Error eligible = Vim::CbtQuery(session).checkEligible(enabled, disk); !eligible.ok()) {
        out.cbtUnsupportedReason = eligible.message();
    }
    return out;
}

} // namespace

Result<VSphereCbtVm> describeChangeTracking(ClientConnection& connection, const PublicVmLocator& vm)
{
    auto opened = openVm(connection, vm);
    if (!opened) {
        return std::move(opened).error();
    }
    Vim::VimSession& session = *opened.value().session;
    auto info = Vim::VimInventory(session).describeVm(opened.value().vm);
    if (!info) {
        return std::move(info).error();
    }
    pugi::xml_document storage;
    auto values =
        vmProperties(session, opened.value().vm, {"guest.toolsRunningStatus", "runtime.consolidationNeeded"}, storage);
    if (!values) {
        return std::move(values).error();
    }

    VSphereCbtVm out;
    out.moref = opened.value().vm.value;
    out.name = info.value().name;
    out.configUuid = info.value().configUuid;
    out.powerState = powerStateName(info.value().powerState);
    out.hwVersion = info.value().hwVersion;
    out.changeTrackingEnabled = info.value().changeTrackingEnabled;
    out.toolsRunningStatus = values.value()[0].text().as_string();
    out.consolidationNeeded = values.value()[1].text().as_bool();
    for (const Vim::VimDiskInfo& disk : info.value().disks) {
        out.disks.push_back(toCbtDisk(session, info.value(), disk));
    }
    return out;
}

Result<std::vector<VSphereCbtDisk>> describeSnapshotChangeTracking(ClientConnection& connection,
                                                                   const PublicVmLocator& vm,
                                                                   const std::string& snapshotMoref)
{
    if (snapshotMoref.empty()) {
        return Error(ErrorCode::InvalidArgument, "no snapshot moref to describe");
    }
    auto opened = openVm(connection, vm);
    if (!opened) {
        return std::move(opened).error();
    }
    Vim::VimSession& session = *opened.value().session;
    Vim::VimInventory inventory(session);
    auto info = inventory.describeVm(opened.value().vm);
    if (!info) {
        return std::move(info).error();
    }
    auto disks = inventory.describeSnapshotDisks(Vim::MoRef{"VirtualMachineSnapshot", snapshotMoref});
    if (!disks) {
        return std::move(disks).error();
    }
    std::vector<VSphereCbtDisk> out;
    for (const Vim::VimDiskInfo& disk : disks.value()) {
        out.push_back(toCbtDisk(session, info.value(), disk));
    }
    return out;
}

Error enableChangeTracking(ClientConnection& connection, const PublicVmLocator& vm)
{
    auto opened = openVm(connection, vm);
    if (!opened) {
        return std::move(opened).error();
    }
    logger()->info("enabling changed block tracking on VM {}", opened.value().vm.value);
    pugi::xml_document request = Vim::makeVimRequest("ReconfigVM_Task", opened.value().vm);
    request.document_element().append_child("spec").append_child("changeTrackingEnabled").text() = "true";
    if (auto done = runTask(*opened.value().session, request, "ReconfigVM_Task"); !done) {
        return Error(done.error().code(), "enabling changed block tracking failed: " + done.error().message());
    }
    return {};
}

Result<std::vector<DiskExtent>> queryChangedDiskAreas(ClientConnection& connection, const PublicVmLocator& vm,
                                                      const std::string& snapshotMoref,
                                                      const std::string& deviceKey, const std::string& changeId,
                                                      std::uint64_t capacityBytes)
{
    if (deviceKey.empty() || changeId.empty()) {
        return Error(ErrorCode::InvalidArgument, "a changed-area query needs a disk key and a change id");
    }
    auto opened = openVm(connection, vm);
    if (!opened) {
        return std::move(opened).error();
    }
    Vim::MoRef snapshot;
    if (!snapshotMoref.empty()) {
        snapshot = Vim::MoRef{"VirtualMachineSnapshot", snapshotMoref};
    }
    auto areas = Vim::CbtQuery(*opened.value().session)
                     .queryChangedExtents(opened.value().vm, snapshot, deviceKey, changeId, capacityBytes);
    if (!areas) {
        // SoapClient reports a fault as IoError with this prefix; the caller must tell "vSphere refused
        // this change id" (reseed) from "could not ask" (retry), so the fault gets its own code.
        if (areas.error().code() == ErrorCode::ChangeIdRefused ||
            areas.error().message().rfind("vSphere SOAP fault", 0) == 0) {
            return Error(ErrorCode::InvalidArgument, "QueryChangedDiskAreas refused: " + areas.error().message());
        }
        return std::move(areas).error();
    }
    std::vector<DiskExtent> out;
    for (const Vim::Extent& extent : Vim::mergeExtents(std::move(areas).value())) {
        out.push_back(DiskExtent{extent.start, extent.length});
    }
    return out;
}

} // namespace VSphereSoap::Detail
