// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)

// Listing the folders of a datastore

#include "vsphere-soap/VSphereDatastoreBrowse.hpp"

#include <algorithm>
#include <string_view>

#include "SoapLog.hpp"
#include "TaskWait.hpp"
#include "VimConnection.hpp"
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

// `info.result` of a finished search task: the folders it found, as names.
Result<std::vector<std::string>> searchResultNames(VimSession& session, const MoRef& task)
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
    std::vector<std::string> names;
    const pugi::xml_node objects = returnval(soapBodyContent(call.value())).child("objects");
    for (pugi::xml_node prop = objects.child("propSet"); prop; prop = prop.next_sibling("propSet")) {
        if (std::string_view(prop.child("name").text().as_string()) != "info.result") {
            continue;
        }
        for (pugi::xml_node file = prop.child("val").child("file"); file; file = file.next_sibling("file")) {
            std::string name = file.child("path").text().as_string();
            if (!name.empty()) {
                names.push_back(std::move(name));
            }
        }
    }
    return names;
}

// The names of the folders right inside `datastorePath`, hidden ones too.
Result<std::vector<std::string>> searchFolders(VimSession& session, const std::string& browser,
                                               const std::string& datastorePath)
{
    pugi::xml_document request = makeVimRequest("SearchDatastore_Task", MoRef{"HostDatastoreBrowser", browser});
    pugi::xml_node op = request.document_element();
    // The query is a polymorphic FileQuery, given the XML Schema way.
    op.append_attribute("xmlns:xsi") = "http://www.w3.org/2001/XMLSchema-instance";
    op.append_child("datastorePath").text() = datastorePath.c_str();
    pugi::xml_node spec = op.append_child("searchSpec");
    spec.append_child("query").append_attribute("xsi:type") = "FolderFileQuery";
    pugi::xml_node details = spec.append_child("details");
    details.append_child("fileType").text() = true;
    details.append_child("fileSize").text() = false;
    details.append_child("modification").text() = false;
    details.append_child("fileOwner").text() = false;
    auto call = session.call(op);
    if (!call) {
        return std::move(call).error();
    }
    const MoRef task = parseMoRef(returnval(soapBodyContent(call.value())));
    if (auto waited = Detail::waitForVimTask(session, task); !waited) {
        return std::move(waited).error();
    }
    return searchResultNames(session, task);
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
    auto names = searchFolders(session, browser, datastorePath);
    if (!names) {
        if (notFound(names.error())) {
            return std::optional<std::vector<DatastoreFolder>>();
        }
        // vCenter refuses the path of a file as an incorrect searchSpec, where ESXi says it was not found. The
        // folder above tells: when it can be listed and has no such folder, there is none.
        if (!inner.empty()) {
            const auto slash = inner.rfind('/');
            const std::string above = slash == std::string::npos ? std::string() : inner.substr(0, slash);
            const std::string name = slash == std::string::npos ? inner : inner.substr(slash + 1);
            const auto siblings = searchFolders(session, browser, datastorePathOf(storeName, above));
            if (siblings && std::find(siblings.value().begin(), siblings.value().end(), name) == siblings.value().end()) {
                return std::optional<std::vector<DatastoreFolder>>();
            }
        }
        return std::move(names).error();
    }
    for (std::string& name : names.value()) {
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

} // namespace VSphereSoap
