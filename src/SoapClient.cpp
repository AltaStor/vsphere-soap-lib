// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)

// vSphere Web Services SOAP client

#include "vsphere-soap/vim/SoapClient.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <sstream>

#include "SoapLog.hpp"

namespace VSphereSoap::Vim {

using Detail::logger;

namespace {

bool headerNameEquals(const std::string& name, std::string_view target)
{
    return name.size() == target.size() &&
           std::equal(name.begin(), name.end(), target.begin(), [](char a, char b) {
               return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
           });
}

// "vmware_soap_session=\"...\"; Path=/; HttpOnly; Secure" -> "vmware_soap_session=\"...\"".
std::string firstCookiePair(const std::string& setCookieValue)
{
    const auto semicolon = setCookieValue.find(';');
    return semicolon == std::string::npos ? setCookieValue : setCookieValue.substr(0, semicolon);
}

// "soapenv:Body" -> "Body"; "Body" -> "Body".
// SOAP responses are free to use any prefix (or none) for the envelope namespace, so every name
// comparison in this file goes through this rather than matching a fixed prefix.
std::string_view localName(std::string_view qualifiedName)
{
    const auto colon = qualifiedName.find(':');
    return colon == std::string_view::npos ? qualifiedName : qualifiedName.substr(colon + 1);
}

// Whether `operation` only reads, so that the server may get it twice and nothing is lost when it is given up.
bool onlyReads(std::string_view operation)
{
    return operation.starts_with("Retrieve") || operation.starts_with("Find") || operation.starts_with("Query") ||
           operation == "CurrentTime";
}

// The VIM type of the fault in `detail`, e.g. "NotAuthenticated" for
// <NotAuthenticatedFault xsi:type="NotAuthenticated">: the element is named after the message a method declares.
std::string faultType(const pugi::xml_node& detail)
{
    const pugi::xml_node fault = detail.first_child();
    const std::string_view type = fault.attribute("xsi:type").as_string();
    return std::string(localName(type.empty() ? std::string_view(fault.name()) : type));
}

// The first child of `node` with this name, whatever its namespace prefix is.
pugi::xml_node childNamed(const pugi::xml_node& node, std::string_view name)
{
    return node.find_child([name](const pugi::xml_node& child) { return localName(child.name()) == name; });
}

// Everything a caller may want to know about the fault in `body`.
SoapFaultInfo readFault(const pugi::xml_node& body)
{
    SoapFaultInfo info;
    info.typeName = faultType(body.child("detail"));
    info.faultString = body.child("faultstring").text().as_string();
    const pugi::xml_node fault = body.child("detail").first_child();
    for (const pugi::xml_node& child : fault.children()) {
        if (localName(child.name()) == "faultMessage") {
            info.messages.push_back({childNamed(child, "key").text().as_string(),
                                     childNamed(child, "message").text().as_string()});
        }
    }
    info.invalidProperty = childNamed(fault, "invalidProperty").text().as_string();
    return info;
}

} // namespace

pugi::xml_node soapBodyContent(const pugi::xml_document& doc)
{
    for (pugi::xml_node envelope = doc.first_child(); envelope; envelope = envelope.next_sibling()) {
        if (localName(envelope.name()) != "Envelope") {
            continue;
        }
        for (pugi::xml_node body = envelope.first_child(); body; body = body.next_sibling()) {
            if (localName(body.name()) == "Body") {
                return body.first_child();
            }
        }
    }
    return {};
}

SoapClient::SoapClient(IHttpTransport& transport, std::string host, std::string path)
    : m_transport(transport), m_host(std::move(host)), m_path(std::move(path)) {}

Result<pugi::xml_document> SoapClient::call(const pugi::xml_node& requestNode, SoapFaultInfo* faultInfo)
{
    const auto start = std::chrono::steady_clock::now();
    const std::string_view operation = localName(requestNode.name());
    logger()->debug("-> {} {} (vim25/{})", m_host, operation, m_apiVersion);
    pugi::xml_document envelope;
    pugi::xml_node envelopeNode = envelope.append_child("soapenv:Envelope");
    envelopeNode.append_attribute("xmlns:soapenv") = "http://schemas.xmlsoap.org/soap/envelope/";
    pugi::xml_node bodyNode = envelopeNode.append_child("soapenv:Body");
    bodyNode.append_copy(requestNode);

    std::ostringstream requestXml;
    envelope.save(requestXml, "", pugi::format_raw | pugi::format_no_declaration);

    std::vector<HttpHeader> headers{
        {"Content-Type", "text/xml; charset=utf-8"},
        {"SOAPAction", "urn:vim25/" + m_apiVersion},
    };
    if (std::string cookie = sessionCookie(); !cookie.empty()) {
        headers.push_back({"Cookie", std::move(cookie)});
    }

    auto responseResult = onlyReads(operation)
                              ? m_transport.requestPostRead(m_path, headers, requestXml.str(), m_stopToken)
                              : m_transport.request(HttpMethod::Post, m_path, headers, requestXml.str());
    if (!responseResult) {
        if (responseResult.error().code() == ErrorCode::Cancelled) {
            logger()->debug("{} {} was stopped", m_host, operation);
            return std::move(responseResult).error();
        }
        logger()->warn("{} {} failed: {}", m_host, operation, responseResult.error().toString());
        return std::move(responseResult).error();
    }
    const HttpResponse& response = responseResult.value();

    for (const auto& header : response.headers) {
        if (headerNameEquals(header.name, "Set-Cookie")) {
            const std::lock_guard lock(m_cookieMutex);
            m_sessionCookie = firstCookiePair(header.value);
            break; // vSphere sets exactly one session cookie worth carrying forward.
        }
    }

    pugi::xml_document doc;
    const pugi::xml_parse_result parseResult = doc.load_string(response.body.c_str());
    if (!parseResult) {
        return Error(ErrorCode::InvalidFormat, "invalid SOAP XML response from " + m_host + m_path + ": " +
                                                    parseResult.description());
    }

    pugi::xml_node bodyContent = soapBodyContent(doc);
    if (!bodyContent) {
        return Error(ErrorCode::InvalidFormat,
                     "SOAP response from " + m_host + m_path + " has no <Body> element (HTTP " +
                         std::to_string(response.status) + ")");
    }

    if (localName(bodyContent.name()) == "Fault") {
        SoapFaultInfo fault = readFault(bodyContent);
        const std::string typeName = fault.typeName;
        const std::string faultString = fault.faultString;
        if (faultInfo != nullptr) {
            *faultInfo = std::move(fault);
        }
        logger()->warn("{} {} returned a SOAP fault{}: {}", m_host, operation,
                        typeName.empty() ? "" : " (" + typeName + ")", faultString);
        return Error(ErrorCode::IoError, "vSphere SOAP fault" + (typeName.empty() ? "" : " (" + typeName + ")") +
                                              " from " + m_host + m_path + ": " + faultString);
    }

    logger()->debug("<- {} {} (HTTP {}) in {:.1f}ms", m_host, operation, response.status,
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    return doc;
}

} // namespace VSphereSoap::Vim
