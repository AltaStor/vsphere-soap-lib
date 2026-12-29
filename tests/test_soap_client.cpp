// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)

// Unit tests for the vSphere SOAP client

#include <gtest/gtest.h>

#include "vsphere-soap/vim/SoapClient.hpp"
#include "fake_http_transport.hpp"

namespace VSphereSoap::Detail {
namespace {

using namespace VSphereSoap::Vim;

using Test::FakeHttpTransport;

HttpResponse xmlResponse(unsigned int status, std::string body)
{
    HttpResponse response;
    response.status = status;
    response.body = std::move(body);
    return response;
}

TEST(SoapClientTest, WrapsRequestNodeInEnvelopeAndBody)
{
    FakeHttpTransport transport;
    transport.queueForOperation(
        "Foo",
        xmlResponse(200, "<soapenv:Envelope xmlns:soapenv=\"http://schemas.xmlsoap.org/soap/envelope/\">"
                         "<soapenv:Body><FooResponse xmlns=\"urn:vim25\"><returnval>ok</returnval>"
                         "</FooResponse></soapenv:Body></soapenv:Envelope>"));

    SoapClient client(transport, "vcenter.example.com");

    pugi::xml_document request;
    pugi::xml_node op = request.append_child("Foo");
    op.append_attribute("xmlns") = "urn:vim25";
    op.append_child("_this").append_attribute("type") = "ServiceInstance";

    auto result = client.call(op);
    ASSERT_TRUE(result.hasValue());

    const pugi::xml_node body = soapBodyContent(result.value());
    ASSERT_TRUE(body);
    EXPECT_STREQ(body.name(), "FooResponse");
    EXPECT_STREQ(body.child("returnval").text().as_string(), "ok");

    ASSERT_EQ(transport.m_requests.size(), 1u);
    const auto& sent = transport.m_requests.front();
    EXPECT_EQ(sent.target, "/sdk");

    pugi::xml_document sentDoc;
    ASSERT_TRUE(sentDoc.load_string(sent.body.c_str()));
    const pugi::xml_node envelope = sentDoc.first_child();
    EXPECT_STREQ(envelope.name(), "soapenv:Envelope");
    const pugi::xml_node bodyNode = envelope.child("soapenv:Body");
    ASSERT_TRUE(bodyNode);
    EXPECT_STREQ(bodyNode.first_child().name(), "Foo");
    EXPECT_STREQ(bodyNode.first_child().child("_this").attribute("type").as_string(), "ServiceInstance");
}

TEST(SoapClientTest, DetectsFaultAndExtractsDetailType)
{
    FakeHttpTransport transport;
    transport.queueForOperation(
        "Login",
        xmlResponse(500, "<soapenv:Envelope xmlns:soapenv=\"http://schemas.xmlsoap.org/soap/envelope/\">"
                         "<soapenv:Body><soapenv:Fault>"
                         "<faultcode>ServerFaultCode</faultcode>"
                         "<faultstring>Login failure</faultstring>"
                         "<detail><InvalidLogin xmlns=\"urn:vim25\"/></detail>"
                         "</soapenv:Fault></soapenv:Body></soapenv:Envelope>"));

    SoapClient client(transport, "vcenter.example.com");
    pugi::xml_document request;
    request.append_child("Login").append_attribute("xmlns") = "urn:vim25";

    SoapFaultInfo faultInfo;
    auto result = client.call(request.document_element(), &faultInfo);
    ASSERT_FALSE(result.hasValue());
    EXPECT_EQ(result.error().code(), VSphereSoap::ErrorCode::IoError);
    EXPECT_EQ(faultInfo.typeName, "InvalidLogin");
    EXPECT_EQ(faultInfo.faultString, "Login failure");
}

// The body of a fault whose <detail> holds `detail`.
HttpResponse faultWithDetail(const std::string& detail)
{
    return xmlResponse(500, "<soapenv:Envelope xmlns:soapenv=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                            "xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\">"
                            "<soapenv:Body><soapenv:Fault><faultcode>ServerFaultCode</faultcode>"
                            "<faultstring>refused</faultstring><detail>" +
                                detail + "</detail></soapenv:Fault></soapenv:Body></soapenv:Envelope>");
}

// Servers name the element after the fault message and put the type in xsi:type; the two differ by "Fault",
// or altogether when a method declares only a base type.
TEST(SoapClientTest, TakesTheFaultTypeFromXsiType)
{
    const struct {
        const char* detail;
        const char* typeName;
    } cases[] = {
        {"<NotAuthenticatedFault xmlns=\"urn:vim25\" xsi:type=\"NotAuthenticated\"/>", "NotAuthenticated"},
        {"<RuntimeFaultFault xmlns=\"urn:vim25\" xsi:type=\"NotAuthenticated\"/>", "NotAuthenticated"},
        {"<vim25:InvalidLoginFault xmlns:vim25=\"urn:vim25\" xsi:type=\"vim25:InvalidLogin\"/>", "InvalidLogin"},
        {"<FileFaultFault xmlns=\"urn:vim25\" xsi:type=\"FileFault\"/>", "FileFault"},
        {"<InvalidLogin xmlns=\"urn:vim25\"/>", "InvalidLogin"},
        {"<InvalidLogin xmlns=\"urn:vim25\" xsi:type=\"\"/>", "InvalidLogin"},
        {"", ""},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.detail);
        FakeHttpTransport transport;
        transport.queueForOperation("Foo", faultWithDetail(c.detail));
        SoapClient client(transport, "vcenter.example.com");
        pugi::xml_document request;
        request.append_child("Foo").append_attribute("xmlns") = "urn:vim25";

        SoapFaultInfo faultInfo;
        ASSERT_FALSE(client.call(request.document_element(), &faultInfo).hasValue());
        EXPECT_EQ(faultInfo.typeName, c.typeName);
        EXPECT_EQ(faultInfo.faultString, "refused");
    }
}

// A FileFault says which file; what went wrong with it is only in its messages.
TEST(SoapClientTest, ReadsTheMessagesAndTheArgumentOfAFault)
{
    const auto faultOf = [](const std::string& detail) {
        FakeHttpTransport transport;
        transport.queueForOperation("Foo", faultWithDetail(detail));
        SoapClient client(transport, "vcenter.example.com");
        pugi::xml_document request;
        request.append_child("Foo").append_attribute("xmlns") = "urn:vim25";
        SoapFaultInfo faultInfo;
        EXPECT_FALSE(client.call(request.document_element(), &faultInfo).hasValue());
        return faultInfo;
    };

    // Each argument of a message has a <key> of its own, which is not the message's
    const SoapFaultInfo file = faultOf(
        "<FileFaultFault xmlns=\"urn:vim25\" xsi:type=\"FileFault\">"
        "<faultMessage><key>vim.hostd.vmsvc.cbt.cannotGetChanges</key>"
        "<arg><key>path</key><value xsi:type=\"xsd:string\">/vmfs/volumes/ds/vm/vm.vmdk</value></arg>"
        "<message>Cannot compute changes</message></faultMessage>"
        "<faultMessage><arg><key>path</key></arg></faultMessage>"
        "<file>/vmfs/volumes/ds/vm/vm.vmdk</file></FileFaultFault>");
    ASSERT_EQ(file.messages.size(), 2u);
    EXPECT_EQ(file.messages[0].key, "vim.hostd.vmsvc.cbt.cannotGetChanges");
    EXPECT_EQ(file.messages[0].text, "Cannot compute changes");
    EXPECT_EQ(file.messages[1].key, "");
    EXPECT_EQ(file.invalidProperty, "");

    const SoapFaultInfo argument = faultOf(
        "<vim25:InvalidArgumentFault xmlns:vim25=\"urn:vim25\" xsi:type=\"vim25:InvalidArgument\">"
        "<vim25:invalidProperty>changeId</vim25:invalidProperty></vim25:InvalidArgumentFault>");
    EXPECT_TRUE(argument.messages.empty());
    EXPECT_EQ(argument.invalidProperty, "changeId");
}

TEST(SoapClientTest, CarriesSessionCookieOnSubsequentCallsOnly)
{
    FakeHttpTransport transport;
    HttpResponse withCookie = xmlResponse(200, "<Envelope><Body><FooResponse/></Body></Envelope>");
    withCookie.headers.push_back({"Set-Cookie", "vmware_soap_session=\"abc123\"; Path=/; HttpOnly; Secure"});
    transport.queueForOperation("Foo", withCookie);
    transport.queueForOperation("Foo", xmlResponse(200, "<Envelope><Body><FooResponse/></Body></Envelope>"));

    SoapClient client(transport, "vcenter.example.com");
    pugi::xml_document request;
    request.append_child("Foo");

    ASSERT_TRUE(client.call(request.document_element()).hasValue());
    ASSERT_EQ(transport.m_requests.size(), 1u);
    bool firstHadCookie = false;
    for (const auto& header : transport.m_requests.back().headers) {
        firstHadCookie = firstHadCookie || header.name == "Cookie";
    }
    EXPECT_FALSE(firstHadCookie);
    EXPECT_EQ(client.sessionCookie(), "vmware_soap_session=\"abc123\"");

    ASSERT_TRUE(client.call(request.document_element()).hasValue());
    std::string secondCookieValue;
    for (const auto& header : transport.m_requests.back().headers) {
        if (header.name == "Cookie") {
            secondCookieValue = header.value;
        }
    }
    EXPECT_EQ(secondCookieValue, "vmware_soap_session=\"abc123\"");
}

// The value of header `name` a request went out with, empty if it had none.
std::string sentHeader(const FakeHttpTransport::RecordedRequest& request, const std::string& name)
{
    for (const auto& header : request.headers) {
        if (header.name == name) {
            return header.value;
        }
    }
    return {};
}

TEST(SoapClientTest, SendsApiVersionAsSoapAction)
{
    FakeHttpTransport transport;
    transport.queueForOperation("Foo", xmlResponse(200, "<Envelope><Body><FooResponse/></Body></Envelope>"));

    SoapClient client(transport, "vcenter.example.com");
    pugi::xml_document request;
    request.append_child("Foo");

    // Until a session tells it the server's version, the client uses the baseline.
    EXPECT_EQ(client.apiVersion(), "6.7");
    ASSERT_TRUE(client.call(request.document_element()).hasValue());
    EXPECT_EQ(sentHeader(transport.m_requests.back(), "SOAPAction"), "urn:vim25/6.7");

    client.setApiVersion("8.0.3.0");
    ASSERT_TRUE(client.call(request.document_element()).hasValue());
    EXPECT_EQ(sentHeader(transport.m_requests.back(), "SOAPAction"), "urn:vim25/8.0.3.0");
}

TEST(SoapBodyContentTest, FindsBodyRegardlessOfNamespacePrefix)
{
    pugi::xml_document doc;
    ASSERT_TRUE(doc.load_string("<x:Envelope xmlns:x=\"http://schemas.xmlsoap.org/soap/envelope/\">"
                                "<x:Body><Payload>hi</Payload></x:Body></x:Envelope>"));
    const pugi::xml_node body = soapBodyContent(doc);
    ASSERT_TRUE(body);
    EXPECT_STREQ(body.name(), "Payload");
}

TEST(SoapBodyContentTest, ReturnsNullNodeWhenShapeIsUnexpected)
{
    pugi::xml_document doc;
    ASSERT_TRUE(doc.load_string("<NotAnEnvelope/>"));
    EXPECT_FALSE(soapBodyContent(doc));
}

} // namespace
} // namespace VSphereSoap::Detail
