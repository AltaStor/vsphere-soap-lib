// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)

// VSphereClient session reuse, and the one-login-per-call free functions

#include <gtest/gtest.h>

#include <memory>
#include <optional>
#include <string>

#include "VimConnection.hpp"
#include "fake_http_transport.hpp"
#include "vsphere-soap/VSphereClient.hpp"
#include "vsphere-soap/VSphereFolderPutImport.hpp"
#include "vsphere-soap/VSphereVmNetworkInfo.hpp"
#include "vsphere-soap/vim/VimTypes.hpp"

namespace VSphereSoap {
namespace {

using Test::FakeHttpTransport;
using Vim::HttpResponse;

HttpResponse soapResponse(const std::string& responseElement)
{
    HttpResponse response;
    response.status = 200;
    response.body = "<soapenv:Envelope xmlns:soapenv=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                    "xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\">"
                    "<soapenv:Body>" +
                    responseElement + "</soapenv:Body></soapenv:Envelope>";
    return response;
}

HttpResponse httpStatus(unsigned status)
{
    HttpResponse response;
    response.status = status;
    return response;
}

std::string prop(const std::string& name, const std::string& value)
{
    return "<propSet><name>" + name + "</name><val>" + value + "</val></propSet>";
}

HttpResponse objectResponse(const std::string& type, const std::string& id, const std::string& props)
{
    return soapResponse("<RetrievePropertiesExResponse xmlns=\"urn:vim25\"><returnval><objects><obj type=\"" + type +
                        "\">" + id + "</obj>" + props + "</objects></returnval></RetrievePropertiesExResponse>");
}

// The library owns every transport it opens and destroys it with the connection, while the test needs
// to read the recorded requests afterwards: each connection gets one of these, all forwarding to one
// FakeHttpTransport the fixture owns.
class ForwardingTransport final : public Vim::IHttpTransport {
public:
    explicit ForwardingTransport(FakeHttpTransport& target) : m_target(target) {}

    Result<HttpResponse> request(Vim::HttpMethod method, const std::string& target,
                                 const std::vector<Vim::HttpHeader>& headers, std::string body) override
    {
        return m_target.request(method, target, headers, std::move(body));
    }
    Result<HttpResponse> requestPutFile(const std::string& target, const std::vector<Vim::HttpHeader>& headers,
                                        const std::string& localFilePath, std::chrono::seconds timeout) override
    {
        return m_target.requestPutFile(target, headers, localFilePath, timeout);
    }
    Result<HttpResponse> requestPutStream(const std::string& target, const std::vector<Vim::HttpHeader>& headers,
                                          Vim::HttpBodyChunkProducer producer, std::chrono::seconds timeout,
                                          std::optional<std::uint64_t> contentLength) override
    {
        return m_target.requestPutStream(target, headers, std::move(producer), timeout, contentLength);
    }
    Result<HttpResponse> requestPostStream(const std::string& target, const std::vector<Vim::HttpHeader>& headers,
                                           Vim::HttpBodyChunkProducer producer, std::chrono::seconds timeout,
                                           std::optional<std::uint64_t> contentLength) override
    {
        return m_target.requestPostStream(target, headers, std::move(producer), timeout, contentLength);
    }

private:
    FakeHttpTransport& m_target;
};

class VSphereClientTest : public ::testing::Test {
protected:
    void SetUp() override
    {
        Detail::setTransportFactoryForTesting([this](const ConnectParams&) {
            ++m_connectionsOpened;
            return std::make_unique<ForwardingTransport>(m_fake);
        });
        m_params.host = "vcenter.example.com";
        m_params.username = "user";
        m_params.password = "pass";
        m_vm.moref = "vm-42"; // a moref needs no SearchIndex lookup
    }

    void TearDown() override { Detail::setTransportFactoryForTesting({}); }

