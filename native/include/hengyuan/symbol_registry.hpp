// SPDX-License-Identifier: proprietary
// symbol_registry.hpp — L4 §5.3/§5.3.1: the live, durably-backed symbol-rules registry.
//
// account_truth.hpp's own comment on SymbolRules::rules_version used to say "No SymbolRegistry
// class exists in this codebase yet" -- this file is that class.
//
// Governance: this is NOT account_truth.hpp's L1 ("pure logic, no network, no secret") tier --
// refresh_from_exchange_info() takes a DurableControlPlaneSink&, a persistence dependency that
// would break that file's boundary. It also has no network dependency of its own (that's
// BinancePrivateRestClient::fetch_exchange_info() in binance_private_rest.hpp) — this class only
// consumes an already-fetched-and-parsed ParsedExchangeInfo and durably publishes it.
//
// §5.3.1's core invariant, enforced by construction here, not by caller discipline: a symbol
// registry refresh is durable-write-then-swap, never swap-then-write. If the durable append is
// not Acked, current_rules()/current_rules_version() keep returning exactly what they returned
// before this call -- the old rules stay in effect, and they are still a fully-persisted state
// (not a half-applied one), because nothing about the in-memory table was ever touched before
// the Ack.

#pragma once

#include <hengyuan/account_truth.hpp>
#include <hengyuan/durable_control_plane.hpp>

#include <array>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string_view>

namespace hy {

// Why refresh_from_exchange_info() published nothing. None means it published.
enum class SymbolRefreshRefusal : std::uint8_t {
    None = 0,
    CapacityExceeded = 1,      // more entries than kMaxSymbols
    InvalidName = 2,           // an entry's name is empty or not NUL-terminated
    DuplicateName = 3,         // one name at two positions, i.e. two symbol_ids for one symbol
    BoundIdRemoved = 4,        // fewer entries than there are published symbol_ids
    BoundIdRenamed = 5,        // a published symbol_id would name a different symbol
    DurableWriteNotAcked = 6,  // the snapshot append was not Acked
};

constexpr const char* symbol_refresh_refusal_name(SymbolRefreshRefusal r) noexcept {
    switch (r) {
        case SymbolRefreshRefusal::None: return "None";
        case SymbolRefreshRefusal::CapacityExceeded: return "CapacityExceeded";
        case SymbolRefreshRefusal::InvalidName: return "InvalidName";
        case SymbolRefreshRefusal::DuplicateName: return "DuplicateName";
        case SymbolRefreshRefusal::BoundIdRemoved: return "BoundIdRemoved";
        case SymbolRefreshRefusal::BoundIdRenamed: return "BoundIdRenamed";
        case SymbolRefreshRefusal::DurableWriteNotAcked: return "DurableWriteNotAcked";
    }
    return "?";
}

class SymbolRegistry {
public:
    // Returns the SymbolRules currently published for `symbol_id`, or a default-constructed
    // SymbolRules{} (rules_version == 0) if `symbol_id` is out of range or has never been
    // registered by a successful refresh_from_exchange_info() call. rules_version == 0 is
    // reserved for exactly this "unknown/unavailable" case (account_truth.hpp's own comment on
    // SymbolRules::rules_version) -- a caller reading an unregistered symbol_id therefore fails
    // closed at live_submit_orchestrator.hpp's Gate "1" stale-version check by construction,
    // with no separate null-check required.
    //
    // Returned BY VALUE, copied inside the shared lock: this system's own SubmitPort doc comment
    // (live_submit_orchestrator.hpp) already makes the point this class's design follows —  "a
    // bare atomic swap of a multi-field struct cannot honestly provide no-torn-read without a
    // lock or a real double-buffer scheme". A reader here always sees one complete, internally
    // consistent SymbolRules snapshot, never a partially-updated one.
    SymbolRules current_rules(std::uint32_t symbol_id) const noexcept {
        std::shared_lock lock(mu_);
        if (symbol_id >= registered_count_) return SymbolRules{};
        // registered_count_ is only ever assigned kMaxSymbols-bounded values (see
        // refresh_from_exchange_info()'s own capacity check), so this access is genuinely safe
        // -- but GCC 14 at -O3 emits a false-positive -Warray-bounds here once a caller passes a
        // compile-time-constant, well-out-of-range symbol_id (e.g. this class's own test suite
        // deliberately does, to exercise the bounds check above): it evaluates table_[symbol_id]
        // symbolically against std::array's static extent using that literal before fully
        // proving the guard above makes this line unreachable for that value. A well-documented
        // GCC diagnostic-quality limitation with std::array::operator[] behind a runtime bounds
        // check, not a real bug -- see e.g. GCC PR 105651/106433. MSVC and Clang do not raise
        // this; scoped narrowly to this one line rather than weakened repo-wide.
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Warray-bounds"
#endif
        return table_[symbol_id];
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
    }

