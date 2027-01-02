// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)

// Waiting for server tasks, and what a stop does to them

#include <gtest/gtest.h>

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "DiskAttach.hpp"
#include "HttpNfcLeaseSession.hpp"
#include "SnapshotScope.hpp"
#include "TaskWait.hpp"
#include "fake_http_transport.hpp"

namespace VSphereSoap {
namespace {

using namespace std::chrono_literals;
using Detail::TaskWaitLimits;
using Test::FakeHttpTransport;
using Vim::HttpResponse;
using Vim::MoRef;
using Clock = std::chrono::steady_clock;

HttpResponse soapResponse(const std::string& element)
{
    HttpResponse response;
    response.status = 200;
    response.body = "<soapenv:Envelope xmlns:soapenv=\"http://schemas.xmlsoap.org/soap/envelope/\"><soapenv:Body>" +
                    element + "</soapenv:Body></soapenv:Envelope>";
    return response;
}

HttpResponse taskStarted(const std::string& operation, const std::string& task)
{
    return soapResponse("<" + operation + "Response xmlns=\"urn:vim25\"><returnval type=\"Task\">" + task +
                        "</returnval></" + operation + "Response>");
}

HttpResponse properties(const std::vector<std::pair<std::string, std::string>>& values)
{
    std::string props;
    for (const auto& [name, value] : values) {
        props += "<propSet><name>" + name + "</name><val>" + value + "</val></propSet>";
    }
    return soapResponse("<RetrievePropertiesExResponse xmlns=\"urn:vim25\"><returnval><objects>"
                        "<obj type=\"Task\">x</obj>" + props +
                        "</objects></returnval></RetrievePropertiesExResponse>");
}

HttpResponse running(int percent, bool cancelable = false)
{
    return properties({{"info.state", "running"},
                       {"info.progress", std::to_string(percent)},
                       {"info.cancelable", cancelable ? "true" : "false"},
                       {"info.descriptionId", "VirtualDiskManager.eagerZeroVirtualDisk"}});
}

HttpResponse failed(const std::string& why)
{
    return properties({{"info.state", "error"}, {"info.error", "<localizedMessage>" + why + "</localizedMessage>"}});
}

class TaskWaitTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_fake.queueForOperation(
            "RetrieveServiceContent",
            soapResponse("<RetrieveServiceContentResponse xmlns=\"urn:vim25\"><returnval>"
                         "<rootFolder type=\"Folder\">group-d1</rootFolder>"
                         "<propertyCollector type=\"PropertyCollector\">propertyCollector</propertyCollector>"
                         "<fileManager type=\"FileManager\">FileManager</fileManager>"
                         "<sessionManager type=\"SessionManager\">SessionManager</sessionManager>"
                         "<searchIndex type=\"SearchIndex\">SearchIndex</searchIndex>"
                         "</returnval></RetrieveServiceContentResponse>"));
        m_fake.queueForOperation("Login", soapResponse("<LoginResponse xmlns=\"urn:vim25\"><returnval><key>k</key>"
                                                       "</returnval></LoginResponse>"));
        m_fake.queueForOperation("Logout", soapResponse("<LogoutResponse xmlns=\"urn:vim25\"/>"));
        m_soap = std::make_unique<Vim::SoapClient>(m_fake, "vcenter.example.com");
        auto session = Vim::VimSession::open(*m_soap, "user", "pass");
        ASSERT_TRUE(session) << session.error().toString();
        m_session = std::move(session).value();
    }

    void poll(HttpResponse answer) { m_fake.queueForOperation("RetrievePropertiesEx", std::move(answer)); }

    int count(const std::string& operation) const
    {
        int n = 0;
        for (const auto& request : m_fake.m_requests) {
            n += FakeHttpTransport::operationOf(request.body) == operation ? 1 : 0;
        }
        return n;
    }

