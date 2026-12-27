// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)

// Unit tests for the vSphere login session

// The session reads ServiceContent on the baseline API version, then switches the client to the version the
// server reports, so every later call is answered in the server's own version.

#include <gtest/gtest.h>

#include "vsphere-soap/vim/SoapClient.hpp"
#include "vsphere-soap/vim/VimSession.hpp"
#include "fake_http_transport.hpp"

namespace VSphereSoap::Detail {
namespace {

using namespace VSphereSoap::Vim;

using Test::FakeHttpTransport;

HttpResponse xmlResponse(const std::string& responseElement)
{
    HttpResponse response;
    response.status = 200;
    response.body = "<soapenv:Envelope xmlns:soapenv=\"http://schemas.xmlsoap.org/soap/envelope/\"><soapenv:Body>" +
                    responseElement + "</soapenv:Body></soapenv:Envelope>";
    return response;
}

// Scripts a vCenter whose ServiceContent carries `aboutFields` inside <about>, and a Login that succeeds.
void scriptServer(FakeHttpTransport& transport, const std::string& aboutFields)
{
    transport.queueForOperation(
        "RetrieveServiceContent",
        xmlResponse("<RetrieveServiceContentResponse xmlns=\"urn:vim25\"><returnval>"
                    "<rootFolder type=\"Folder\">group-d1</rootFolder>"
                    "<propertyCollector type=\"PropertyCollector\">propertyCollector</propertyCollector>"
                    "<about>" + aboutFields + "</about>"
                    "<sessionManager type=\"SessionManager\">SessionManager</sessionManager>"
                    "<searchIndex type=\"SearchIndex\">SearchIndex</searchIndex>"
                    "</returnval></RetrieveServiceContentResponse>"));
    transport.queueForOperation("Login", xmlResponse("<LoginResponse xmlns=\"urn:vim25\"><returnval><key>k</key>"
                                                     "</returnval></LoginResponse>"));
}

// The SOAPAction header of the first request for `operation`, empty if it was never sent.
std::string soapActionOf(const FakeHttpTransport& transport, const std::string& operation)
{
    for (const auto& request : transport.m_requests) {
        if (FakeHttpTransport::operationOf(request.body) != operation) {
            continue;
        }
        for (const auto& header : request.headers) {
            if (header.name == "SOAPAction") {
                return header.value;
            }
        }
    }
    return {};
}

TEST(VimSessionTest, SwitchesToServerApiVersionAfterServiceContent)
{
    FakeHttpTransport transport;
    scriptServer(transport, "<apiType>VirtualCenter</apiType><apiVersion>8.0.3.0</apiVersion>");
    SoapClient soap(transport, "vcenter.example.com");

    auto session = VimSession::open(soap, "user", "pass");
    ASSERT_TRUE(session.hasValue()) << session.error().toString();

    EXPECT_EQ(soapActionOf(transport, "RetrieveServiceContent"), "urn:vim25/6.7");
    EXPECT_EQ(soapActionOf(transport, "Login"), "urn:vim25/8.0.3.0");
    EXPECT_EQ(soap.apiVersion(), "8.0.3.0");
}

TEST(VimSessionTest, StaysOnBaselineWithoutUsableApiVersion)
{
    const char* const aboutVariants[] = {
        "<apiType>HostAgent</apiType>",
        "<apiVersion></apiVersion>",
        "<apiVersion>8.0.</apiVersion>",
        "<apiVersion>8..0</apiVersion>",
        "<apiVersion>eight</apiVersion>",
        "<apiVersion>8.0.3.0\r\nX-Injected: 1</apiVersion>",
    };
    for (const char* about : aboutVariants) {
        SCOPED_TRACE(about);
        FakeHttpTransport transport;
        scriptServer(transport, about);
        SoapClient soap(transport, "vcenter.example.com");

        auto session = VimSession::open(soap, "user", "pass");
        ASSERT_TRUE(session.hasValue()) << session.error().toString();

        EXPECT_EQ(soapActionOf(transport, "Login"), "urn:vim25/6.7");
        EXPECT_EQ(soap.apiVersion(), "6.7");
    }
}

// The fault as ESXi and vCenter send it: the element is named after the message, its type is in xsi:type.
HttpResponse vimFault(const std::string& type, const std::string& message)
{
    HttpResponse response;
    response.status = 500;
    response.body = "<soapenv:Envelope xmlns:soapenv=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                    "xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\"><soapenv:Body><soapenv:Fault>"
                    "<faultcode>ServerFaultCode</faultcode><faultstring>" + message + "</faultstring><detail><" + type +
                    "Fault xmlns=\"urn:vim25\" xsi:type=\"" + type + "\"/></detail></soapenv:Fault></soapenv:Body>"
                    "</soapenv:Envelope>";
    return response;
}

HttpResponse loginResponse(const std::string& cookie)
{
    HttpResponse response = xmlResponse("<LoginResponse xmlns=\"urn:vim25\"><returnval><key>k</key></returnval>"
                                        "</LoginResponse>");
    response.headers.push_back({"Set-Cookie", "vmware_soap_session=\"" + cookie + "\"; Path=/; HttpOnly; Secure"});
    return response;
}

int countOf(const FakeHttpTransport& transport, const std::string& operation)
{
    int count = 0;
    for (const auto& request : transport.m_requests) {
        count += FakeHttpTransport::operationOf(request.body) == operation ? 1 : 0;
    }
    return count;
}

pugi::xml_document browseRequest()
{
    pugi::xml_document request;
    request.append_child("RetrievePropertiesEx").append_attribute("xmlns") = "urn:vim25";
    return request;
}

TEST(VimSessionTest, LogsInAgainAndRetriesWhenTheSessionHasExpired)
{
    FakeHttpTransport transport;
    scriptServer(transport, "<apiVersion>8.0.3.0</apiVersion>");
    transport.forgetOperation("Login");
    transport.queueForOperation("Login", loginResponse("first"));
    SoapClient soap(transport, "vcenter.example.com");
    auto session = VimSession::open(soap, "user", "pass");
    ASSERT_TRUE(session.hasValue()) << session.error().toString();

    transport.queueForOperation("RetrievePropertiesEx",
                                vimFault("NotAuthenticated", "The session is not authenticated."));
    transport.forgetOperation("Login"); // or the first answer comes again
    transport.queueForOperation("Login", loginResponse("second"));
    transport.queueForOperation("RetrievePropertiesEx",
                                xmlResponse("<RetrievePropertiesExResponse xmlns=\"urn:vim25\"/>"));

    SoapFaultInfo fault;
    auto result = session.value()->call(browseRequest().document_element(), &fault);
    ASSERT_TRUE(result.hasValue()) << result.error().toString();
    EXPECT_TRUE(fault.typeName.empty());
    EXPECT_EQ(countOf(transport, "Login"), 2);
    EXPECT_EQ(countOf(transport, "RetrievePropertiesEx"), 2);

    // The retry belongs to the new session, not to the expired one.
    std::string cookie;
    for (const auto& header : transport.m_requests.back().headers) {
        cookie = header.name == "Cookie" ? header.value : cookie;
    }
    EXPECT_EQ(cookie, "vmware_soap_session=\"second\"");
}

TEST(VimSessionTest, GivesUpWhenTheRetryIsNotAuthenticatedEither)
{
    FakeHttpTransport transport;
    scriptServer(transport, "<apiVersion>8.0.3.0</apiVersion>");
    SoapClient soap(transport, "vcenter.example.com");
    auto session = VimSession::open(soap, "user", "pass");
    ASSERT_TRUE(session.hasValue()) << session.error().toString();

    const HttpResponse expired = vimFault("NotAuthenticated", "The session is not authenticated.");
    transport.queueForOperation("RetrievePropertiesEx", expired);
    transport.forgetOperation("Login"); // or the first answer comes again
    transport.queueForOperation("Login", loginResponse("second"));
    transport.queueForOperation("RetrievePropertiesEx", expired);

    SoapFaultInfo fault;
    EXPECT_FALSE(session.value()->call(browseRequest().document_element(), &fault).hasValue());
    EXPECT_EQ(fault.typeName, "NotAuthenticated");
    EXPECT_EQ(countOf(transport, "Login"), 2);
    EXPECT_EQ(countOf(transport, "RetrievePropertiesEx"), 2);
}

TEST(VimSessionTest, DoesNotLogInAgainForAnotherFault)
{
    FakeHttpTransport transport;
    scriptServer(transport, "<apiVersion>8.0.3.0</apiVersion>");
    SoapClient soap(transport, "vcenter.example.com");
    auto session = VimSession::open(soap, "user", "pass");
    ASSERT_TRUE(session.hasValue()) << session.error().toString();

    transport.queueForOperation("RetrievePropertiesEx", vimFault("NoPermission", "Permission was denied."));

    SoapFaultInfo fault;
    EXPECT_FALSE(session.value()->call(browseRequest().document_element(), &fault).hasValue());
    EXPECT_EQ(fault.typeName, "NoPermission");
    EXPECT_EQ(countOf(transport, "Login"), 1);
    EXPECT_EQ(countOf(transport, "RetrievePropertiesEx"), 1);
}

} // namespace
} // namespace VSphereSoap::Detail
