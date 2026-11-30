// SPDX-License-Identifier: proprietary
// durable_spot_ledger.hpp -- crash-safe WAL for LEDGER-01's SpotLedgerProjection.
//
// The order-audit frame format is untouched. This independent store binds a 256-byte execution
// WAL and its projection checkpoint to the same environment/account/store UUID/key ring. Every
// frame is HMACed and linked to its predecessor. A checkpoint is accepted only when replaying up
// to its sequence reproduces its state hash. A complete frame whose tip is one behind is the
// documented late-fsync window; a torn tail is discarded before any projection.

#pragma once

#include <hengyuan/durable_log_store.hpp>
#include <hengyuan/key_ring.hpp>
#include <hengyuan/secure_wipe.hpp>
#include <hengyuan/sha256.hpp>
#include <hengyuan/spot_ledger_projection.hpp>
#include <hengyuan/store_binding.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <span>
#include <string>
#include <system_error>
#include <vector>

namespace hy {

inline constexpr std::size_t kSpotLedgerFrameSize = 278;
inline constexpr std::size_t kSpotLedgerMacOffset = kSpotLedgerFrameSize - kMacLen;
inline constexpr std::size_t kSpotLedgerKeyIdOffset = kSpotLedgerMacOffset - 1 - sizeof(std::uint32_t);
inline constexpr std::size_t kSpotLedgerMacContentSize = kSpotLedgerKeyIdOffset + sizeof(std::uint32_t);
inline constexpr std::size_t kSpotLedgerTipSize = 8 + 1 + 8 + 8 + kMacLen + 4 + kMacLen;
inline constexpr char kSpotLedgerFrameMagic[] = "HYLEDG01";
inline constexpr char kSpotLedgerWalTipMagic[] = "HYLWAL01";
inline constexpr char kSpotLedgerCheckpointMagic[] = "HYLCHK01";

struct DurableSpotLedgerConfig {
    std::string audit_log_path;
    StoreEnvironment environment{static_cast<StoreEnvironment>(0)};
    std::uint64_t account_uid{0};
    std::uint64_t store_uuid_lo{0};
    std::uint64_t store_uuid_hi{0};
    std::uint32_t key_id{0};
};

enum class DurableLedgerStatus : std::uint8_t { Ready, Degraded, Corrupt, CapacityExceeded };
enum class LedgerAppendResult : std::uint8_t {
    Applied,
    AlreadyApplied,
    Rejected,
    WriteUnconfirmed,
    CrashInjected,
    CapacityExceeded,
    Corrupt,
};
enum class LedgerCrashPoint : std::uint8_t {
    None,
    BeforeWalAppend,
    AfterWalAppendBeforeTip,
    AfterWalTipBeforeProjection,
    AfterProjectionBeforeCheckpoint,
    AfterCheckpoint,
};

class DurableSpotLedgerStore {
public:
    explicit DurableSpotLedgerStore(DurableSpotLedgerConfig config, KeyRing& keys)
        : config_(std::move(config)), keys_(keys),
          wal_(config_.audit_log_path + ".ledger.wal", config_.audit_log_path + ".ledger.lock",
               config_.audit_log_path + ".ledger.tip"),
          checkpoint_(config_.audit_log_path + ".ledger.projection", config_.audit_log_path + ".ledger.projection.lock",
                      config_.audit_log_path + ".ledger.checkpoint") {}

    DurableSpotLedgerStore(const DurableSpotLedgerStore&) = delete;
    DurableSpotLedgerStore& operator=(const DurableSpotLedgerStore&) = delete;

    [[nodiscard]] DurableLedgerStatus status() const noexcept { return status_; }
    [[nodiscard]] const SpotLedgerProjection& projection() const noexcept { return projection_; }
    [[nodiscard]] std::uint64_t wal_sequence() const noexcept { return wal_sequence_; }
    [[nodiscard]] std::uint64_t recovered_torn_bytes() const noexcept { return recovered_torn_bytes_; }

    static std::string wal_path(const std::string& audit_path) { return audit_path + ".ledger.wal"; }
    static std::string wal_tip_path(const std::string& audit_path) { return audit_path + ".ledger.tip"; }
    static std::string checkpoint_path(const std::string& audit_path) { return audit_path + ".ledger.checkpoint"; }