    FakeHttpTransport m_fake;
    std::unique_ptr<Vim::SoapClient> m_soap;
    std::unique_ptr<Vim::VimSession> m_session;
    const MoRef m_task{"Task", "task-1"};
};

TEST_F(TaskWaitTest, ATaskThatMakesProgressIsWaitedForAndReported)
{
    for (const int percent : {0, 10, 10, 40}) {
        poll(running(percent));
    }
    poll(properties({{"info.state", "success"}}));
    std::vector<std::pair<std::string, int>> told;
    m_session->setTaskProgress([&told](const std::string& what, int percent) { told.emplace_back(what, percent); });

    // The waits between the questions add up to 250 + 500 + 1000 + 2000 ms, more than the limit.
    TaskWaitLimits limits;
    limits.withoutProgress = 2500ms;
    auto done = Detail::waitForVimTask(*m_session, m_task, limits);
    ASSERT_TRUE(done) << done.error().toString();
    const std::string zeroing = "VirtualDiskManager.eagerZeroVirtualDisk";
    EXPECT_EQ(told, (std::vector<std::pair<std::string, int>>{{zeroing, 0}, {zeroing, 10}, {zeroing, 10}, {zeroing, 40}}));
}

TEST_F(TaskWaitTest, ATaskWithoutProgressIsGivenUp)
{
    poll(running(30));
    TaskWaitLimits limits;
    limits.withoutProgress = 600ms;
    auto given = Detail::waitForVimTask(*m_session, m_task, limits);
    ASSERT_FALSE(given);
    EXPECT_EQ(given.error().code(), ErrorCode::IoError);
    EXPECT_NE(given.error().message().find("may still be running (30%)"), std::string::npos)
        << given.error().message();
}

TEST_F(TaskWaitTest, AStopCancelsTheTaskAndWaitsForItsEnd)
{
    poll(running(30, true));
    poll(running(30, true));
    poll(running(30, true));
    poll(failed("The task was canceled by a user."));
    m_fake.queueForOperation("CancelTask", soapResponse("<CancelTaskResponse xmlns=\"urn:vim25\"/>"));
    std::stop_source stop;
    stop.request_stop();
    m_session->setStopToken(stop.get_token());
    auto ended = Detail::waitForVimTask(*m_session, m_task);
    ASSERT_FALSE(ended);
    EXPECT_EQ(ended.error().code(), ErrorCode::Cancelled) << ended.error().toString();
    EXPECT_EQ(count("CancelTask"), 1);
}

TEST_F(TaskWaitTest, AStopWaitsForATaskThatCannotBeCancelled)
{
    poll(running(30));
    poll(running(60));
    poll(properties({{"info.state", "success"}}));
    std::stop_source stop;
    stop.request_stop();
    m_session->setStopToken(stop.get_token());
    auto done = Detail::waitForVimTask(*m_session, m_task);
    EXPECT_TRUE(done) << done.error().toString();
    EXPECT_EQ(count("CancelTask"), 0);
}

TEST_F(TaskWaitTest, AStopDoesNotWaitForAServerThatDoesNotAnswer)
{
    std::stop_source stop;
    m_session->setStopToken(stop.get_token());
    TaskWaitLimits limits;
    limits.withoutAnswerOnceStopped = 600ms;
    for (const bool silent : {true, false}) { // the request is never answered, or fails each time
        m_fake.m_silent = silent;
        std::jthread later([&stop] {
            std::this_thread::sleep_for(300ms);
            stop.request_stop();
        });
        const auto started = Clock::now();
        auto ended = Detail::waitForVimTask(*m_session, m_task, limits);
        ASSERT_FALSE(ended);
        EXPECT_EQ(ended.error().code(), ErrorCode::Cancelled) << ended.error().toString();
        EXPECT_NE(ended.error().message().find("may still be running"), std::string::npos) << ended.error().message();
        EXPECT_LT(Clock::now() - started, 5s);
        EXPECT_TRUE(m_session->stopToken().stop_requested()) << "the session has its own stop token again";
    }
    m_fake.m_silent = false;
}