    void scriptLogin()
    {
        m_fake.queueForOperation(
            "RetrieveServiceContent",
            soapResponse("<RetrieveServiceContentResponse xmlns=\"urn:vim25\"><returnval>"
                         "<rootFolder type=\"Folder\">group-d1</rootFolder>"
                         "<propertyCollector type=\"PropertyCollector\">propertyCollector</propertyCollector>"
                         "<searchIndex type=\"SearchIndex\">SearchIndex</searchIndex>"
                         "<sessionManager type=\"SessionManager\">SessionManager</sessionManager>"
                         "<viewManager type=\"ViewManager\">ViewManager</viewManager>"
                         "</returnval></RetrieveServiceContentResponse>"));
        m_fake.queueForOperation("Login",
                                 soapResponse("<LoginResponse xmlns=\"urn:vim25\"><returnval><key>k</key>"
                                              "</returnval></LoginResponse>"));
        m_fake.queueForOperation("Logout", soapResponse("<LogoutResponse xmlns=\"urn:vim25\"/>"));
    }

    // One sticky RetrievePropertiesEx answer that serves both describeVm (VM properties) and the task
    // wait after PowerOnVM_Task (info.state), so the operations below can run in any order.
    void scriptVm()
    {
        m_fake.queueForOperation(
            "RetrievePropertiesEx",
            objectResponse("VirtualMachine", "vm-42",
                           prop("name", "web01") + prop("runtime.powerState", "poweredOff") +
                               prop("config.annotation", "owned by the web team") + prop("info.state", "success")));
        m_fake.queueForOperation("PowerOnVM_Task",
                                 soapResponse("<PowerOnVM_TaskResponse xmlns=\"urn:vim25\">"
                                              "<returnval type=\"Task\">task-7</returnval></PowerOnVM_TaskResponse>"));
    }

    int count(const std::string& operation) const
    {
        int n = 0;
        for (const auto& request : m_fake.m_requests) {
            if (FakeHttpTransport::operationOf(request.body) == operation) {
                ++n;
            }
        }
        return n;
    }