    [[nodiscard]] bool recover() noexcept {
        if (!valid_config()) return fail_recovery(DurableLedgerStatus::Corrupt);
        const bool wal_existed = exists(wal_path(config_.audit_log_path));
        if (!wal_.acquire_lock() || !wal_.open_log()) return fail_recovery(DurableLedgerStatus::Corrupt);
        const bool wal_tip_existed = exists(wal_tip_path(config_.audit_log_path));
        const bool checkpoint_existed = exists(checkpoint_path(config_.audit_log_path));
        if (exists(wal_tip_path(config_.audit_log_path) + ".tmp") ||
            exists(checkpoint_path(config_.audit_log_path) + ".tmp")) {
            return fail_recovery(DurableLedgerStatus::Corrupt);
        }
        if (!wal_existed && !wal_tip_existed && !checkpoint_existed) {
            projection_ = SpotLedgerProjection{};
            wal_sequence_ = 0;
            projected_sequence_ = 0;
            wal_mac_ = {};
            projected_mac_ = {};
            status_ = DurableLedgerStatus::Ready;
            return write_wal_tip(0, {}) && write_checkpoint();
        }
        if (!wal_existed || !checkpoint_existed) return fail_recovery(DurableLedgerStatus::Corrupt);

        std::vector<std::byte> log;
        if (wal_.log_size() > kSpotLedgerFrameSize * kLedgerMaxEvents || !wal_.read_whole_log(log)) {
            return fail_recovery(DurableLedgerStatus::CapacityExceeded);
        }
        std::vector<std::byte> wal_tip_raw, checkpoint_raw;
        if ((wal_tip_existed && !wal_.read_tip_anchor(wal_tip_raw)) || !checkpoint_.read_tip_anchor(checkpoint_raw)) {
            return fail_recovery(DurableLedgerStatus::Corrupt);
        }
        Tip wal_tip{}, checkpoint{};
        if ((wal_tip_existed && !decode_tip(wal_tip_raw, kSpotLedgerWalTipMagic, wal_tip)) ||
            !decode_tip(checkpoint_raw, kSpotLedgerCheckpointMagic, checkpoint)) {
            return fail_recovery(DurableLedgerStatus::Corrupt);
        }

        const std::size_t complete_frames = log.size() / kSpotLedgerFrameSize;
        const std::size_t trailing = log.size() % kSpotLedgerFrameSize;
        const bool missing_first_tip = !wal_tip_existed && complete_frames == 1 && trailing == 0;
        const bool bad_tip_sequence = !missing_first_tip && (complete_frames == 0
            ? wal_tip.sequence != 0
            : (wal_tip.sequence > complete_frames ||
               (wal_tip.sequence != complete_frames && wal_tip.sequence + 1 != complete_frames)));
        if ((!wal_tip_existed && !missing_first_tip) || trailing >= kSpotLedgerFrameSize ||
            complete_frames > kLedgerMaxEvents || bad_tip_sequence) {
            return fail_recovery(DurableLedgerStatus::Corrupt);
        }

        std::vector<CanonicalSpotExecution> events;
        std::vector<std::array<std::byte, kMacLen>> macs;
        if (!reserve_events(events, macs, complete_frames)) return fail_recovery(DurableLedgerStatus::CapacityExceeded);
        std::array<std::byte, kMacLen> previous_mac{};
        for (std::size_t i = 0; i < complete_frames; ++i) {
            CanonicalSpotExecution event{};
            std::array<std::byte, kMacLen> mac{};
            const auto* frame = log.data() + i * kSpotLedgerFrameSize;
            if (!decode_frame(frame, static_cast<std::uint64_t>(i + 1), previous_mac, event, mac)) {
                return fail_recovery(DurableLedgerStatus::Corrupt);
            }
            events.push_back(event);
            macs.push_back(mac);
            previous_mac = mac;
        }
        const bool wal_tip_mac_bad = missing_first_tip
            ? false
            : (wal_tip.sequence == 0 ? wal_tip.frame_mac != std::array<std::byte, kMacLen>{}
                                     : wal_tip.frame_mac != macs[wal_tip.sequence - 1]);
        if (wal_tip_mac_bad) {
            return fail_recovery(DurableLedgerStatus::Corrupt);
        }
        if (trailing != 0) {
            if (!wal_.truncate_log(complete_frames * kSpotLedgerFrameSize)) return fail_recovery(DurableLedgerStatus::Corrupt);
            recovered_torn_bytes_ = trailing;
        }
        if (checkpoint.sequence > events.size() ||
            (checkpoint.sequence == 0 && checkpoint.frame_mac != std::array<std::byte, kMacLen>{}) ||
            (checkpoint.sequence != 0 && checkpoint.frame_mac != macs[checkpoint.sequence - 1])) {
            return fail_recovery(DurableLedgerStatus::Corrupt);
        }

        projection_ = SpotLedgerProjection{};
        if (checkpoint.sequence == 0 && projection_.state_hash() != checkpoint.state_hash) {
            return fail_recovery(DurableLedgerStatus::Corrupt);
        }
        for (std::size_t i = 0; i < events.size(); ++i) {
            if (projection_.apply(events[i]) != LedgerApplyResult::Applied) return fail_recovery(DurableLedgerStatus::Corrupt);
            if (i + 1 == checkpoint.sequence && projection_.state_hash() != checkpoint.state_hash) {
                return fail_recovery(DurableLedgerStatus::Corrupt);
            }
        }

        wal_sequence_ = events.size();
        projected_sequence_ = wal_sequence_;
        wal_mac_ = macs.empty() ? std::array<std::byte, kMacLen>{} : macs.back();
        projected_mac_ = wal_mac_;
        status_ = DurableLedgerStatus::Ready;
        // A complete frame whose tip is one behind (or a first frame whose tip never landed) is the
        // documented late-fsync window: re-anchor the WAL tip before any further append builds on it.
        if ((missing_first_tip || wal_tip.sequence != wal_sequence_) && !write_wal_tip(wal_sequence_, wal_mac_)) {
            return fail_recovery(DurableLedgerStatus::Corrupt);
        }
        return checkpoint.sequence == wal_sequence_ || write_checkpoint();
    }