    // A version-only, symbol-independent fast check -- the natural injection point for
    // SubmitPort::CurrentRulesVersionFn (live_submit_orchestrator.hpp's Gate "1" quick
    // pre-check, which compares a version number, not a specific symbol's rules). Wiring an
    // actual CurrentRulesVersionFn to a SymbolRegistry instance (e.g. a small free function or
    // lambda closing over `this`) is a follow-up integration task, not done here.
    std::uint32_t current_rules_version() const noexcept {
        std::shared_lock lock(mu_);
        return published_version_;
    }

    // §5.3.1's mandatory three-step sequence. `parsed` is already-fetched-and-parsed data
    // (BinancePrivateRestClient::fetch_exchange_info(), binance_private_rest.hpp); this function
    // performs no network I/O of its own.
    //   0. identity_refusal(): a list that would not keep every published symbol_id on its symbol
    //      is refused here, before anything is written or published.
    //   1. Build the new snapshot in a LOCAL array. table_ is not touched yet.
    //   2. sink.append_snapshot(...) — durably write and require Ack. Not Acked -> return false
    //      immediately; table_, registered_count_, and published_version_ are all left exactly
    //      as they were (the old, already-durable state remains in effect).
    //   3. Only once Acked: take the write lock, replace table_ wholesale, and stamp the new
    //      version into every replaced entry's own rules_version field -- Gate "1"
    //      (live_submit_orchestrator.hpp) reads pre_trade_rules_snapshot.rules_version, i.e. the
    //      version carried BY EACH RECORD, not a version read from a side channel.
    //
    // Caller contract (documented here, not runtime-enforced -- §9's full single-owner
    // actor/scheduler model is out of this slice's scope, same posture BoundHmacCredentials
    // already takes for its own single-thread contract): only the owner actor thread may call
    // this, and only after finishing a RefreshRegistry task.
    //
    // `parsed.symbols` is positionally keyed by symbol_id -- parsed.symbols[i] becomes the rules
    // for symbol_id == i (the same "stable index space" convention hot_thread.hpp's
    // books_[symbol_id] uses). FI-039: once a symbol_id is bound to a name, a later list must
    // carry that name at that position, or the whole refresh is refused and the previous snapshot
    // stays. New symbols may only be appended after the bound ids. A reordered list is refused,
    // not remapped. An id is bound by this object's own publications, and by the names of an
    // earlier run given to require_recorded_names(); without that call the first refresh of a new
    // process accepts whatever order it is given.
    //
    // On a false return `refusal` (if given) says why; on true it is None.
    bool refresh_from_exchange_info(DurableControlPlaneSink& sink,
                                     const ParsedExchangeInfo& parsed,
                                     SymbolRefreshRefusal* refusal = nullptr) noexcept {
        const SymbolRefreshRefusal identity = identity_refusal(parsed);
        if (refusal != nullptr) *refusal = identity;
        if (identity != SymbolRefreshRefusal::None) [[unlikely]] return false;

        // rules_version 0 is reserved for "unknown/unavailable" (account_truth.hpp); the first
        // successful refresh must therefore publish version 1, and every later refresh strictly
        // increments -- a rules_version can never be reused or go backwards.
        const std::uint32_t new_version = published_version_ + 1;

        std::array<SymbolRules, kMaxSymbols> new_table{};
        for (std::size_t i = 0; i < parsed.symbol_count; ++i) {
            new_table[i] = parsed.symbols[i];
            new_table[i].rules_version = new_version;
        }

        SymbolRegistrySnapshotPayload snap{};
        snap.timestamp_ms = parsed.server_time_ms;
        snap.rules_version = new_version;
        snap.symbol_count = static_cast<std::uint32_t>(parsed.symbol_count);

        const auto result = sink.append_snapshot(
            snap, std::span<const SymbolRules>(new_table.data(), parsed.symbol_count));
        if (!result.acked()) {
            if (refusal != nullptr) *refusal = SymbolRefreshRefusal::DurableWriteNotAcked;
            return false;
        }

        {
            std::unique_lock lock(mu_);
            table_ = new_table;
            registered_count_ = parsed.symbol_count;
            published_version_ = new_version;
        }
        bound_count_ = parsed.symbol_count;
        return true;
    }

