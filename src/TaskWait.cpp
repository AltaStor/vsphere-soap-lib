// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)

// vSphere task polling helper

#include "TaskWait.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>

#include "SoapLog.hpp"
#include "StopWait.hpp"
#include "vsphere-soap/Error.hpp"

namespace VSphereSoap::Detail {

using VSphereSoap::Error;
using VSphereSoap::ErrorCode;

namespace {

struct TaskState {
    std::string state;
    MoRef result;
    std::string error;
    std::string operation; // e.g. "VirtualDiskManager.eagerZeroVirtualDisk"
    int percent = 0;
    bool cancelable = false;
};

Result<TaskState> readTask(VimSession& session, const MoRef& task, SoapFaultInfo& fault)
{
    pugi::xml_document request = makeVimRequest("RetrievePropertiesEx", session.propertyCollector());
    pugi::xml_node op = request.document_element();
    pugi::xml_node specSet = op.append_child("specSet");
    pugi::xml_node propSet = specSet.append_child("propSet");
    propSet.append_child("type").text() = "Task";
    propSet.append_child("all").text() = "false";
    for (const char* path : {"info.state", "info.result", "info.error", "info.progress", "info.cancelable",
                             "info.descriptionId"}) {
        propSet.append_child("pathSet").text() = path;
    }
    pugi::xml_node objectSet = specSet.append_child("objectSet");
    pugi::xml_node obj = objectSet.append_child("obj");
    obj.append_attribute("type") = task.type.c_str();
    obj.text() = task.value.c_str();
    op.append_child("options");

    auto callResult = session.call(op, &fault);
    if (!callResult) {
        return std::move(callResult).error();
    }

    TaskState out;
    const pugi::xml_node objectContent = returnval(soapBodyContent(callResult.value())).child("objects");
    for (pugi::xml_node prop = objectContent.child("propSet"); prop; prop = prop.next_sibling("propSet")) {
        const std::string name = prop.child("name").text().as_string();
        const pugi::xml_node val = prop.child("val");
        if (name == "info.state") {
            out.state = val.text().as_string();
        } else if (name == "info.result") {
            out.result = parseMoRef(val);
        } else if (name == "info.error") {
            out.error = val.child("localizedMessage").text().as_string();
        } else if (name == "info.progress") {
            out.percent = val.text().as_int();
        } else if (name == "info.cancelable") {
            out.cancelable = val.text().as_bool();
        } else if (name == "info.descriptionId") {
            out.operation = val.text().as_string();
        }
    }
    // Every task has a state. Without one nothing is known about it, which must not pass for a task that runs.
    if (out.state.empty()) {
        return Error(ErrorCode::IoError, "the server gives no state of the task");
    }
    return out;
}

std::string minutesText(std::chrono::milliseconds time)
{
    return std::to_string(std::chrono::duration_cast<std::chrono::minutes>(time).count()) + " min";
}

/// What a stop leaves of a wait: the session goes on without it, until the server has not answered for `patience`.
/// Then a stop of its own ends the request that is waiting, and every later one.
class AfterStop {
public:
    AfterStop(VimSession& session, std::chrono::milliseconds patience)
        : m_ignored(session), m_patience(patience), m_deadline(Clock::now() + patience)
    {
        session.setStopToken(m_giveUp.get_token());
        m_watch = std::jthread([this](const std::stop_token& over) { watch(over); });
    }

    void answered()
    {
        const std::lock_guard lock(m_mutex);
        m_deadline = Clock::now() + m_patience;
    }
    bool gaveUp() const { return m_giveUp.stop_requested(); }

private:
    using Clock = std::chrono::steady_clock;

    void watch(const std::stop_token& over)
    {
        std::unique_lock lock(m_mutex);
        while (!over.stop_requested()) {
            const Clock::time_point deadline = m_deadline;
            if (Clock::now() >= deadline) {
                lock.unlock();
                m_giveUp.request_stop();
                return;
            }
            m_over.wait_until(lock, over, deadline, [] { return false; });
        }
    }