TEST_F(TaskWaitTest, ATaskWhoseStateIsNotGivenIsNotWaitedForAsIfItRan)
{
    poll(properties({}));
    TaskWaitLimits limits;
    limits.withoutAnswer = 600ms;
    limits.withoutProgress = 1h;
    auto done = Detail::waitForVimTask(*m_session, m_task, limits);
    ASSERT_FALSE(done);
    EXPECT_NE(done.error().message().find("no state"), std::string::npos) << done.error().toString();
}

TEST_F(TaskWaitTest, ALostConnectionIsAskedAgainForAWhile)
{
    // Nothing is scripted, so every question fails like a lost connection.
    TaskWaitLimits limits;
    limits.withoutAnswer = 600ms;
    auto lost = Detail::waitForVimTask(*m_session, m_task, limits);
    ASSERT_FALSE(lost);
    EXPECT_EQ(lost.error().code(), ErrorCode::IoError);
    EXPECT_GE(count("RetrievePropertiesEx"), 2);
}

HttpResponse gone()
{
    HttpResponse response = soapResponse("<soapenv:Fault><faultstring>The object has already been deleted or has not "
                                         "been completely created</faultstring><detail><ManagedObjectNotFoundFault "
                                         "xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\" "
                                         "xsi:type=\"ManagedObjectNotFound\"/></detail></soapenv:Fault>");
    response.status = 500;
    return response;
}

constexpr Detail::RetryWait kShortWait{std::chrono::milliseconds(300), std::chrono::milliseconds(20)};

HttpResponse noSuchVm() { return soapResponse("<RetrievePropertiesExResponse xmlns=\"urn:vim25\"/>"); }

TEST_F(TaskWaitTest, AVmIsDeleted)
{
    m_fake.queueForOperation("Destroy_Task", taskStarted("Destroy_Task", "task-1"));
    poll(running(0));
    poll(properties({{"info.state", "success"}}));
    const Result<bool> deleted = Detail::destroyVm(*m_session, MoRef{"VirtualMachine", "vm-1"});
    ASSERT_TRUE(deleted) << deleted.error().toString();
    EXPECT_TRUE(deleted.value());
}

TEST_F(TaskWaitTest, AVmThatIsGoneIsNoError)
{
    const MoRef vm{"VirtualMachine", "vm-1"};

    // Gone before the deletion is asked for.
    m_fake.queueForOperation("Destroy_Task", gone());
    poll(noSuchVm());
    const Result<bool> before = Detail::destroyVm(*m_session, vm);
    ASSERT_TRUE(before) << before.error().toString();
    EXPECT_FALSE(before.value());

    // Gone while the deletion waited for its turn.
    m_fake.forgetOperation("Destroy_Task");
    m_fake.forgetOperation("RetrievePropertiesEx");
    m_fake.queueForOperation("Destroy_Task", taskStarted("Destroy_Task", "task-1"));
    poll(failed("The object has already been deleted or has not been completely created"));
    poll(noSuchVm());
    const Result<bool> meanwhile = Detail::destroyVm(*m_session, vm);
    ASSERT_TRUE(meanwhile) << meanwhile.error().toString();
    EXPECT_FALSE(meanwhile.value());
}

TEST_F(TaskWaitTest, AVmThatCannotBeDeletedIsAnError)
{
    m_fake.queueForOperation("Destroy_Task", taskStarted("Destroy_Task", "task-1"));
    poll(failed("The operation is not allowed in the current state."));
    poll(properties({{"name", "placeholder"}}));
    const Result<bool> kept = Detail::destroyVm(*m_session, MoRef{"VirtualMachine", "vm-1"});
    ASSERT_FALSE(kept);
    EXPECT_EQ(kept.error().code(), ErrorCode::IoError);
    EXPECT_NE(kept.error().message().find("not allowed in the current state"), std::string::npos)
        << kept.error().message();
}