    [[nodiscard]] LedgerAppendResult append_execution(const CanonicalSpotExecution& event) noexcept {
        if (status_ == DurableLedgerStatus::Corrupt) return LedgerAppendResult::Corrupt;
        if (status_ == DurableLedgerStatus::CapacityExceeded) return LedgerAppendResult::CapacityExceeded;
        if (status_ != DurableLedgerStatus::Ready) return LedgerAppendResult::WriteUnconfirmed;
        const auto verdict = projection_.check(event);
        if (verdict == LedgerApplyResult::AlreadyApplied) return LedgerAppendResult::AlreadyApplied;
        if (verdict != LedgerApplyResult::Applied) return LedgerAppendResult::Rejected;
        if (wal_sequence_ >= kLedgerMaxEvents) {
            status_ = DurableLedgerStatus::CapacityExceeded;
            return LedgerAppendResult::CapacityExceeded;
        }
        if (take_crash(LedgerCrashPoint::BeforeWalAppend)) return crash();

        const auto sequence = wal_sequence_ + 1;
        std::array<std::byte, kSpotLedgerFrameSize> frame{};
        if (!encode_frame(sequence, event, frame)) return LedgerAppendResult::Rejected;
        if (!wal_.append_and_fsync(frame)) {
            status_ = DurableLedgerStatus::Degraded;
            return LedgerAppendResult::WriteUnconfirmed;
        }
        if (take_crash(LedgerCrashPoint::AfterWalAppendBeforeTip)) return crash();
        if (!write_wal_tip(sequence, wal_mac(frame))) {
            status_ = DurableLedgerStatus::Degraded;
            return LedgerAppendResult::WriteUnconfirmed;
        }
        wal_sequence_ = sequence;
        wal_mac_ = wal_mac(frame);
        if (take_crash(LedgerCrashPoint::AfterWalTipBeforeProjection)) return crash();

        if (projection_.apply(event) != LedgerApplyResult::Applied) return fail(LedgerAppendResult::Corrupt);
        projected_sequence_ = wal_sequence_;
        projected_mac_ = wal_mac_;
        if (take_crash(LedgerCrashPoint::AfterProjectionBeforeCheckpoint)) return crash();
        if (!write_checkpoint()) {
            status_ = DurableLedgerStatus::Degraded;
            return LedgerAppendResult::WriteUnconfirmed;
        }
        if (take_crash(LedgerCrashPoint::AfterCheckpoint)) return crash();
        return LedgerAppendResult::Applied;
    }