    FakeHttpTransport m_fake;
    int m_connectionsOpened = 0;
    ConnectParams m_params;
    VmLocator m_vm;
};

TEST_F(VSphereClientTest, SeveralOperationsShareOneLogin)
{
    scriptLogin();
    scriptVm();

    auto client = VSphereClient::open(m_params);
    ASSERT_TRUE(client) << client.error().toString();

    auto notes = client.value()->getVmNotes(m_vm);
    ASSERT_TRUE(notes) << notes.error().toString();
    EXPECT_EQ(notes.value(), "owned by the web team");

    auto power = client.value()->getVmPowerState(m_vm);
    ASSERT_TRUE(power) << power.error().toString();
    EXPECT_EQ(power.value(), "poweredOff");

    Error poweredOn = client.value()->powerOnVm(m_vm);
    EXPECT_TRUE(poweredOn.ok()) << poweredOn.toString();
    EXPECT_EQ(count("PowerOnVM_Task"), 1);

    EXPECT_EQ(m_connectionsOpened, 1);
    EXPECT_EQ(count("RetrieveServiceContent"), 1);
    EXPECT_EQ(count("Login"), 1);
    EXPECT_EQ(count("Logout"), 0);

    client.value().reset();
    EXPECT_EQ(count("Login"), 1);
    EXPECT_EQ(count("Logout"), 1);
}

TEST_F(VSphereClientTest, FreeFunctionLogsInAndOutOncePerCall)
{
    scriptLogin();
    scriptVm();

    auto notes = getVmNotes(m_params, m_vm);
    ASSERT_TRUE(notes) << notes.error().toString();
    EXPECT_EQ(notes.value(), "owned by the web team");
    EXPECT_EQ(count("Login"), 1);
    EXPECT_EQ(count("Logout"), 1);

    auto power = getVmPowerState(m_params, m_vm);
    ASSERT_TRUE(power) << power.error().toString();
    EXPECT_EQ(count("Login"), 2);
    EXPECT_EQ(count("Logout"), 2);
    EXPECT_EQ(m_connectionsOpened, 2);
}

TEST_F(VSphereClientTest, NamesOfVmsAreGivenAsTheirUserTypedThem)
{
    scriptLogin();
    m_fake.queueForOperation("CreateContainerView",
                             soapResponse("<CreateContainerViewResponse xmlns=\"urn:vim25\"><returnval "
                                          "type=\"ContainerView\">v</returnval></CreateContainerViewResponse>"));
    m_fake.queueForOperation("RetrievePropertiesEx",
                             objectResponse("VirtualMachine", "vm-42", prop("name", "50%25 a%2fb%5cc")));
    auto client = VSphereClient::open(m_params);
    ASSERT_TRUE(client) << client.error().toString();
    auto found = client.value()->findVmsByName("50% a/b\\c");
    ASSERT_TRUE(found) << found.error().toString();
    EXPECT_EQ(found.value(), std::vector<std::string>{"vm-42"});
}

TEST(EntityNameTest, RoundTripsTheThreeEscapedCharactersAndLeavesTheRest)
{
    EXPECT_EQ(Vim::decodeEntityName("50%25 a%2Fb%5Cc"), "50% a/b\\c");
    EXPECT_EQ(Vim::decodeEntityName("100% %41 %"), "100% %41 %");
    EXPECT_EQ(Vim::decodeEntityName("%252f"), "%2f");
    for (const std::string name : {"plain", "50%", "%25", "a%2fb", "a/b\\c", "\xd0\x9f%"}) {
        EXPECT_EQ(Vim::decodeEntityName(Vim::encodeEntityName(name)), name);
    }
}

// A VM with two disks in one folder, the second on a snapshot, as the calls of describeDiskFiles() ask for it.
class DiskFilesTest : public VSphereClientTest {
protected:
    // The answers to the calls between the login and the end of the search.
    void scriptUntilSearch(const std::string& stateBefore)
    {
        const auto disk = [](const std::string& key, const std::string& file, const std::string& parent) {
            return "<VirtualDevice xsi:type=\"VirtualDisk\"><key>" + key + "</key><backing><fileName>[ds one] web01/" +
                   file + "</fileName>" + parent + "</backing></VirtualDevice>";
        };
        read("VirtualMachine", prop("runtime.powerState", stateBefore));
        read("VirtualMachine",
             prop("runtime.powerState", stateBefore) +
                 prop("config.hardware.device",
                      disk("2000", "web01.vmdk", "") +
                          disk("2001", "web01_1-000001.vmdk",
                               "<parent><fileName>[ds one] web01/web01_1.vmdk</fileName></parent>")));
        read("Datastore", prop("name", "ds one") + prop("browser", "browser-1"));
        read("Task", prop("info.state", "success"));
    }
    void read(const std::string& type, const std::string& props)
    {
        m_fake.queueForOperation("RetrievePropertiesEx", objectResponse(type, "x", props));
    }
    void SetUp() override
    {
        VSphereClientTest::SetUp();
        scriptLogin();
        m_fake.queueForOperation("CreateContainerView",
                                 soapResponse("<CreateContainerViewResponse xmlns=\"urn:vim25\"><returnval "
                                              "type=\"ContainerView\">v</returnval></CreateContainerViewResponse>"));
        m_fake.queueForOperation("SearchDatastore_Task",
                                 soapResponse("<SearchDatastore_TaskResponse xmlns=\"urn:vim25\"><returnval "
                                              "type=\"Task\">task-1</returnval></SearchDatastore_TaskResponse>"));
    }
};

TEST_F(DiskFilesTest, GivesTheTimeOfEveryDisksFileFromOneSearch)
{
    scriptUntilSearch("poweredOff");
    read("Task", prop("info.result",
                      "<file><path>web01-flat.vmdk</path><modification>2026-01-02T03:04:05Z</modification></file>"
                      "<file><path>other-flat.vmdk</path><modification>2020-01-01T00:00:00Z</modification></file>"));
    read("VirtualMachine", prop("runtime.powerState", "poweredOff"));

    auto client = VSphereClient::open(m_params);
    ASSERT_TRUE(client) << client.error().toString();
    auto files = client.value()->describeDiskFiles(m_vm);
    ASSERT_TRUE(files) << files.error().toString();
    EXPECT_EQ(files.value().powerState, "poweredOff");
    ASSERT_EQ(files.value().disks.size(), 2u);
    EXPECT_EQ(files.value().disks[0].key, "2000");
    EXPECT_EQ(files.value().disks[0].datastorePath, "[ds one] web01/web01-flat.vmdk");
    EXPECT_EQ(files.value().disks[0].modified, "2026-01-02T03:04:05Z");
    EXPECT_FALSE(files.value().disks[0].hasDeltas);
    EXPECT_TRUE(files.value().disks[1].hasDeltas);
    EXPECT_EQ(files.value().disks[1].modified, "");
    EXPECT_EQ(count("SearchDatastore_Task"), 1);
    for (const auto& request : m_fake.m_requests) {
        if (FakeHttpTransport::operationOf(request.body) == "SearchDatastore_Task") {
            EXPECT_NE(request.body.find("<datastorePath>[ds one] web01</datastorePath>"), std::string::npos);
            EXPECT_NE(request.body.find("<modification>true</modification>"), std::string::npos) << request.body;
        }
    }
}

TEST_F(DiskFilesTest, AVmThatRanBeforeOrAfterTheSearchIsNotOff)
{
    for (const bool before : {true, false}) {
        m_fake.forgetOperation("RetrievePropertiesEx");
        scriptUntilSearch(before ? "poweredOn" : "poweredOff");
        read("Task", prop("info.result", ""));
        read("VirtualMachine", prop("runtime.powerState", before ? "poweredOff" : "poweredOn"));
        auto client = VSphereClient::open(m_params);
        ASSERT_TRUE(client) << client.error().toString();
        auto files = client.value()->describeDiskFiles(m_vm);
        ASSERT_TRUE(files) << files.error().toString();
        EXPECT_EQ(files.value().powerState, "poweredOn") << "before: " << before;
    }
}

TEST_F(VSphereClientTest, FreeSpaceIsMeasuredAgainForTheNamedDatastores)
{
    scriptLogin();
    m_fake.queueForOperation("CreateContainerView",
                             soapResponse("<CreateContainerViewResponse xmlns=\"urn:vim25\"><returnval "
                                          "type=\"ContainerView\">v</returnval></CreateContainerViewResponse>"));
    m_fake.queueForOperation("RetrievePropertiesEx", objectResponse("Datastore", "datastore-7", prop("name", "ds one")));
    m_fake.queueForOperation("RefreshDatastore", soapResponse("<RefreshDatastoreResponse xmlns=\"urn:vim25\"/>"));
    m_fake.queueForOperation("RetrievePropertiesEx",
                             objectResponse("Datastore", "datastore-7",
                                            prop("name", "ds one") + prop("summary.capacity", "1000") +
                                                prop("summary.freeSpace", "400")));
    auto client = VSphereClient::open(m_params);
    ASSERT_TRUE(client) << client.error().toString();
    auto space = client.value()->listDatastoreSpace({"ds one", "another"});
    ASSERT_TRUE(space) << space.error().toString();
    ASSERT_EQ(space.value().size(), 1u);
    EXPECT_EQ(space.value()[0].freeBytes, 400u);
    EXPECT_EQ(count("RefreshDatastore"), 1);

    // Without a name nothing is measured again.
    ASSERT_TRUE(client.value()->listDatastoreSpace());
    EXPECT_EQ(count("RefreshDatastore"), 1);
}

TEST_F(VSphereClientTest, FreeFunctionRejectsEmptyLocatorWithoutConnecting)
{
    auto disks = listVmDisks(m_params, VmLocator{});
    ASSERT_FALSE(disks);
    EXPECT_EQ(disks.error().code(), ErrorCode::InvalidArgument);
    EXPECT_EQ(disks.error().message(), "VmLocator has none of moref/uuid/inventoryPath set");
    EXPECT_EQ(m_connectionsOpened, 0);
    EXPECT_TRUE(m_fake.m_requests.empty());
}

TEST_F(VSphereClientTest, OpenFailsWithTheSameErrorAsAFreeFunction)
{
    // RetrieveServiceContent answers but Login is never scripted, so the login itself fails.
    m_fake.queueForOperation(
        "RetrieveServiceContent",
        soapResponse("<RetrieveServiceContentResponse xmlns=\"urn:vim25\"><returnval>"
                     "<rootFolder type=\"Folder\">group-d1</rootFolder>"
                     "<propertyCollector type=\"PropertyCollector\">propertyCollector</propertyCollector>"
                     "<searchIndex type=\"SearchIndex\">SearchIndex</searchIndex>"
                     "<sessionManager type=\"SessionManager\">SessionManager</sessionManager>"
                     "</returnval></RetrieveServiceContentResponse>"));

    auto client = VSphereClient::open(m_params);
    ASSERT_FALSE(client);
    auto notes = getVmNotes(m_params, m_vm);
    ASSERT_FALSE(notes);

    EXPECT_EQ(client.error().code(), notes.error().code());
    EXPECT_EQ(client.error().message(), notes.error().message());
}

// prepareFolderPutImport's keepAlive shares the client's login: the cookie it hands out has to stay valid
// for the flat-extent PUT even when the client is gone first, so Logout waits for the last owner.
class FolderPutKeepAliveTest : public VSphereClientTest {
protected:
    void scriptPrepare()
    {
        scriptLogin();
        // describeVm, then the walk from the VM up to its datacenter.
        m_fake.queueForOperation("RetrievePropertiesEx",
                                 objectResponse("VirtualMachine", "vm-42",
                                                prop("name", "web01") + prop("runtime.powerState", "poweredOff") +
                                                    prop("config.files.vmPathName", "[ds1] web01/web01.vmx")));
        m_fake.queueForOperation(
            "RetrievePropertiesEx",
            objectResponse("VirtualMachine", "vm-42",
                           prop("name", "web01") + "<propSet><name>parent</name>"
                                                   "<val type=\"Datacenter\">datacenter-1</val></propSet>"));
        m_fake.queueForOperation("RetrievePropertiesEx",
                                 objectResponse("Datacenter", "datacenter-1", prop("name", "DC1")));

        // Neither file exists yet; then the descriptor PUT succeeds.
        const std::string query = "?dcPath=DC1&dsName=ds1";
        m_fake.queueForTarget("/folder/web01/data.vmdk" + query, httpStatus(404));
        m_fake.queueForTarget("/folder/web01/data.vmdk" + query, httpStatus(201));
        m_fake.queueForTarget("/folder/web01/data-flat.vmdk" + query, httpStatus(404));
    }

