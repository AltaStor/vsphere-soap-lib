// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)

// RAII vSphere Web Services login session

#pragma once

// RAII vSphere Web Services session: RetrieveServiceContent + Login on open(), Logout on destruction.
// Analogous role to VimSession's namesake concept in every VIM client (govc, pyvmomi's SmartConnect,
// ...): the thing every other VIM call is made through.

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>

#include "vsphere-soap/vim/SoapClient.hpp"
#include "vsphere-soap/vim/VimTypes.hpp"
#include "vsphere-soap/Result.hpp"

namespace VSphereSoap::Vim {

using VSphereSoap::Result;

class VimSession {
public:
    /// Connects `soap` (RetrieveServiceContent) and logs in with `username`/`password`.
    /// Switches `soap` to the server's own API version, so later calls get every field the server has.
    /// `soap` must outlive the returned session.
    /// Fails with `ErrorCode::IoError` on transport/auth failure, `ErrorCode::InvalidFormat` if
    /// RetrieveServiceContent's response is missing an expected MoRef.
    ///
    static Result<std::unique_ptr<VimSession>> open(SoapClient& soap, std::string username,
                                                                     std::string password);

    /// Logs out (best-effort, swallowed on failure; matches the destructor discipline `SnapshotScope`
    /// also follows: never throws, never surfaces a cleanup failure to the caller).
    ~VimSession();

    VimSession(const VimSession&) = delete;
    VimSession& operator=(const VimSession&) = delete;
    VimSession(VimSession&&) = delete;
    VimSession& operator=(VimSession&&) = delete;

    const MoRef& propertyCollector() const noexcept { return m_propertyCollector; }
    const MoRef& rootFolder() const noexcept { return m_rootFolder; }
    const MoRef& searchIndex() const noexcept { return m_searchIndex; }
    /// Whether the server is a vCenter (`about.apiType` "VirtualCenter"), not an ESXi host.
    bool isVcenter() const noexcept { return m_vcenter; }
    /// `ServiceContent.ovfManager`: present on every real ESXi/vCenter, but not treated as a hard
    /// `open()` precondition the way root folder/property collector/search index/session manager are,
    /// since only the HttpNfcLease import path needs it; empty if the server somehow omitted it, which
    /// callers of that path should treat as a loud failure rather than this class guessing at
    /// a fallback.
    ///
    const MoRef& ovfManager() const noexcept { return m_ovfManager; }

    /// `ServiceContent.fileManager`: same not-a-hard-precondition treatment as `ovfManager()` above;
    /// only the datastore-file-move step of the disk-attach flow needs it.
    const MoRef& fileManager() const noexcept { return m_fileManager; }

    /// `ServiceContent.virtualDiskManager`; same not-a-hard-precondition treatment; only
    /// the eager-zeroed-thick post-import fixup (`EagerZeroVirtualDisk_Task`, see DiskAttach.cpp) needs
    /// it, since `HttpNfcLease`'s own `diskProvisioning` isn't reliably honored by every ESXi/vCenter
    /// version for that specific provisioning type (confirmed live: a real vCenter accepted the request
    /// but the resulting disk was not actually eager-zeroed).
    ///
    const MoRef& virtualDiskManager() const noexcept { return m_virtualDiskManager; }

    /// `ServiceContent.viewManager`: same not-a-hard-precondition treatment; only
    /// `VimInventory::listObjects()` (a ContainerView over the whole inventory) needs it.
    const MoRef& viewManager() const noexcept { return m_viewManager; }

    /// Forwards to the underlying `SoapClient::host()`: see that accessor's doc comment.
    /// Exposed here so callers that only hold a `VimSession&` (e.g. `HttpNfcLeaseSession`) don't need
    /// their own `SoapClient&`.
    const std::string& soapHost() const noexcept { return m_soap.host(); }