    // Retries only the checkpoint after a repaired write path. It never applies another fill.
    [[nodiscard]] bool retry_checkpoint() noexcept {
        if (status_ != DurableLedgerStatus::Degraded) return status_ == DurableLedgerStatus::Ready;
        return write_checkpoint();
    }

private:
    struct Tip {
        std::uint64_t sequence{0};
        std::uint64_t state_hash{0};
        std::array<std::byte, kMacLen> frame_mac{};
    };

    [[nodiscard]] bool valid_config() const noexcept {
        return is_valid_store_environment(config_.environment) && config_.account_uid != 0 &&
               (config_.store_uuid_lo != 0 || config_.store_uuid_hi != 0) && config_.key_id != 0;
    }

    static bool exists(const std::string& path) noexcept {
        std::error_code ec;
        const bool result = std::filesystem::exists(path, ec);
        return !ec && result;
    }

    static bool reserve_events(std::vector<CanonicalSpotExecution>& events,
                               std::vector<std::array<std::byte, kMacLen>>& macs,
                               std::size_t count) noexcept {
        try {
            events.reserve(count);
            macs.reserve(count);
            return true;
        } catch (...) {
            return false;
        }
    }

    [[nodiscard]] std::array<std::byte, kMacLen> mac_for(std::span<const std::byte> content) const noexcept {
        std::array<std::byte, kKeyBlockSize> key_block{};
        ScopedSecureWipe wipe(key_block);
        if (!keys_.active_key(config_.key_id, key_block)) return {};
        const auto digest = crypto::hmac_sha256(std::span<const std::byte>(key_block.data(), key_block.size()), content);
        std::array<std::byte, kMacLen> out{};
        std::memcpy(out.data(), digest.bytes.data(), out.size());
        return out;
    }

    static void write_magic(std::byte*& p, std::string_view magic) noexcept {
        std::memcpy(p, magic.data(), magic.size());
        p += magic.size();
    }

    [[nodiscard]] bool encode_frame(std::uint64_t sequence, const CanonicalSpotExecution& event,
                                    std::array<std::byte, kSpotLedgerFrameSize>& frame) const noexcept {
        auto* p = frame.data();
        write_magic(p, kSpotLedgerFrameMagic);
        detail::write_u8(p, 1);
        detail::write_u8(p, 1);  // CanonicalSpotExecution
        detail::write_u8(p, 0);
        detail::write_u8(p, 0);
        detail::write_u64_le(p, sequence);
        detail::write_i64_le(p, event.event_time_ms);
        detail::write_i64_le(p, event.trade_id);
        detail::write_i64_le(p, event.exchange_order_id);
        detail::write_u32_le(p, event.symbol_id);
        detail::write_u8(p, static_cast<std::uint8_t>(event.side));
        detail::write_u8(p, event.price_scale);
        detail::write_u8(p, event.qty_scale);
        detail::write_u8(p, event.quote_scale);
        detail::write_u8(p, event.commission_scale);
        detail::write_u8(p, 0);
        detail::write_u8(p, 0);
        detail::write_u8(p, 0);
        detail::write_i64_le(p, event.last_price_ticks);
        detail::write_i64_le(p, event.last_fill_qty_ticks);
        detail::write_i64_le(p, event.cumulative_filled_qty_ticks);
        detail::write_i64_le(p, event.last_quote_qty_ticks);
        detail::write_i64_le(p, event.cumulative_quote_qty_ticks);
        detail::write_i64_le(p, event.commission_ticks);
        detail::write_bytes(p, event.client_order_id.id, sizeof(event.client_order_id.id));
        detail::write_bytes(p, event.symbol, sizeof(event.symbol));
        detail::write_bytes(p, event.commission_asset, sizeof(event.commission_asset));
        detail::write_bytes(p, event.base_asset, sizeof(event.base_asset));
        detail::write_bytes(p, event.quote_asset, sizeof(event.quote_asset));
        detail::write_bytes(p, wal_mac_.data(), wal_mac_.size());
        detail::write_u32_le(p, config_.key_id);
        *p = std::byte{0};  // reserved byte before the MAC
        ++p;
        const auto mac = mac_for(std::span<const std::byte>(frame.data(), kSpotLedgerMacContentSize));
        detail::write_bytes(p, mac.data(), mac.size());
        return p == frame.data() + frame.size();
    }