    VSphereFolderPutPrepSpec spec() const
    {
        VSphereFolderPutPrepSpec spec;
        spec.targetVm = m_vm;
        spec.fileName = "data";
        spec.virtualSizeBytes = 1024 * 1024;
        return spec;
    }
};

TEST_F(FolderPutKeepAliveTest, ResultFromClientKeepsTheClientSessionLoggedIn)
{
    scriptPrepare();

    auto opened = VSphereClient::open(m_params);
    ASSERT_TRUE(opened) << opened.error().toString();
    std::unique_ptr<VSphereClient> client = std::move(opened).value();
    {
        auto prep = client->prepareFolderPutImport(spec());
        ASSERT_TRUE(prep) << prep.error().toString();
        EXPECT_EQ(prep.value().descriptorDatastorePath, "[ds1] web01/data.vmdk");
        EXPECT_EQ(m_connectionsOpened, 1);
        EXPECT_EQ(count("Login"), 1);

        client.reset();
        EXPECT_EQ(count("Logout"), 0);
    } // the result, and its keepAlive, go here
    EXPECT_EQ(count("Logout"), 1);
}

TEST_F(FolderPutKeepAliveTest, ResultFromFreeFunctionKeepsItsOwnSessionLoggedIn)
{
    scriptPrepare();

    {
        auto prep = prepareFolderPutImport(m_params, spec());
        ASSERT_TRUE(prep) << prep.error().toString();
        EXPECT_EQ(count("Login"), 1);
        EXPECT_EQ(count("Logout"), 0);
    } // the result, and its keepAlive, go here
    EXPECT_EQ(count("Logout"), 1);
}

// --- change tracking (warm migration) ---

HttpResponse soapFault(const std::string& faultType, const std::string& message)
{
    HttpResponse response;
    response.status = 500;
    response.body = "<soapenv:Envelope xmlns:soapenv=\"http://schemas.xmlsoap.org/soap/envelope/\"><soapenv:Body>"
                    "<soapenv:Fault><faultcode>ServerFaultCode</faultcode><faultstring>" +
                    message + "</faultstring><detail><" + faultType +
                    "Fault xmlns=\"urn:vim25\"/></detail></soapenv:Fault></soapenv:Body></soapenv:Envelope>";
    return response;
}

const VSphereSoap::Test::FakeHttpTransport::RecordedRequest* lastOf(const FakeHttpTransport& fake,
                                                                    const std::string& operation)
{
    const FakeHttpTransport::RecordedRequest* found = nullptr;
    for (const auto& request : fake.m_requests) {
        if (FakeHttpTransport::operationOf(request.body) == operation) {
            found = &request;
        }
    }
    return found;
}

TEST_F(VSphereClientTest, ChangedAreasWithoutASnapshotOmitTheSnapshotAndComeBackMerged)
{
    scriptLogin();
    m_fake.queueForOperation(
        "QueryChangedDiskAreas",
        soapResponse("<QueryChangedDiskAreasResponse xmlns=\"urn:vim25\"><returnval><startOffset>0</startOffset>"
                     "<length>8388608</length>"
                     "<changedArea><start>1048576</start><length>65536</length></changedArea>"
                     "<changedArea><start>0</start><length>4096</length></changedArea>"
                     "<changedArea><start>1114112</start><length>65536</length></changedArea>"
                     "</returnval></QueryChangedDiskAreasResponse>"));

    auto client = VSphereClient::open(m_params);
    ASSERT_TRUE(client) << client.error().toString();
    auto areas = client.value()->queryChangedDiskAreas(m_vm, "", "2000", "52 aa/7", 8u << 20);
    ASSERT_TRUE(areas) << areas.error().toString();
    ASSERT_EQ(areas.value().size(), 2u);
    EXPECT_EQ(areas.value()[0].offset, 0u);
    EXPECT_EQ(areas.value()[0].length, 4096u);
    EXPECT_EQ(areas.value()[1].offset, 1048576u);
    EXPECT_EQ(areas.value()[1].length, 131072u); // the two touching areas, joined

    const auto* request = lastOf(m_fake, "QueryChangedDiskAreas");
    ASSERT_NE(request, nullptr);
    EXPECT_EQ(request->body.find("<snapshot"), std::string::npos) << request->body;
    EXPECT_NE(request->body.find("<changeId>52 aa/7</changeId>"), std::string::npos) << request->body;
    EXPECT_NE(request->body.find("<deviceKey>2000</deviceKey>"), std::string::npos) << request->body;

    auto atSnapshot = client.value()->queryChangedDiskAreas(m_vm, "snapshot-9", "2000", "52 aa/7", 8u << 20);
    ASSERT_TRUE(atSnapshot) << atSnapshot.error().toString();
    EXPECT_NE(lastOf(m_fake, "QueryChangedDiskAreas")->body.find(">snapshot-9</snapshot>"), std::string::npos);
}

TEST_F(VSphereClientTest, ARefusedChangedAreaQueryIsInvalidArgumentAndATransportFailureIsIoError)
{
    scriptLogin();
    m_fake.queueForOperation("QueryChangedDiskAreas",
                             soapFault("FileFault", "Error caused by file /vmfs/volumes/ds/vm/vm-ctk.vmdk"));

    auto client = VSphereClient::open(m_params);
    ASSERT_TRUE(client) << client.error().toString();
    auto refused = client.value()->queryChangedDiskAreas(m_vm, "snapshot-9", "2000", "52 aa/7", 8u << 20);
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code(), ErrorCode::InvalidArgument) << refused.error().toString();
    EXPECT_NE(refused.error().message().find("FileFault"), std::string::npos) << refused.error().toString();