HttpResponse mergeNeeded(bool needed)
{
    return properties({{"runtime.consolidationNeeded", needed ? "true" : "false"}});
}

TEST_F(TaskWaitTest, ARemovedSnapshotIsMergedOnceItsDiskIsNoLongerInUse)
{
    const MoRef vm{"VirtualMachine", "vm-1"};

    // Nothing is left behind.
    poll(mergeNeeded(false));
    const Result<bool> clean = Detail::mergeRemovedSnapshots(*m_session, vm, kShortWait);
    ASSERT_TRUE(clean) << clean.error().toString();
    EXPECT_FALSE(clean.value());
    EXPECT_EQ(count("ConsolidateVMDisks_Task"), 0);

    // The disk is in use at the first try and free at the second.
    m_fake.forgetOperation("RetrievePropertiesEx");
    m_fake.queueForOperation("ConsolidateVMDisks_Task", taskStarted("ConsolidateVMDisks_Task", "task-1"));
    m_fake.queueForOperation("ConsolidateVMDisks_Task", taskStarted("ConsolidateVMDisks_Task", "task-1"));
    poll(mergeNeeded(true));
    poll(failed("One or more disks are busy."));
    poll(mergeNeeded(true));
    poll(properties({{"info.state", "success"}}));
    poll(mergeNeeded(false));
    const Result<bool> merged = Detail::mergeRemovedSnapshots(*m_session, vm, kShortWait);
    ASSERT_TRUE(merged) << merged.error().toString();
    EXPECT_TRUE(merged.value());
    EXPECT_EQ(count("ConsolidateVMDisks_Task"), 2);
}

TEST_F(TaskWaitTest, ARemovedSnapshotThatCannotBeMergedIsAnError)
{
    for (int i = 0; i < 50; ++i) {
        m_fake.queueForOperation("ConsolidateVMDisks_Task", taskStarted("ConsolidateVMDisks_Task", "task-1"));
        poll(mergeNeeded(true));
        poll(failed("One or more disks are busy."));
    }
    const auto left = Detail::mergeRemovedSnapshots(*m_session, MoRef{"VirtualMachine", "vm-1"}, kShortWait);
    ASSERT_FALSE(left);
    EXPECT_EQ(left.error().code(), ErrorCode::IoError);
    EXPECT_NE(left.error().message().find("One or more disks are busy"), std::string::npos) << left.error().message();
}

HttpResponse initializing(int percent)
{
    return properties({{"state", "initializing"}, {"initializeProgress", std::to_string(percent)}});
}

TEST_F(TaskWaitTest, ALeaseIsWaitedForWhileItsDisksAreCreated)
{
    const MoRef lease{"HttpNfcLease", "lease-1"};
    for (const int percent : {0, 30, 60, 90}) {
        poll(initializing(percent));
    }
    poll(properties({{"state", "ready"}, {"info", "<leaseTimeout>300</leaseTimeout>"}}));
    std::vector<int> told;
    m_session->setTaskProgress([&told](const std::string& what, int percent) {
        EXPECT_EQ(what, "HttpNfcLease.initialize");
        told.push_back(percent);
    });
    TaskWaitLimits limits;
    limits.withoutProgress = 2500ms; // the waits add up to more
    pugi::xml_document storage;
    auto ready = Detail::waitForLeaseReady(*m_session, lease, storage, limits);
    ASSERT_TRUE(ready) << ready.error().toString();
    EXPECT_EQ(told, (std::vector<int>{0, 30, 60, 90}));
}

TEST_F(TaskWaitTest, ALeaseWithoutProgressIsGivenUp)
{
    poll(initializing(40));
    TaskWaitLimits limits;
    limits.withoutProgress = 600ms;
    pugi::xml_document storage;
    auto stuck = Detail::waitForLeaseReady(*m_session, MoRef{"HttpNfcLease", "lease-1"}, storage, limits);
    ASSERT_FALSE(stuck);
    EXPECT_NE(stuck.error().message().find("no progress (40%)"), std::string::npos) << stuck.error().message();
}