    [[nodiscard]] bool decode_frame(const std::byte* frame, std::uint64_t expected_sequence,
                                    const std::array<std::byte, kMacLen>& previous_mac,
                                    CanonicalSpotExecution& event,
                                    std::array<std::byte, kMacLen>& expected_mac) const noexcept {
        const auto* p = frame;
        if (std::memcmp(p, kSpotLedgerFrameMagic, sizeof(kSpotLedgerFrameMagic) - 1) != 0) return false;
        p += sizeof(kSpotLedgerFrameMagic) - 1;
        if (detail::read_u8(p) != 1 || detail::read_u8(p) != 1 || detail::read_u8(p) != 0 || detail::read_u8(p) != 0) return false;
        if (detail::read_u64_le(p) != expected_sequence) return false;
        event.event_time_ms = detail::read_i64_le(p);
        event.trade_id = detail::read_i64_le(p);
        event.exchange_order_id = detail::read_i64_le(p);
        event.symbol_id = detail::read_u32_le(p);
        event.side = static_cast<OrderSide>(detail::read_u8(p));
        event.price_scale = detail::read_u8(p);
        event.qty_scale = detail::read_u8(p);
        event.quote_scale = detail::read_u8(p);
        event.commission_scale = detail::read_u8(p);
        (void)detail::read_u8(p);
        (void)detail::read_u8(p);
        (void)detail::read_u8(p);
        event.last_price_ticks = detail::read_i64_le(p);
        event.last_fill_qty_ticks = detail::read_i64_le(p);
        event.cumulative_filled_qty_ticks = detail::read_i64_le(p);
        event.last_quote_qty_ticks = detail::read_i64_le(p);
        event.cumulative_quote_qty_ticks = detail::read_i64_le(p);
        event.commission_ticks = detail::read_i64_le(p);
        detail::read_bytes(p, event.client_order_id.id, sizeof(event.client_order_id.id));
        detail::read_bytes(p, event.symbol, sizeof(event.symbol));
        detail::read_bytes(p, event.commission_asset, sizeof(event.commission_asset));
        detail::read_bytes(p, event.base_asset, sizeof(event.base_asset));
        detail::read_bytes(p, event.quote_asset, sizeof(event.quote_asset));
        std::array<std::byte, kMacLen> stored_previous{};
        detail::read_bytes(p, stored_previous.data(), stored_previous.size());
        if (stored_previous != previous_mac || detail::read_u32_le(p) != config_.key_id || detail::read_u8(p) != 0 ||
            !valid_canonical_execution(event)) return false;
        expected_mac = mac_for(std::span<const std::byte>(frame, kSpotLedgerMacContentSize));
        std::array<std::byte, kMacLen> stored_mac{};
        detail::read_bytes(p, stored_mac.data(), stored_mac.size());
        return crypto::constant_time_equal(expected_mac, stored_mac);
    }

    static std::array<std::byte, kMacLen> wal_mac(const std::array<std::byte, kSpotLedgerFrameSize>& frame) noexcept {
        std::array<std::byte, kMacLen> mac{};
        std::memcpy(mac.data(), frame.data() + kSpotLedgerMacOffset, kMacLen);
        return mac;
    }

