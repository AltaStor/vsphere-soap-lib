// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)

// Listing the folders of a datastore

#include "vsphere-soap/VSphereDatastoreBrowse.hpp"

#include <algorithm>
#include <map>
#include <string_view>

#include "ClientOperations.hpp"
#include "DatastorePath.hpp"
#include "SoapLog.hpp"
#include "TaskWait.hpp"
#include "VimConnection.hpp"
#include "VmLookup.hpp"
#include "vsphere-soap/Error.hpp"
#include "vsphere-soap/vim/SoapClient.hpp"
#include "vsphere-soap/vim/VimInventory.hpp"
#include "vsphere-soap/vim/VimSession.hpp"
#include "vsphere-soap/vim/VimTypes.hpp"

namespace VSphereSoap {

namespace {

using namespace VSphereSoap::Vim;

std::string_view trimmed(std::string_view text)
{
    const auto first = text.find_first_not_of(" \t");
    if (first == std::string_view::npos) {
        return {};
    }
    const auto last = text.find_last_not_of(" \t");
    return text.substr(first, last - first + 1);
}

// Whether a failed search failed because what it was asked to search is not there. The task's error
// carries only its localized message ("File [ds] dir was not found"), so it is read from that.
bool notFound(const Error& error)
{
    const std::string& message = error.message();
    return message.find("was not found") != std::string::npos || message.find("FileNotFound") != std::string::npos;
}

// What a search found: a name, and the time of its last change when that was asked for.
struct FoundFile {
    std::string name;
    std::string modified;
};

// `info.result` of a finished search task.
Result<std::vector<FoundFile>> searchResult(VimSession& session, const MoRef& task)
{
    pugi::xml_document request = makeVimRequest("RetrievePropertiesEx", session.propertyCollector());
    pugi::xml_node op = request.document_element();
    pugi::xml_node specSet = op.append_child("specSet");
    pugi::xml_node propSet = specSet.append_child("propSet");
    propSet.append_child("type").text() = "Task";
    propSet.append_child("all").text() = "false";
    propSet.append_child("pathSet").text() = "info.result";
    pugi::xml_node obj = specSet.append_child("objectSet").append_child("obj");
    obj.append_attribute("type") = task.type.c_str();
    obj.text() = task.value.c_str();
    op.append_child("options");
    auto call = session.call(op);
    if (!call) {
        return std::move(call).error();
    }
    std::vector<FoundFile> found;
    const pugi::xml_node objects = returnval(soapBodyContent(call.value())).child("objects");
    for (pugi::xml_node prop = objects.child("propSet"); prop; prop = prop.next_sibling("propSet")) {
        if (std::string_view(prop.child("name").text().as_string()) != "info.result") {
            continue;
        }
        for (pugi::xml_node file = prop.child("val").child("file"); file; file = file.next_sibling("file")) {
            std::string name = file.child("path").text().as_string();
            if (!name.empty()) {
                found.push_back({std::move(name), file.child("modification").text().as_string()});
            }
        }
    }
    return found;
}

// What lies right inside `datastorePath`: its folders, hidden ones too, or else the files that match `pattern`
// with their times.
Result<std::vector<FoundFile>> searchFolder(VimSession& session, const std::string& browser,
                                            const std::string& datastorePath, const char* pattern = nullptr)
{
    pugi::xml_document request = makeVimRequest("SearchDatastore_Task", MoRef{"HostDatastoreBrowser", browser});
    pugi::xml_node op = request.document_element();
    // The query is a polymorphic FileQuery, given the XML Schema way.
    op.append_attribute("xmlns:xsi") = "http://www.w3.org/2001/XMLSchema-instance";
    op.append_child("datastorePath").text() = datastorePath.c_str();
    pugi::xml_node spec = op.append_child("searchSpec");
    if (pattern == nullptr) {
        spec.append_child("query").append_attribute("xsi:type") = "FolderFileQuery";
    }
    pugi::xml_node details = spec.append_child("details");
    details.append_child("fileType").text() = true;
    details.append_child("fileSize").text() = false;
    details.append_child("modification").text() = pattern != nullptr;
    details.append_child("fileOwner").text() = false;
    if (pattern != nullptr) {
        spec.append_child("matchPattern").text() = pattern;
    }
    auto call = session.call(op);
    if (!call) {
        return std::move(call).error();
    }
    const MoRef task = parseMoRef(returnval(soapBodyContent(call.value())));
    if (auto waited = Detail::waitForVimTask(session, task); !waited) {
        return std::move(waited).error();
    }
    return searchResult(session, task);
}

std::string datastorePathOf(const std::string& store, const std::string& inner)
{
    return "[" + store + "]" + (inner.empty() ? std::string() : " " + inner);
}

bool byName(const DatastoreFolder& a, const DatastoreFolder& b)
{
    return a.name < b.name;
}

} // namespace

std::optional<std::pair<std::string, std::string>> splitDatastoreFolder(std::string_view path)
{
    path = trimmed(path);
    if (path.empty()) {
        return std::nullopt;
    }
    std::string store;
    std::string inner;
    if (path.front() == '[') {
        const auto close = path.find(']');
        if (close == std::string_view::npos) {
            return std::nullopt;
        }
        store = std::string(trimmed(path.substr(1, close - 1)));
        inner = std::string(trimmed(path.substr(close + 1)));
    } else {
        std::string text(path);
        std::replace(text.begin(), text.end(), '\\', '/');
        const auto slash = text.find('/');
        store = std::string(trimmed(text.substr(0, slash)));
        inner = slash == std::string::npos ? std::string() : text.substr(slash + 1);
    }
    std::replace(inner.begin(), inner.end(), '\\', '/');
    const auto first = inner.find_first_not_of('/');
    const auto last = inner.find_last_not_of('/');
    inner = first == std::string::npos ? std::string() : inner.substr(first, last - first + 1);
    if (store.empty()) {
        return std::nullopt;
    }
    return std::make_pair(std::move(store), std::move(inner));
}

Result<std::optional<std::vector<DatastoreFolder>>> listDatastoreFolders(const ConnectParams& params,
                                                                         const std::string& path)
{
    Detail::ClientConnection connection(params);
    auto open = connection.get();
    if (!open) {
        return std::move(open).error();
    }
    VimSession& session = *open.value()->session;
    VimInventory inventory(session);
    auto stores = inventory.listObjects("Datastore", {"name", "browser", "summary.accessible"});
    if (!stores) {
        return std::move(stores).error();
    }

    std::vector<DatastoreFolder> folders;
    if (trimmed(path).empty()) {
        for (const VimObjectProperties& store : stores.value()) {
            const std::string name = store.get("name");
            if (!name.empty() && store.get("summary.accessible") != "false") {
                folders.push_back({name, "[" + name + "]"});
            }
        }
        std::sort(folders.begin(), folders.end(), byName);
        return std::optional<std::vector<DatastoreFolder>>(std::move(folders));
    }

    const auto split = splitDatastoreFolder(path);
    if (!split) {
        return Error(ErrorCode::InvalidArgument, "'" + path + "' is not a datastore path");
    }
    const auto& [storeName, inner] = *split;
    const auto store = std::find_if(stores.value().begin(), stores.value().end(),
                                    [&](const VimObjectProperties& s) { return s.get("name") == storeName; });
    if (store == stores.value().end()) {
        return std::optional<std::vector<DatastoreFolder>>();
    }
    const std::string browser = store->get("browser");
    if (browser.empty()) {
        return Error(ErrorCode::InvalidFormat, "datastore '" + storeName + "' has no datastore browser");
    }
    const std::string datastorePath = datastorePathOf(storeName, inner);
    auto found = searchFolder(session, browser, datastorePath);
    if (!found) {
        if (notFound(found.error())) {
            return std::optional<std::vector<DatastoreFolder>>();
        }
        // vCenter refuses the path of a file as an incorrect searchSpec, where ESXi says it was not found. The
        // folder above tells: when it can be listed and has no such folder, there is none.
        if (!inner.empty()) {
            const auto slash = inner.rfind('/');
            const std::string above = slash == std::string::npos ? std::string() : inner.substr(0, slash);
            const std::string name = slash == std::string::npos ? inner : inner.substr(slash + 1);
            const auto siblings = searchFolder(session, browser, datastorePathOf(storeName, above));
            if (siblings && std::none_of(siblings.value().begin(), siblings.value().end(),
                                         [&](const FoundFile& folder) { return folder.name == name; })) {
                return std::optional<std::vector<DatastoreFolder>>();
            }
        }
        return std::move(found).error();
    }
    for (FoundFile& folder : found.value()) {
        std::string& name = folder.name;
        if (name.front() == '.') {
            continue;
        }
        const std::string inside = inner.empty() ? name : inner + "/" + name;
        folders.push_back({std::move(name), "[" + storeName + "] " + inside});
    }
    std::sort(folders.begin(), folders.end(), byName);
    Detail::logger()->info("listed {} folder(s) in {}", folders.size(), datastorePath);
    return std::optional<std::vector<DatastoreFolder>>(std::move(folders));
}

namespace Detail {

Result<VSphereDiskFiles> describeDiskFiles(ClientConnection& connection, const PublicVmLocator& vm)
{
    if (Error unusable = checkVmLocator(vm, "vm"); !unusable.ok()) {
        return unusable;
    }
    auto open = connection.get();
    if (!open) {
        return std::move(open).error();
    }
    VimSession& session = *open.value()->session;
    VimInventory inventory(session);
    auto moref = findVm(inventory, vm, "vm");
    if (!moref) {
        return std::move(moref).error();
    }
    // Asked before the files are listed and after: a file's time has not moved yet while the VM runs, so a VM that
    // runs at either moment must not pass for one that is off.
    const PublicVmLocator same = PublicVmLocator::byMoref(moref.value().value);
    auto before = getVmPowerState(connection, same);
    if (!before) {
        return std::move(before).error();
    }
    auto info = inventory.describeVm(moref.value());
    if (!info) {
        return std::move(info).error();
    }

    VSphereDiskFiles out;
    std::map<std::string, std::string> times; // by datastore path
    std::vector<std::string> searched;
    std::optional<std::vector<VimObjectProperties>> stores;
    for (const VimDiskInfo& disk : info.value().disks) {
        VSphereDiskFile file;
        file.key = disk.key;
        file.hasDeltas = !disk.parents.empty();
        if (!disk.datastoreName.empty() && !disk.datastoreRelativePath.empty()) {
            const std::string flat = deriveFlatName(disk.datastoreRelativePath);
            const auto slash = flat.rfind('/');
            const std::string folder =
                datastorePathOf(disk.datastoreName, slash == std::string::npos ? std::string() : flat.substr(0, slash));
            file.datastorePath = datastorePathOf(disk.datastoreName, flat);
            if (std::find(searched.begin(), searched.end(), folder) == searched.end()) {
                searched.push_back(folder);
                if (!stores) {
                    auto listed = inventory.listObjects("Datastore", {"name", "browser"});
                    if (!listed) {
                        return std::move(listed).error();
                    }
                    stores = std::move(listed).value();
                }
                for (const VimObjectProperties& store : *stores) {
                    // Datacenters may have datastores of one name: only the right one has the folder.
                    if (decodeEntityName(store.get("name")) != disk.datastoreName) {
                        continue;
                    }
                    auto found = searchFolder(session, store.get("browser"), folder, "*-flat.vmdk");
                    if (!found) {
                        if (found.error().code() == ErrorCode::Cancelled) {
                            return std::move(found).error();
                        }
                        logger()->debug("the files in {} cannot be listed: {}", folder, found.error().toString());
                        continue;
                    }
                    const std::string prefix = folder + (slash == std::string::npos ? " " : "/");
                    for (const FoundFile& each : found.value()) {
                        times[prefix + each.name] = each.modified;
                    }
                }
            }
            if (const auto time = times.find(file.datastorePath); time != times.end()) {
                file.modified = time->second;
            }
        }
        out.disks.push_back(std::move(file));
    }

    auto after = getVmPowerState(connection, same);
    if (!after) {
        return std::move(after).error();
    }
    out.powerState = before.value() == "poweredOff" ? std::move(after).value() : std::move(before).value();
    return out;
}

} // namespace Detail
} // namespace VSphereSoap
