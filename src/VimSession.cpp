// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)

// RAII vSphere Web Services login session

#include "vsphere-soap/vim/VimSession.hpp"

#include <string_view>
#include <system_error>

#include "SoapLog.hpp"
#include "StopWait.hpp"
#include "vsphere-soap/Error.hpp"

namespace VSphereSoap::Vim {

using Detail::logger;

using VSphereSoap::Error;
using VSphereSoap::ErrorCode;

namespace {

// The ServiceInstance is a fixed, well-known MoRef: every VIM client (govc, pyvmomi, ...) starts here;
// it's not discovered, it's a constant of the API.
const MoRef kServiceInstance{"ServiceInstance", "ServiceInstance"};

// "8.0.3.0" or "6.7": digits separated by single dots, which is also what makes it safe to put in a header.
bool isApiVersion(std::string_view version)
{
    bool expectDigit = true;
    for (const char c : version) {
        if (c == '.' && !expectDigit) {
            expectDigit = true;
            continue;
        }
        if (c < '0' || c > '9') {
            return false;
        }
        expectDigit = false;
    }
    return !expectDigit;
}

// Whether the properties asked for are missing because the session has ended: RetrievePropertiesEx answers a caller
// that is not logged in without a fault, and gives NotAuthenticated as the reason of each property left out.
bool answersNobody(const pugi::xml_document& response)
{
    const pugi::xml_node result = returnval(soapBodyContent(response));
    for (pugi::xml_node object = result.child("objects"); object; object = object.next_sibling("objects")) {
        for (pugi::xml_node missing = object.child("missingSet"); missing; missing = missing.next_sibling("missingSet")) {
            const std::string_view type = missing.child("fault").child("fault").attribute("xsi:type").as_string();
            if (type.substr(type.find(':') + 1) == "NotAuthenticated") {
                return true;
            }
        }
    }
    return false;
}

} // namespace

Result<std::unique_ptr<VimSession>> VimSession::open(SoapClient& soap, std::string username, std::string password)
{
    logger()->debug("retrieving ServiceContent for {}", username);
    const pugi::xml_document request = makeVimRequest("RetrieveServiceContent", kServiceInstance);
    auto callResult = soap.call(request.document_element());
    if (!callResult) {
        return std::move(callResult).error();
    }

    const pugi::xml_node responseElement = soapBodyContent(callResult.value());
    const pugi::xml_node serviceContent = returnval(responseElement);
    if (!serviceContent) {
        return Error(ErrorCode::InvalidFormat, "RetrieveServiceContent response missing <returnval>");
    }

    // The server's newest version is always one it accepts.
    // Without it the client stays on the baseline, which only costs fields newer than that.
    const std::string apiVersion = serviceContent.child("about").child("apiVersion").text().as_string();
    if (isApiVersion(apiVersion)) {
        soap.setApiVersion(apiVersion);
        logger()->debug("using vim25 API version {}", apiVersion);
    } else {
        logger()->warn("server reports no usable API version ('{}'), staying on {}", apiVersion, soap.apiVersion());
    }

    MoRef rootFolder = parseMoRef(serviceContent.child("rootFolder"));
    MoRef propertyCollector = parseMoRef(serviceContent.child("propertyCollector"));
    MoRef searchIndex = parseMoRef(serviceContent.child("searchIndex"));
    MoRef sessionManager = parseMoRef(serviceContent.child("sessionManager"));
    MoRef ovfManager = parseMoRef(serviceContent.child("ovfManager"));
    MoRef fileManager = parseMoRef(serviceContent.child("fileManager"));
    MoRef virtualDiskManager = parseMoRef(serviceContent.child("virtualDiskManager"));
    MoRef viewManager = parseMoRef(serviceContent.child("viewManager"));
    if (rootFolder.empty() || propertyCollector.empty() || searchIndex.empty() || sessionManager.empty()) {
        return Error(ErrorCode::InvalidFormat,
                     "RetrieveServiceContent response missing rootFolder/propertyCollector/searchIndex/"
                     "sessionManager");
    }

    // Not std::make_unique: VimSession's constructor is private (open() is the only entry point).
    std::unique_ptr<VimSession> session(new VimSession(soap, std::move(username), std::move(password),
                                                          std::move(propertyCollector), std::move(rootFolder),
                                                          std::move(searchIndex), std::move(sessionManager),
                                                          std::move(ovfManager), std::move(fileManager),
                                                          std::move(virtualDiskManager), std::move(viewManager)));

    session->m_vcenter =
        std::string_view(serviceContent.child("about").child("apiType").text().as_string()) == "VirtualCenter";

    Error loginResult = session->login();
    if (!loginResult.ok()) {
        return loginResult;
    }

    return session;
}

VimSession::VimSession(SoapClient& soap, std::string username, std::string password, MoRef propertyCollector,
                        MoRef rootFolder, MoRef searchIndex, MoRef sessionManager, MoRef ovfManager,
                        MoRef fileManager, MoRef virtualDiskManager, MoRef viewManager)
    : m_soap(soap), m_username(std::move(username)), m_password(std::move(password)),
      m_propertyCollector(std::move(propertyCollector)), m_rootFolder(std::move(rootFolder)),
      m_searchIndex(std::move(searchIndex)), m_sessionManager(std::move(sessionManager)),
      m_ovfManager(std::move(ovfManager)), m_fileManager(std::move(fileManager)),
      m_virtualDiskManager(std::move(virtualDiskManager)), m_viewManager(std::move(viewManager)) {}

VimSession::~VimSession()
{
    stopKeepAlive();
    if (m_loggedIn) {
        logoutBestEffort();
    }
}

Error VimSession::login()
{
    logger()->debug("logging in as {}", m_username);
    pugi::xml_document request = makeVimRequest("Login", m_sessionManager);
    pugi::xml_node op = request.document_element();
    op.append_child("userName").text() = m_username.c_str();
    op.append_child("password").text() = m_password.c_str();

    SoapFaultInfo fault;
    auto callResult = m_soap.call(op, &fault);
    if (!callResult) {
        logger()->warn("SOAP login as {} failed: {}", m_username, callResult.error().toString());
        if (!fault.typeName.empty()) {
            m_deadCookie = m_soap.sessionCookie();
            m_loginRefusal = callResult.error();
        }
        return std::move(callResult).error();
    }
    m_loggedIn = true;
    m_deadCookie.clear();
    m_loginRefusal = {};
    logger()->debug("logged in as {}", m_username);
    return {};
}

void VimSession::logoutBestEffort() noexcept
{
    try {
        logger()->debug("logging out ({})", m_username);
        const pugi::xml_document request = makeVimRequest("Logout", m_sessionManager);
        // best-effort: result intentionally unchecked
        (void)m_soap.call(request.document_element());
    } catch (...) {
        // Never propagate out of a destructor; a failed Logout just leaves the session to expire
        // server-side on its own.
    }
}

Result<pugi::xml_document> VimSession::call(const pugi::xml_node& requestNode, SoapFaultInfo* faultInfo)
{
    const std::lock_guard lock(m_mutex);
    return callLocked(requestNode, faultInfo);
}

void VimSession::startKeepAlive(std::chrono::milliseconds interval)
{
    if (m_keepAlive.joinable()) {
        return;
    }
    try {
        m_keepAlive = std::jthread([this, interval](const std::stop_token& stop) {
            const pugi::xml_document request = makeVimRequest("CurrentTime", kServiceInstance);
            while (Detail::sleepUnlessStopped(interval, stop)) {
                const std::lock_guard lock(m_mutex);
                // A failure is logged by the call; the next one tries again, as a server may be restarting.
                if (!callLocked(request.document_element(), nullptr) && !m_loginRefusal.ok()) {
                    logger()->warn("the server refuses to log {} in again; the session is no longer kept alive",
                                   m_username);
                    return;
                }
            }
        });
    } catch (const std::system_error& e) {
        logger()->warn("the session is not kept alive: {}", e.what());
    }
}

void VimSession::stopKeepAlive()
{
    m_keepAlive.request_stop();
    if (m_keepAlive.joinable()) {
        m_keepAlive.join();
    }
}

Result<std::string> VimSession::renewCookie(const std::string& refused)
{
    const std::lock_guard lock(m_mutex);
    if (std::string current = m_soap.sessionCookie(); current != refused) {
        return current; // another thread was first
    }
    if (!m_loginRefusal.ok() && m_deadCookie == refused) {
        return m_loginRefusal;
    }
    const pugi::xml_document request = makeVimRequest("CurrentTime", kServiceInstance);
    auto alive = callLocked(request.document_element(), nullptr);
    std::string current = m_soap.sessionCookie();
    // A new login is what counts, even if the server then refuses the call itself.
    if (!alive && (current == refused || !m_loginRefusal.ok())) {
        return std::move(alive).error();
    }
    return current;
}

Result<pugi::xml_document> VimSession::callLocked(const pugi::xml_node& requestNode, SoapFaultInfo* faultInfo)
{
    SoapFaultInfo fault;
    auto result = m_soap.call(requestNode, &fault);
    if (result && !answersNobody(result.value())) {
        return result;
    }
    if (!result && fault.typeName != "NotAuthenticated") {
        if (faultInfo != nullptr) {
            *faultInfo = std::move(fault);
        }
        return std::move(result).error();
    }

    logger()->info("session not authenticated for {}, re-logging in and retrying", requestNode.name());
    Error reloginResult = login();
    if (!reloginResult.ok()) {
        return reloginResult;
    }
    auto again = m_soap.call(requestNode, faultInfo);
    if (again && answersNobody(again.value())) {
        return Error(ErrorCode::IoError, std::string("the server does not accept the new session for ") +
                                             requestNode.name() + " (NotAuthenticated)");
    }
    return again;
}

} // namespace VSphereSoap::Vim