    VimSession::IgnoreStop m_ignored; // puts the session's own token back
    std::chrono::milliseconds m_patience;
    std::stop_source m_giveUp;
    std::mutex m_mutex;
    std::condition_variable_any m_over;
    Clock::time_point m_deadline;
    std::jthread m_watch; // last: it ends before what it uses
};

} // namespace

Result<MoRef> waitForVimTask(VimSession& session, const MoRef& task, const TaskWaitLimits& limits)
{
    using Clock = std::chrono::steady_clock;
    constexpr auto kFirstBackoff = std::chrono::milliseconds(250);
    constexpr auto kMaxBackoff = std::chrono::milliseconds(5000);
    auto backoff = kFirstBackoff;
    auto lastAnswer = Clock::now();
    auto lastProgress = lastAnswer;
    std::optional<int> percent;
    std::optional<AfterStop> stopping; // set once the stop has been acted on
    bool cancelAsked = false;

    for (;;) {
        if (!stopping && session.stopToken().stop_requested()) {
            stopping.emplace(session, limits.withoutAnswerOnceStopped);
            lastProgress = Clock::now();
            backoff = kFirstBackoff;
        }

        SoapFaultInfo fault;
        auto read = readTask(session, task, fault);
        const auto now = Clock::now();
        if (!read) {
            if (stopping && stopping->gaveUp()) {
                return Error(ErrorCode::Cancelled, "stopped while the server did not answer about vSphere task " +
                                                       task.value + ", which may still be running");
            }
            if (read.error().code() == ErrorCode::Cancelled) {
                continue; // by the stop, which the next round acts on
            }
            const bool refused = !fault.typeName.empty() || !fault.faultString.empty();
            if (refused || read.error().code() != ErrorCode::IoError || now - lastAnswer >= limits.withoutAnswer) {
                return std::move(read).error();
            }
            logger()->warn("asking about vSphere task {} failed ({}); asking again", task.value,
                           read.error().toString());
        } else {
            lastAnswer = now;
            if (stopping) {
                stopping->answered();
            }
            const TaskState& info = read.value();
            const std::string what =
                "vSphere task " + task.value + (info.operation.empty() ? "" : " (" + info.operation + ")");
            if (info.state == "success") {
                return info.result;
            }
            if (info.state == "error") {
                const std::string why = info.error.empty() ? "unknown error" : info.error;
                if (stopping) {
                    return Error(ErrorCode::Cancelled, what + " ended on a stop: " + why);
                }
                return Error(ErrorCode::IoError, what + " failed: " + why);
            }

            if (percent != info.percent) {
                percent = info.percent;
                lastProgress = now;
            }
            if (const auto& tell = session.taskProgress(); tell && !stopping) {
                tell(info.operation, info.percent);
            }
            if (stopping && !cancelAsked && info.cancelable) {
                cancelAsked = true;
                logger()->info("cancelling {} on a stop", what);
                const pugi::xml_document request = makeVimRequest("CancelTask", task);
                if (auto cancelled = session.call(request.document_element()); !cancelled) {
                    logger()->warn("cancelling {} failed: {}", what, cancelled.error().toString());
                }
            }
            const auto limit = stopping ? limits.withoutProgressOnceStopped : limits.withoutProgress;
            if (now - lastProgress >= limit) {
                return Error(ErrorCode::IoError, what + " has made no progress for " + minutesText(limit) +
                                                     " and may still be running (" + std::to_string(info.percent) +
                                                     "%)");
            }
        }
        sleepUnlessStopped(backoff, session.stopToken());
        backoff = std::min(backoff * 2, kMaxBackoff);
    }
}

Result<pugi::xml_document> retrieveVmProperty(VimSession& session, const MoRef& vm, const std::string& path,
                                              bool mayBeGone)
{
    pugi::xml_document request = makeVimRequest("RetrievePropertiesEx", session.propertyCollector());
    pugi::xml_node op = request.document_element();
    pugi::xml_node specSet = op.append_child("specSet");
    pugi::xml_node propSet = specSet.append_child("propSet");
    propSet.append_child("type").text() = "VirtualMachine";
    propSet.append_child("all").text() = "false";
    propSet.append_child("pathSet").text() = path.c_str();
    pugi::xml_node obj = specSet.append_child("objectSet").append_child("obj");
    obj.append_attribute("type") = vm.type.c_str();
    obj.text() = vm.value.c_str();
    if (mayBeGone) {
        specSet.append_child("reportMissingObjectsInResults").text() = "true";
    }
    op.append_child("options");
    return session.call(op);
}

pugi::xml_node propertyValue(const pugi::xml_document& response, const std::string& path)
{
    const pugi::xml_node object = returnval(soapBodyContent(response)).child("objects");
    for (pugi::xml_node prop = object.child("propSet"); prop; prop = prop.next_sibling("propSet")) {
        if (path == prop.child("name").text().as_string()) {
            return prop.child("val");
        }
    }
    return {};
}

namespace {

Error startAndAwaitDeletion(VimSession& session, const MoRef& vm)
{
    const pugi::xml_document request = makeVimRequest("Destroy_Task", vm);
    auto started = session.call(request.document_element());
    if (!started) {
        return std::move(started).error();
    }
    const MoRef task = parseMoRef(soapBodyContent(started.value()).child("returnval"));
    if (task.empty()) {
        return Error(ErrorCode::InvalidFormat, "Destroy_Task response missing task MoRef");
    }
    if (auto ended = waitForVimTask(session, task); !ended) {
        return std::move(ended).error();
    }
    return {};
}

} // namespace

Result<bool> destroyVm(VimSession& session, const MoRef& vm)
{
    Error failed = startAndAwaitDeletion(session, vm);
    if (failed.ok()) {
        return true;
    }
    if (auto answer = retrieveVmProperty(session, vm, "name", true);
        answer && !returnval(soapBodyContent(answer.value())).child("objects")) {
        return false;
    }
    return failed;
}

} // namespace VSphereSoap::Detail