TEST_F(TaskWaitTest, ASnapshotIsRemovedAfterAStopAndOneThatStaysIsNamed)
{
    poll(properties({})); // no snapshot of that name yet
    poll(soapResponse("<RetrievePropertiesExResponse xmlns=\"urn:vim25\"><returnval><objects><obj type=\"Task\">x</obj>"
                      "<propSet><name>info.state</name><val>success</val></propSet><propSet><name>info.result</name>"
                      "<val type=\"VirtualMachineSnapshot\">snapshot-9</val></propSet>"
                      "</objects></returnval></RetrievePropertiesExResponse>")); // created
    poll(failed("The datastore is full.")); // removed the first time
    poll(properties({{"info.state", "success"}}));
    m_fake.queueForOperation("CreateSnapshot_Task", taskStarted("CreateSnapshot_Task", "task-1"));
    m_fake.queueForOperation("RemoveSnapshot_Task", taskStarted("RemoveSnapshot_Task", "task-2"));
    auto scope = Detail::SnapshotScope::create(*m_session, MoRef{"VirtualMachine", "vm-7"}, "reading");
    ASSERT_TRUE(scope) << scope.error().toString();

    std::stop_source stop;
    stop.request_stop();
    m_session->setStopToken(stop.get_token());
    const Error left = scope.value()->remove();
    ASSERT_FALSE(left.ok());
    for (const char* part : {"'reading'", "snapshot-9", "vm-7", "The datastore is full."}) {
        EXPECT_NE(left.message().find(part), std::string::npos) << left.message();
    }
    EXPECT_TRUE(scope.value()->remove().ok());
    scope.value().reset(); // has nothing left to do
    EXPECT_EQ(count("RemoveSnapshot_Task"), 2);
}

HttpResponse objectProperties(const std::string& type, const std::string& id, const std::string& props)
{
    return soapResponse("<RetrievePropertiesExResponse xmlns=\"urn:vim25\"><returnval><objects><obj type=\"" + type +
                        "\">" + id + "</obj>" + props + "</objects></returnval></RetrievePropertiesExResponse>");
}

/// The VM vm-9 in the folder "[ds] upload", with `disks` disks.
HttpResponse vmWithDisks(int disks)
{
    std::string devices;
    for (int i = 0; i < disks; ++i) {
        const std::string number = std::to_string(i);
        devices += "<VirtualDevice xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\" xsi:type=\"VirtualDisk\">"
                   "<key>200" + number + "</key><backing xsi:type=\"VirtualDiskFlatVer2BackingInfo\">"
                   "<fileName>[ds] upload/disk" + number + ".vmdk</fileName></backing>"
                   "<controllerKey>1000</controllerKey><unitNumber>" + number + "</unitNumber>"
                   "<capacityInBytes>1048576</capacityInBytes></VirtualDevice>";
    }
    return objectProperties("VirtualMachine", "vm-9",
                            "<propSet><name>name</name><val>upload</val></propSet>"
                            "<propSet><name>config.files.vmPathName</name><val>[ds] upload/upload.vmx</val></propSet>"
                            "<propSet><name>config.hardware.device</name><val>" + devices + "</val></propSet>");
}

