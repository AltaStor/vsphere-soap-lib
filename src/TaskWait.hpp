// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)

// vSphere task polling helper

#pragma once

// Shared vSphere `Task` polling, extracted from SnapshotScope (its own original, still-only, caller) so
// the new disk-attach flow's several `_Task` operations (ReconfigVM_Task, MoveDatastoreFile_Task) don't
// grow a third near-identical copy of the same RetrievePropertiesEx polling loop.

#include <chrono>
#include <cstdint>

#include "vsphere-soap/vim/VimSession.hpp"
#include "vsphere-soap/vim/VimTypes.hpp"
#include "vsphere-soap/Error.hpp"
#include "vsphere-soap/Result.hpp"

namespace VSphereSoap::Detail {

using namespace VSphereSoap::Vim;

using VSphereSoap::Error;
using VSphereSoap::Result;

struct TaskWaitLimits {
    /// How long a task may stay at the same percentage.
    std::chrono::milliseconds withoutProgress{std::chrono::minutes(10)};
    /// The same after a stop: nobody waits for the task's work any more, only for its end.
    std::chrono::milliseconds withoutProgressOnceStopped{std::chrono::minutes(5)};
    /// How long the server may be out of reach. The task goes on meanwhile.
    std::chrono::milliseconds withoutAnswer{std::chrono::minutes(2)};
    /// The same after a stop, counted from the stop at the earliest. A request that waits for its answer ends with it.
    std::chrono::milliseconds withoutAnswerOnceStopped{std::chrono::seconds(5)};

    /// For a task whose work grows with a disk: zeroing it, moving it, merging a snapshot into it. One percent of a
    /// large disk on slow storage takes many minutes, and some of these tasks report no percentage at all: vCenter
    /// leaves a new eager-zeroed disk at 0% until it is finished. So `bytes`, the size of the disk where it is known,
    /// adds the time that writing it takes at 25 MiB/s.
    static TaskWaitLimits forDiskWork(std::uint64_t bytes = 0)
    {
        TaskWaitLimits limits;
        limits.withoutProgress = std::chrono::minutes(60) + std::chrono::seconds(bytes / (25ull << 20));
        return limits;
    }
};

/// Polls `Task.info` via the property collector with capped exponential backoff (250ms -> 5s) until its state
/// leaves "queued"/"running", for as long as the task makes progress (see `TaskWaitLimits`).
/// Tells `session.taskProgress()` its percentage at each look.
/// Returns `info.result` (empty `MoRef` if the task had none, e.g.
/// `RemoveSnapshot_Task`/`ReconfigVM_Task`) on "success".
/// Fails with `ErrorCode::IoError` on "error" (message taken from `info.error.localizedMessage`) or when a limit is
/// reached.
///
/// A stop on `session.stopToken()` cancels the task when it can be cancelled. Its end is waited for either way, so
/// that whoever cleans up next finds nothing still at work: `ErrorCode::Cancelled` when the task then failed, its
/// result when it had finished after all. Only a server that does not answer is not waited for: that is
/// `ErrorCode::Cancelled` too, and the task may still finish.
///
Result<MoRef> waitForVimTask(VimSession& session, const MoRef& task, const TaskWaitLimits& limits = {});

/// How long something that fails while ESXi still has a file open is tried again. It keeps one open for about a minute
/// after an upload into it was cut off.
struct RetryWait {
    std::chrono::milliseconds patience{std::chrono::minutes(3)};
    std::chrono::milliseconds pause{std::chrono::seconds(3)}; ///< between two tries
};

/// Asks for one property of `vm`; `propertyValue()` finds it in the answer.
/// A VM that does not exist is an error, or with `mayBeGone` an answer without any object.
Result<pugi::xml_document> retrieveVmProperty(VimSession& session, const MoRef& vm, const std::string& path,
                                              bool mayBeGone = false);

/// The `val` of a property in the answer to `retrieveVmProperty()`, empty when the VM has none.
pugi::xml_node propertyValue(const pugi::xml_document& response, const std::string& path);

/// `Destroy_Task`: deletes a VM and its files, and waits for it.
/// True when it did, false when the VM was gone by then: an aborted import takes its VM with it, which can come
/// before this task, or between its start and its turn.
///
Result<bool> destroyVm(VimSession& session, const MoRef& vm);

} // namespace VSphereSoap::Detail
