// SPDX-License-Identifier: proprietary
// store_control_log.hpp -- opens the control-plane log of an existing order store: `control.log` in the directory of the audit log,
// signed with the store's own key ring and audit key id. That is the layout hy_r6_prepare_drill creates.
//
// THE LOG IS NEVER CREATED HERE. Nothing in the store records that a control-plane log ever existed (the two logs do not name each
// other, blueprint L-50), so after a deletion of the log and its tip anchor a new log could not be told from a lost one, and whatever
// the old one held would be gone without a trace. Every tool of this repo that creates a bound order store writes the log and one
// acknowledged symbol snapshot before it reports success, so a missing log, or one that holds no complete frame, is a refusal. A log
// from another store fails authentication, because each store has its own keys. What this cannot see: an older copy of the log put back
// together with its older tip anchor.
//
// ONE WRITER. ControlPlaneLogSink takes its own exclusive lock (control.log.cp.lock) and never waits for it. Callers open the audit log
// first, as hy_operator_resolve does.

#pragma once

#include <hengyuan/control_plane_log_sink.hpp>
#include <hengyuan/durable_control_plane.hpp>
#include <hengyuan/key_ring.hpp>
#include <hengyuan/symbol_registry.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace hy {

inline constexpr std::string_view kStoreControlLogName = "control.log";

inline std::string store_control_log_path(const std::string& audit_log_path) {
    return (std::filesystem::path(audit_log_path).parent_path() / kStoreControlLogName).string();
}

enum class ControlLogOpenStatus : std::uint8_t {
    NotOpened = 0,
    Ok = 1,
    Missing = 2,        // no regular file at that path (a link counts as missing)
    Unavailable = 3,    // the lock or the file could not be taken: another process has it, or the OS refused
    NotRecovered = 4,   // wrong key, damaged, cut below its tip anchor, or unreadable; the file is left as it was
    NoFrame = 5,        // not one complete frame: never finished being created, or emptied
};

constexpr const char* control_log_open_status_text(ControlLogOpenStatus s) noexcept {
    switch (s) {
        case ControlLogOpenStatus::NotOpened: return "not opened";
        case ControlLogOpenStatus::Ok: return "ok";
        case ControlLogOpenStatus::Missing: return "it is missing, and is never created for an existing store";
        case ControlLogOpenStatus::Unavailable: return "it could not be locked or opened (is another process using the store?)";
        case ControlLogOpenStatus::NotRecovered: return "it did not recover (wrong key, damaged, or cut short)";
        case ControlLogOpenStatus::NoFrame: return "it holds no complete record";
    }
    return "?";
}

struct StoreControlLog {
    ControlLogOpenStatus status{ControlLogOpenStatus::NotOpened};
    std::unique_ptr<ControlPlaneLogSink> sink;  // set only when status is Ok; `keys` must outlive it
};

inline StoreControlLog open_store_control_log(const std::string& audit_log_path, KeyRing& keys, std::uint32_t audit_key_id) {
    const std::string path = store_control_log_path(audit_log_path);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(path, ec)) || ec) {
        return {ControlLogOpenStatus::Missing, nullptr};
    }
    auto sink = std::make_unique<ControlPlaneLogSink>(path, keys, audit_key_id);
    if (!sink->is_open()) return {ControlLogOpenStatus::Unavailable, nullptr};
    // The sink says Recovered exactly when it read at least one complete, authenticated frame, and Clean for an empty log without a tip.
    if (!sink->fenced() && sink->recovery_status() == RecoveryScanStatus::Clean) return {ControlLogOpenStatus::NoFrame, nullptr};
    if (sink->fenced() || sink->recovery_status() != RecoveryScanStatus::Recovered) return {ControlLogOpenStatus::NotRecovered, nullptr};
    return {ControlLogOpenStatus::Ok, std::move(sink)};
}

// FI-039: holds `registry` to the symbol_id -> name mapping that the log's snapshots record, before its first refresh. False, with
// nothing bound, if the log does not give each recorded id exactly one symbol: two snapshots that disagree, a name that is not a
// symbol, or one name at two ids. A log that records no symbol binds nothing.
inline bool bind_recorded_symbol_names(SymbolRegistry& registry, const ControlPlaneLogSink& log) noexcept {
    std::array<std::string_view, kMaxSymbols> names{};
    std::size_t count = 0;
    for (std::uint32_t id = 0; id < kMaxSymbols; ++id) {
        const SymbolNameLookup recorded = log.recovered_symbol_name(id);
        if (recorded.status == SymbolNameStatus::Unknown) continue;
        if (recorded.status != SymbolNameStatus::Known || id != count) return false;
        names[count++] = recorded.name;
    }
    return registry.require_recorded_names(std::span<const std::string_view>(names.data(), count));
}

}  // namespace hy