    [[nodiscard]] bool write_wal_tip(std::uint64_t sequence, const std::array<std::byte, kMacLen>& frame_mac) noexcept {
        return write_tip(wal_, kSpotLedgerWalTipMagic, sequence, 0, frame_mac);
    }

    [[nodiscard]] bool write_checkpoint() noexcept {
        if (status_ == DurableLedgerStatus::Corrupt || status_ == DurableLedgerStatus::CapacityExceeded) return false;
        const bool ok = write_tip(checkpoint_, kSpotLedgerCheckpointMagic, projected_sequence_, projection_.state_hash(), projected_mac_);
        status_ = ok ? DurableLedgerStatus::Ready : DurableLedgerStatus::Degraded;
        return ok;
    }

    [[nodiscard]] bool write_tip(DurableLogStore& store, std::string_view magic, std::uint64_t sequence,
                                 std::uint64_t state_hash, const std::array<std::byte, kMacLen>& frame_mac) const noexcept {
        std::array<std::byte, kSpotLedgerTipSize> tip{};
        auto* p = tip.data();
        write_magic(p, magic);
        detail::write_u8(p, 1);
        detail::write_u64_le(p, sequence);
        detail::write_u64_le(p, state_hash);
        detail::write_bytes(p, frame_mac.data(), frame_mac.size());
        detail::write_u32_le(p, config_.key_id);
        const auto mac = mac_for(std::span<const std::byte>(tip.data(), tip.size() - kMacLen));
        detail::write_bytes(p, mac.data(), mac.size());
        return p == tip.data() + tip.size() && store.write_tip_anchor(tip);
    }

    [[nodiscard]] bool decode_tip(std::span<const std::byte> raw, std::string_view magic, Tip& out) const noexcept {
        if (raw.size() != kSpotLedgerTipSize) return false;
        const auto* p = raw.data();
        if (std::memcmp(p, magic.data(), magic.size()) != 0) return false;
        p += magic.size();
        if (detail::read_u8(p) != 1) return false;
        out.sequence = detail::read_u64_le(p);
        out.state_hash = detail::read_u64_le(p);
        detail::read_bytes(p, out.frame_mac.data(), out.frame_mac.size());
        if (detail::read_u32_le(p) != config_.key_id) return false;
        const auto expected = mac_for(std::span<const std::byte>(raw.data(), raw.size() - kMacLen));
        std::array<std::byte, kMacLen> stored{};
        detail::read_bytes(p, stored.data(), stored.size());
        return crypto::constant_time_equal(expected, stored);
    }

    [[nodiscard]] bool take_crash(LedgerCrashPoint point) noexcept {
        auto expected = test_crash_point_.load(std::memory_order_relaxed);
        return expected == point && test_crash_point_.compare_exchange_strong(expected, LedgerCrashPoint::None,
                                                                                std::memory_order_relaxed);
    }

    [[nodiscard]] LedgerAppendResult crash() noexcept {
        status_ = DurableLedgerStatus::Degraded;
        return LedgerAppendResult::CrashInjected;
    }

    [[nodiscard]] bool fail_recovery(DurableLedgerStatus next) noexcept {
        status_ = next;
        return false;
    }

    [[nodiscard]] LedgerAppendResult fail(LedgerAppendResult next) noexcept {
        status_ = next == LedgerAppendResult::CapacityExceeded ? DurableLedgerStatus::CapacityExceeded
                                                               : DurableLedgerStatus::Corrupt;
        return next;
    }

    DurableSpotLedgerConfig config_;
    KeyRing& keys_;
    DurableLogStore wal_;
    DurableLogStore checkpoint_;
    SpotLedgerProjection projection_{};
    std::uint64_t wal_sequence_{0};
    std::uint64_t projected_sequence_{0};
    std::array<std::byte, kMacLen> wal_mac_{};
    std::array<std::byte, kMacLen> projected_mac_{};
    DurableLedgerStatus status_{DurableLedgerStatus::Corrupt};
    std::size_t recovered_torn_bytes_{0};

    friend class DurableSpotLedgerTestHooks;
    static inline std::atomic<LedgerCrashPoint> test_crash_point_{LedgerCrashPoint::None};
};

}  // namespace hy