    /// Posts `requestNode` (see `SoapClient::call`) through this session. vSphere sessions expire
    /// server-side; if the call faults with `NotAuthenticated`, this re-`Login`s once and retries
    /// the same call before giving up.
    /// `faultInfo`, if non-null, is filled in when the call failed with a SOAP fault, and left alone otherwise.
    /// Calls of several threads run one after another.
    Result<pugi::xml_document> call(const pugi::xml_node& requestNode, SoapFaultInfo* faultInfo = nullptr);

    /// Makes a cheap call (`CurrentTime`) every `interval` on a thread of its own, until this session ends: a server
    /// ends a session that made no call for its timeout, 30 minutes by default, however much is being read or
    /// written with its cookie. One that has ended all the same is logged in again. A second start changes nothing.
    /// Ends by itself when the server refuses the login, so that a changed password does not lock the account.
    /// The transport must take requests from several threads, as `HttpTransportAdapter` does.
    void startKeepAlive(std::chrono::milliseconds interval = std::chrono::minutes(5));
    void stopKeepAlive();

    /// The cookie for requests made outside this class, such as datastore reads (see `SoapClient::sessionCookie()`).
    /// It changes when the session is logged in again. May be called from any thread.
    std::string sessionCookie() const { return m_soap.sessionCookie(); }

    /// The cookie to go on with after the server answered a request that carried `refused` with HTTP 401.
    /// Logs in again if the session has ended, once however many threads ask. The answer is `refused` itself when
    /// the session is alive, so the refusal has another reason. May be called from any thread.
    Result<std::string> renewCookie(const std::string& refused);

    /// What ends this session's waits and the calls that only read (see `SoapClient::setStopToken()`).
    void setStopToken(std::stop_token token)
    {
        const std::lock_guard lock(m_mutex);
        m_soap.setStopToken(std::move(token));
    }
    const std::stop_token& stopToken() const noexcept { return m_soap.stopToken(); }

    /// Told the state of every vSphere task waited for: what it does, e.g.
    /// "VirtualDiskManager.eagerZeroVirtualDisk", and its percentage, every few seconds.
    using TaskProgress = std::function<void(const std::string& operation, int percent)>;
    void setTaskProgress(TaskProgress progress) { m_taskProgress = std::move(progress); }
    const TaskProgress& taskProgress() const noexcept { return m_taskProgress; }

    /// Keeps a stop from ending what is done during its lifetime: cleaning up is what a stop asks for.
    /// Not for a session that other threads use at the same time, its own keep-alive aside.
    class IgnoreStop {
    public:
        explicit IgnoreStop(VimSession& session) : m_session(session), m_token(session.stopToken())
        {
            session.setStopToken({});
        }
        ~IgnoreStop() { m_session.setStopToken(std::move(m_token)); }
        IgnoreStop(const IgnoreStop&) = delete;
        IgnoreStop& operator=(const IgnoreStop&) = delete;

    private:
        VimSession& m_session;
        std::stop_token m_token;
    };

private:
    VimSession(SoapClient& soap, std::string username, std::string password, MoRef propertyCollector,
               MoRef rootFolder, MoRef searchIndex, MoRef sessionManager, MoRef ovfManager, MoRef fileManager,
               MoRef virtualDiskManager, MoRef viewManager);

    Error login();
    void logoutBestEffort() noexcept;
    /// `call()` for a caller that holds `m_mutex`.
    Result<pugi::xml_document> callLocked(const pugi::xml_node& requestNode, SoapFaultInfo* faultInfo);

    std::mutex m_mutex; // the calls through m_soap, and what login() leaves behind
    /// The cookie of the session that could not be replaced because the server refused the login, and why.
    std::string m_deadCookie;
    Error m_loginRefusal;
    SoapClient& m_soap;
    std::string m_username;
    std::string m_password;
    MoRef m_propertyCollector;
    MoRef m_rootFolder;
    MoRef m_searchIndex;
    MoRef m_sessionManager;
    MoRef m_ovfManager;
    MoRef m_fileManager;
    MoRef m_virtualDiskManager;
    MoRef m_viewManager;
    bool m_loggedIn = false;
    bool m_vcenter = false;
    TaskProgress m_taskProgress;
    std::jthread m_keepAlive;
};

} // namespace VSphereSoap::Vim