    // One refused for its change id has a code of its own in CbtQuery, and is the same to a caller here.
    m_fake.forgetOperation("QueryChangedDiskAreas");
    m_fake.queueForOperation("QueryChangedDiskAreas",
                             soapResponse("<soapenv:Fault><faultstring>not correct: changeId</faultstring><detail>"
                                          "<InvalidArgumentFault xmlns=\"urn:vim25\" xsi:type=\"InvalidArgument\">"
                                          "<invalidProperty>changeId</invalidProperty></InvalidArgumentFault>"
                                          "</detail></soapenv:Fault>"));
    auto malformed = client.value()->queryChangedDiskAreas(m_vm, "snapshot-9", "2000", "abc", 8u << 20);
    ASSERT_FALSE(malformed);
    EXPECT_EQ(malformed.error().code(), ErrorCode::InvalidArgument) << malformed.error().toString();
    EXPECT_NE(malformed.error().message().find("refused change id 'abc'"), std::string::npos);

    m_fake.forgetOperation("QueryChangedDiskAreas"); // now nothing answers: a transport failure
    auto unreachable = client.value()->queryChangedDiskAreas(m_vm, "snapshot-9", "2000", "52 aa/7", 8u << 20);
    ASSERT_FALSE(unreachable);
    EXPECT_EQ(unreachable.error().code(), ErrorCode::IoError) << unreachable.error().toString();