    // FI-039 across restarts: binds symbol_id i to recorded_names[i], the name an earlier run
    // published for it, so that the first refresh of this process is held to it like a later one.
    // It publishes nothing: current_rules() still answers "unknown". Owner thread only, once,
    // before the first refresh. False, with nothing bound, if a refresh or an earlier call came
    // first, there are more names than kMaxSymbols, or a name is empty, too long or repeated.
    bool require_recorded_names(std::span<const std::string_view> recorded_names) noexcept {
        if (published_version_ != 0 || bound_count_ != 0 || recorded_names.size() > kMaxSymbols) return false;
        for (std::size_t i = 0; i < recorded_names.size(); ++i) {
            const std::string_view name = recorded_names[i];
            if (name.empty() || name.size() >= kSymbolNameLen || name.find('\0') != std::string_view::npos) return false;
            for (std::size_t j = 0; j < i; ++j) {
                if (recorded_names[j] == name) return false;
            }
        }
        std::unique_lock lock(mu_);
        for (std::size_t i = 0; i < recorded_names.size(); ++i) {
            recorded_names[i].copy(table_[i].symbol, kSymbolNameLen - 1);
        }
        bound_count_ = recorded_names.size();
        return true;
    }

private:
    // Reads table_ and bound_count_ without mu_: only the owner thread that calls
    // refresh_from_exchange_info() and require_recorded_names() writes them.
    SymbolRefreshRefusal identity_refusal(const ParsedExchangeInfo& parsed) const noexcept {
        // Defensive re-check: fetch_exchange_info() is documented to already fail closed with
        // CapacityExceeded before ever writing past kMaxSymbols, but this is a public entry
        // point taking externally-sourced data -- verify the invariant here too rather than
        // trust the one producer never to violate it.
        if (parsed.symbol_count > kMaxSymbols) return SymbolRefreshRefusal::CapacityExceeded;

        std::array<std::string_view, kMaxSymbols> names{};
        for (std::size_t i = 0; i < parsed.symbol_count; ++i) {
            const char* name = parsed.symbols[i].symbol;
            const void* end = std::memchr(name, '\0', kSymbolNameLen);
            if (end == nullptr || end == name) return SymbolRefreshRefusal::InvalidName;
            names[i] = std::string_view(name, static_cast<std::size_t>(static_cast<const char*>(end) - name));
            for (std::size_t j = 0; j < i; ++j) {
                if (names[j] == names[i]) return SymbolRefreshRefusal::DuplicateName;
            }
        }

        if (parsed.symbol_count < bound_count_) return SymbolRefreshRefusal::BoundIdRemoved;
        for (std::size_t i = 0; i < bound_count_; ++i) {
            if (names[i] != table_[i].symbol_name()) return SymbolRefreshRefusal::BoundIdRenamed;
        }
        return SymbolRefreshRefusal::None;
    }

    mutable std::shared_mutex mu_;
    std::array<SymbolRules, kMaxSymbols> table_{};
    std::size_t registered_count_{0};
    std::size_t bound_count_{0};  // ids whose name in table_ must not change: the published ones, or those of an earlier run
    std::uint32_t published_version_{0};
};

}  // namespace hy