// A stop before the uploaded disk has a place in its VM leaves neither the disk nor the VM it came with.
TEST_F(TaskWaitTest, AStopBeforeAnAttachRemovesTheUploadAndItsPlaceholderVm)
{
    const auto answer = objectProperties;
    poll(vmWithDisks(1));
    poll(answer("VirtualMachine", "vm-9",
                "<propSet><name>parent</name><val type=\"Datacenter\">datacenter-2</val></propSet>"));
    poll(answer("Datacenter", "datacenter-2", "<propSet><name>name</name><val>dc</val></propSet>"));
    poll(properties({{"info.state", "success"}}));
    m_fake.queueForOperation("UnregisterVM", soapResponse("<UnregisterVMResponse xmlns=\"urn:vim25\"/>"));
    m_fake.queueForOperation("DeleteDatastoreFile_Task", taskStarted("DeleteDatastoreFile_Task", "task-3"));

    std::stop_source stop;
    stop.request_stop();
    m_session->setStopToken(stop.get_token());
    Detail::DiskAttachSpec spec;
    spec.placeholderVm = MoRef{"VirtualMachine", "vm-9"};
    spec.targetVm = MoRef{"VirtualMachine", "vm-1"};
    auto attached = Detail::attachUploadedDisk(*m_session, spec);
    ASSERT_FALSE(attached);
    EXPECT_EQ(attached.error().code(), ErrorCode::Cancelled) << attached.error().toString();
    EXPECT_EQ(count("UnregisterVM"), 1);
    ASSERT_EQ(count("DeleteDatastoreFile_Task"), 1);
    bool folderNamed = false;
    for (const auto& request : m_fake.m_requests) {
        folderNamed = folderNamed || request.body.find("<name>[ds] upload</name>") != std::string::npos;
    }
    EXPECT_TRUE(folderNamed);
}

// The step before the attach, the search for the target VM, fails the same way after a stop.
TEST_F(TaskWaitTest, AStepBeforeTheAttachRemovesTheUploadOnlyAfterAStop)
{
    const MoRef upload{"VirtualMachine", "vm-9"};
    const Error kept = Detail::removeUploadAfterStop(*m_session, upload, Error(ErrorCode::IoError, "no such VM"));
    EXPECT_EQ(kept.message(), "no such VM");
    EXPECT_EQ(count("RetrievePropertiesEx"), 0);
    EXPECT_EQ(count("UnregisterVM"), 0);

    poll(vmWithDisks(1));
    poll(objectProperties("VirtualMachine", "vm-9",
                          "<propSet><name>parent</name><val type=\"Datacenter\">datacenter-2</val></propSet>"));
    poll(objectProperties("Datacenter", "datacenter-2", "<propSet><name>name</name><val>dc</val></propSet>"));
    poll(properties({{"info.state", "success"}}));
    m_fake.queueForOperation("UnregisterVM", soapResponse("<UnregisterVMResponse xmlns=\"urn:vim25\"/>"));
    m_fake.queueForOperation("DeleteDatastoreFile_Task", taskStarted("DeleteDatastoreFile_Task", "task-3"));
    std::stop_source stop;
    stop.request_stop();
    m_session->setStopToken(stop.get_token());
    const Error stopped = Detail::removeUploadAfterStop(*m_session, upload, Error(ErrorCode::Cancelled, "stopped"));
    EXPECT_EQ(stopped.code(), ErrorCode::Cancelled) << stopped.toString();
    EXPECT_EQ(count("UnregisterVM"), 1);
    EXPECT_EQ(count("DeleteDatastoreFile_Task"), 1);
}

// The caller named a VM that no upload made: a stop doesn't turn the refusal into its removal.
TEST_F(TaskWaitTest, AStopBeforeAnAttachRemovesNoVmWithoutExactlyOneDisk)
{
    for (const int disks : {0, 2}) {
        SCOPED_TRACE(disks);
        m_fake.forgetOperation("RetrievePropertiesEx");
        poll(vmWithDisks(disks));
        std::stop_source stop;
        stop.request_stop();
        m_session->setStopToken(stop.get_token());
        Detail::DiskAttachSpec spec;
        spec.placeholderVm = MoRef{"VirtualMachine", "vm-9"};
        spec.targetVm = MoRef{"VirtualMachine", "vm-1"};
        auto attached = Detail::attachUploadedDisk(*m_session, spec);
        ASSERT_FALSE(attached);
        EXPECT_EQ(attached.error().code(), ErrorCode::IoError) << attached.error().toString();
        EXPECT_NE(attached.error().message().find("expected exactly 1"), std::string::npos)
            << attached.error().message();
        EXPECT_EQ(count("UnregisterVM"), 0);
        EXPECT_EQ(count("DeleteDatastoreFile_Task"), 0);
    }
}