    auto noChangeId = client.value()->queryChangedDiskAreas(m_vm, "", "2000", "", 8u << 20);
    ASSERT_FALSE(noChangeId);
    EXPECT_EQ(noChangeId.error().code(), ErrorCode::InvalidArgument);
}

TEST_F(VSphereClientTest, EnableChangeTrackingReconfiguresTheVmAndWaitsForTheTask)
{
    scriptLogin();
    scriptVm(); // RetrievePropertiesEx answers the task wait with info.state=success
    m_fake.queueForOperation("ReconfigVM_Task",
                             soapResponse("<ReconfigVM_TaskResponse xmlns=\"urn:vim25\">"
                                          "<returnval type=\"Task\">task-8</returnval></ReconfigVM_TaskResponse>"));

    auto client = VSphereClient::open(m_params);
    ASSERT_TRUE(client) << client.error().toString();
    const Error enabled = client.value()->enableChangeTracking(m_vm);
    ASSERT_TRUE(enabled.ok()) << enabled.toString();
    const auto* request = lastOf(m_fake, "ReconfigVM_Task");
    ASSERT_NE(request, nullptr);
    EXPECT_NE(request->body.find("<spec><changeTrackingEnabled>true</changeTrackingEnabled></spec>"),
              std::string::npos)
        << request->body;
    EXPECT_NE(request->body.find(">vm-42<"), std::string::npos) << request->body;
}

TEST_F(VSphereClientTest, DescribeChangeTrackingReportsCbtToolsAndPerDiskEligibility)
{
    scriptLogin();
    const std::string devices =
        "<VirtualDevice xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\" xsi:type=\"VirtualDisk\">"
        "<key>2000</key><controllerKey>1000</controllerKey><unitNumber>0</unitNumber>"
        "<capacityInBytes>67108864</capacityInBytes>"
        "<backing xsi:type=\"VirtualDiskFlatVer2BackingInfo\"><fileName>[ds] vm/vm.vmdk</fileName>"
        "<diskMode>persistent</diskMode><changeId>52 aa bb/12</changeId></backing></VirtualDevice>"
        "<VirtualDevice xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\" xsi:type=\"VirtualDisk\">"
        "<key>2001</key><controllerKey>1000</controllerKey><unitNumber>1</unitNumber>"
        "<capacityInBytes>33554432</capacityInBytes>"
        "<backing xsi:type=\"VirtualDiskFlatVer2BackingInfo\"><fileName>[ds] vm/vm_1.vmdk</fileName>"
        "<diskMode>independent_persistent</diskMode></backing></VirtualDevice>";
    m_fake.queueForOperation(
        "RetrievePropertiesEx",
        objectResponse("VirtualMachine", "vm-42",
                       prop("name", "web01") + prop("runtime.powerState", "poweredOn") +
                           prop("config.uuid", "4211-aaaa") + prop("config.version", "vmx-19") +
                           prop("config.changeTrackingEnabled", "true") +
                           "<propSet><name>config.hardware.device</name><val>" + devices + "</val></propSet>" +
                           prop("guest.toolsRunningStatus", "guestToolsRunning") +
                           prop("runtime.consolidationNeeded", "false")));

    auto client = VSphereClient::open(m_params);
    ASSERT_TRUE(client) << client.error().toString();
    auto vm = client.value()->describeChangeTracking(m_vm);
    ASSERT_TRUE(vm) << vm.error().toString();
    EXPECT_EQ(vm.value().name, "web01");
    EXPECT_EQ(vm.value().powerState, "poweredOn");
    EXPECT_TRUE(vm.value().changeTrackingEnabled);
    EXPECT_EQ(vm.value().toolsRunningStatus, "guestToolsRunning");
    EXPECT_FALSE(vm.value().consolidationNeeded);
    ASSERT_EQ(vm.value().disks.size(), 2u);
    EXPECT_EQ(vm.value().disks[0].key, "2000");
    EXPECT_EQ(vm.value().disks[0].capacityBytes, 67108864u);
    EXPECT_EQ(vm.value().disks[0].changeId, "52 aa bb/12");
    EXPECT_EQ(vm.value().disks[0].cbtUnsupportedReason, "");
    EXPECT_EQ(vm.value().disks[1].changeId, "");
    EXPECT_NE(vm.value().disks[1].cbtUnsupportedReason.find("independent"), std::string::npos);
}

// Everything the reset of change tracking asks a VM and its tasks for.
HttpResponse trackedVm(const std::string& changeId, bool mergeNeeded = false)
{
    const std::string disk =
        "<VirtualDevice xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\" xsi:type=\"VirtualDisk\">"
        "<key>2000</key><controllerKey>1000</controllerKey><unitNumber>0</unitNumber>"
        "<capacityInBytes>67108864</capacityInBytes>"
        "<backing xsi:type=\"VirtualDiskFlatVer2BackingInfo\"><fileName>[ds] vm/vm.vmdk</fileName>"
        "<diskMode>persistent</diskMode><changeId>" + changeId + "</changeId></backing></VirtualDevice>";
    return objectResponse("VirtualMachine", "vm-42",
                          prop("name", "web01") + prop("runtime.powerState", "poweredOff") +
                              prop("config.changeTrackingEnabled", "true") + prop("config.hardware.device", disk) +
                              prop("runtime.consolidationNeeded", mergeNeeded ? "true" : "false") +
                              prop("info.state", "success") +
                              "<propSet><name>info.result</name><val type=\"VirtualMachineSnapshot\">snapshot-1</val>"
                              "</propSet>");
}

class ChangeTrackingResetTest : public VSphereClientTest {
protected:
    void SetUp() override
    {
        VSphereClientTest::SetUp();
        scriptLogin();
        for (const std::string operation :
             {"ReconfigVM_Task", "CreateSnapshot_Task", "RemoveSnapshot_Task", "ConsolidateVMDisks_Task"}) {
            m_fake.queueForOperation(operation, soapResponse("<" + operation + "Response xmlns=\"urn:vim25\"><returnval "
                                                             "type=\"Task\">task-1</returnval></" + operation +
                                                             "Response>"));
        }
    }

