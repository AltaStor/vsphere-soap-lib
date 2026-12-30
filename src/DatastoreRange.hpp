// SPDX-License-Identifier: Apache-2.0
// Copyright © 2026 Norvitex OÜ (AltaStor.com)

// Ranged reads of a disk's flat file over the datastore's HTTPS access

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <stop_token>
#include <string>

#include "RangeReadAhead.hpp"
#include "vsphere-soap/Result.hpp"
#include "vsphere-soap/vim/IHttpTransport.hpp"
#include "vsphere-soap/vim/VimSession.hpp"

namespace VSphereSoap::Detail {

/// One ranged GET of exactly `out.size()` bytes at `offset` of the flat file at `target`. Connection failures and
/// 5xx answers (vCenter's datastore proxy sends an empty 500 when the host behind it is overloaded) are reported to
/// `busy` and retried with an exponential backoff, about 24 s in all; the Range header makes the request
/// idempotent. A 401 means that `session` has ended: it is renewed and the range read again with the new cookie.
/// A 404 can mean the same, for a read under way when the session ends. With a live session the range is read twice
/// more, a second apart, before the file counts as missing.
/// A short body or any other status fails at once.
/// Threads may share `session`, but not `transport`.
Result<std::uint64_t> getRange(Vim::IHttpTransport& transport, const std::string& target, Vim::VimSession& session,
                               std::uint64_t offset, std::span<std::byte> out,
                               const RangeReadAhead::ServerBusy& busy, const std::stop_token& stop);

} // namespace VSphereSoap::Detail