// An import that was given up, on a VM whose files are in the folder "[ds] upload".
class GivenUpImportTest : public TaskWaitTest
{
protected:
    void vmIn(const std::string& folder)
    {
        poll(properties({{"name", "upload"}, {"config.files.vmPathName", folder + "upload.vmx"}}));
        poll(objectProperties("VirtualMachine", "vm-9",
                              "<propSet><name>parent</name><val type=\"Datacenter\">datacenter-2</val></propSet>"));
        poll(objectProperties("Datacenter", "datacenter-2", "<propSet><name>name</name><val>dc</val></propSet>"));
    }

    Error remove()
    {
        m_fake.queueForOperation("DeleteDatastoreFile_Task", taskStarted("DeleteDatastoreFile_Task", "task-3"));
        return Detail::removeGivenUpPlaceholder(
            *m_session, MoRef{"VirtualMachine", "vm-9"},
            [this]() -> Error {
                ++m_aborts;
                EXPECT_EQ(count("Destroy_Task"), 0) << "the import has to end before the VM can be deleted";
                return {};
            },
            kShortWait);
    }

    int m_aborts = 0;
};

TEST_F(GivenUpImportTest, AnAbortedImportTakesItsVmAndFilesWithIt)
{
    vmIn("[ds] upload/");
    m_fake.queueForOperation("Destroy_Task", gone());
    poll(noSuchVm());
    poll(failed("File [ds] upload was not found"));
    const Error removed = remove();
    EXPECT_TRUE(removed.ok()) << removed.toString();
    EXPECT_EQ(m_aborts, 1);
}

TEST_F(GivenUpImportTest, AFolderWhoseDiskIsStillOpenIsDeletedLater)
{
    vmIn("[ds] upload/");
    m_fake.queueForOperation("Destroy_Task", gone());
    poll(noSuchVm());
    poll(failed("Cannot delete file [ds] upload"));
    poll(failed("Cannot delete file [ds] upload"));
    poll(properties({{"info.state", "success"}}));
    const Error removed = remove();
    EXPECT_TRUE(removed.ok()) << removed.toString();
    EXPECT_EQ(count("DeleteDatastoreFile_Task"), 3);
}

TEST_F(GivenUpImportTest, AFolderThatCannotBeDeletedIsNamed)
{
    vmIn("[ds] upload/");
    m_fake.queueForOperation("Destroy_Task", gone());
    poll(noSuchVm());
    poll(failed("Cannot delete file [ds] upload"));
    const Error removed = remove();
    EXPECT_EQ(removed.code(), ErrorCode::IoError);
    EXPECT_NE(removed.message().find("folder [ds] upload could not be deleted"), std::string::npos)
        << removed.message();
}

// Nobody would find the files then, so the deletion waits for the end of the lease, which takes them with it.
TEST_F(GivenUpImportTest, AnImportWithoutAKnownFolderIsNotAborted)
{
    vmIn("[ds] ");
    m_fake.queueForOperation("Destroy_Task", taskStarted("Destroy_Task", "task-1"));
    poll(properties({{"info.state", "success"}}));
    const Error removed = remove();
    EXPECT_TRUE(removed.ok()) << removed.toString();
    EXPECT_EQ(m_aborts, 0);
    EXPECT_EQ(count("Destroy_Task"), 1);
    EXPECT_EQ(count("DeleteDatastoreFile_Task"), 0);
}

} // namespace
} // namespace VSphereSoap