    void answer(HttpResponse vm) { m_fake.queueForOperation("RetrievePropertiesEx", std::move(vm)); }

    Error finishOverwrite()
    {
        auto client = VSphereClient::open(m_params);
        return client ? client.value()->finishFolderPutOverwrite(m_vm) : client.error();
    }
};

TEST_F(ChangeTrackingResetTest, TrackingIsTurnedOffAndOnWithASnapshotForEach)
{
    answer(trackedVm("52 aa bb/12"));
    answer(trackedVm("52 cc dd/1"));
    const Error finished = finishOverwrite();
    EXPECT_TRUE(finished.ok()) << finished.toString();
    EXPECT_EQ(count("ReconfigVM_Task"), 2);
    EXPECT_EQ(count("CreateSnapshot_Task"), 2);
    EXPECT_EQ(count("RemoveSnapshot_Task"), 2);
    EXPECT_EQ(count("ConsolidateVMDisks_Task"), 0);
}

TEST_F(ChangeTrackingResetTest, ADiskThatWasStillInUseIsResetAgain)
{
    answer(trackedVm("52 aa bb/12"));
    for (int i = 0; i < 4; ++i) { // the tasks up to the removal of the first snapshot
        answer(trackedVm("52 cc dd/1"));
    }
    answer(trackedVm("52 cc dd/1", true));
    answer(trackedVm("52 cc dd/1"));
    const Error finished = finishOverwrite();
    EXPECT_TRUE(finished.ok()) << finished.toString();
    EXPECT_EQ(count("ConsolidateVMDisks_Task"), 1);
    EXPECT_EQ(count("ReconfigVM_Task"), 4);
    EXPECT_EQ(count("CreateSnapshot_Task"), 4);
}

TEST_F(ChangeTrackingResetTest, TrackingThatGoesOnFromBeforeIsAnError)
{
    answer(trackedVm("52 aa bb/12"));
    answer(trackedVm("52 aa bb/14"));
    const Error finished = finishOverwrite();
    EXPECT_EQ(finished.code(), ErrorCode::IoError);
    EXPECT_NE(finished.message().find("CBT of '[ds] vm/vm.vmdk' was not reset"), std::string::npos)
        << finished.message();
}

} // namespace
} // namespace VSphereSoap
