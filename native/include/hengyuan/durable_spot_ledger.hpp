// SPDX-License-Identifier: proprietary
// durable_spot_ledger.hpp -- crash-safe WAL for LEDGER-01's SpotLedgerProjection.
//
// The order-audit frame format is untouched. This independent store binds a 256-byte execution
// WAL and its projection checkpoint to the same environment/account/store UUID/key ring. Every
// frame is HMACed and linked to its predecessor. A checkpoint is accepted only when replaying up
// to its sequence reproduces its state hash. A complete frame whose tip is one behind is the
// documented late-fsync window; a torn tail is discarded before any projection.

#pragma once

#include <hengyuan/durable_anchor_file.hpp>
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
#include <memory>
#include <new>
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
inline constexpr char kSpotLedgerOpeningMagic[] = "HYLOPN01";
inline constexpr std::size_t kSpotLedgerOpeningSlotSize = kLedgerAssetNameLen + sizeof(std::int64_t);
// magic, version, environment, can_trade, asset count, account, store uuid (2), time, slots, key id, MAC
inline constexpr std::size_t kSpotLedgerOpeningSize = 8 + 1 + 1 + 1 + 1 + 8 + 8 + 8 + 8 +
                                                      kMaxAssets * kSpotLedgerOpeningSlotSize + 4 + kMacLen;

// An epoch seed is the carry-forward record that starts epoch N+1 (see rotate_epoch). Its MAC is also the genesis of the new epoch's frame chain,
// so a WAL cannot be moved from one epoch to another.
inline constexpr char kSpotLedgerSeedMagic[] = "HYLSED01";
inline constexpr std::uint64_t kLedgerMaxEpochs = 1024;  // ~3000 events per epoch at the rotation threshold: ~3 million events, then a fresh store directory
inline constexpr std::size_t kSpotLedgerSeedAssetSlot = kLedgerAssetNameLen + sizeof(std::int64_t);
inline constexpr std::size_t kSpotLedgerSeedOrderSlot = 8 + 4 + sizeof(ClientOrderId::id) + 8 + 8;
inline constexpr std::size_t kSpotLedgerSeedFenceSlot = 8 + 8;  // all kLedgerMaxFences slots are written, used or not: the file has a fixed size
// magic, version (2: fence slots carry the retirement time), environment, order count, reserved, fence count (2), reserved (2), account, store uuid (2),
// epoch, previous sequence, previous state hash, previous WAL MAC, asset slots, order slots, fence slots (order id, retired-at ms), key id, MAC
inline constexpr std::size_t kSpotLedgerSeedSize = 8 + 1 + 1 + 1 + 1 + 2 + 2 + 8 + 8 + 8 + 8 + 8 + 8 + kMacLen +
                                                   kLedgerMaxAssets * kSpotLedgerSeedAssetSlot +
                                                   kLedgerMaxOrders * kSpotLedgerSeedOrderSlot +
                                                   kLedgerMaxFences * kSpotLedgerSeedFenceSlot + 4 + kMacLen;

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
enum class OpeningRecordResult : std::uint8_t {
    Recorded,
    AlreadyRecorded,  // an opening snapshot exists; it is never replaced
    LedgerNotEmpty,   // a fill is already posted: a baseline taken now would not be an opening one
    NotReady,
    InvalidSnapshot,
    WriteFailed,
};
enum class OpeningReadResult : std::uint8_t { Ok, Missing, Corrupt };
enum class RotationResult : std::uint8_t {
    Rotated,
    NotReady,       // the store cannot take appends, or its checkpoint is behind the WAL
    EmptyEpoch,     // nothing was posted in this epoch: there is nothing to close
    NoOpening,      // carried balances only mean something against a recorded opening snapshot
    EpochLimit,     // kLedgerMaxEpochs epochs already
    BadArguments,   // a non-positive now_ms or a negative retention
    FenceCapacity,  // the retired-order fences would not fit: the epoch is not rotated, never truncated
    WriteFailed,    // the seed or the new epoch's files could not be written; recover() decides where the store stands
    CrashInjected,
};
enum class LedgerCrashPoint : std::uint8_t {
    None,
    BeforeWalAppend,
    AfterWalAppendBeforeTip,
    AfterWalTipBeforeProjection,
    AfterProjectionBeforeCheckpoint,
    AfterCheckpoint,
    BeforeSeedCommit,  // rotate_epoch: before the next epoch's seed is written
    AfterSeedCommit,   // rotate_epoch: seed written, the new epoch's files not yet created
};

class DurableSpotLedgerStore {
public:
    explicit DurableSpotLedgerStore(DurableSpotLedgerConfig config, KeyRing& keys)
        : config_(std::move(config)), keys_(keys),
          opening_(config_.audit_log_path + ".ledger.opening.log", config_.audit_log_path + ".ledger.opening.lock",
                   config_.audit_log_path + ".ledger.opening") {
        (void)select_epoch(0);
    }

    DurableSpotLedgerStore(const DurableSpotLedgerStore&) = delete;
    DurableSpotLedgerStore& operator=(const DurableSpotLedgerStore&) = delete;

    [[nodiscard]] DurableLedgerStatus status() const noexcept { return status_; }
    [[nodiscard]] const SpotLedgerProjection& projection() const noexcept { return projection_; }
    [[nodiscard]] std::uint64_t wal_sequence() const noexcept { return wal_sequence_; }
    [[nodiscard]] std::uint64_t recovered_torn_bytes() const noexcept { return recovered_torn_bytes_; }
    [[nodiscard]] std::uint64_t epoch() const noexcept { return epoch_; }

    // Epoch 0 keeps the original file names; epoch N >= 1 carries ".eN" after ".ledger". The opening snapshot belongs to the ledger as a whole
    // and exists once, under the original name.
    static std::string wal_path(const std::string& audit_path, std::uint64_t epoch = 0) {
        return audit_path + ".ledger" + epoch_tag(epoch) + ".wal";
    }
    static std::string wal_tip_path(const std::string& audit_path, std::uint64_t epoch = 0) {
        return audit_path + ".ledger" + epoch_tag(epoch) + ".tip";
    }
    static std::string checkpoint_path(const std::string& audit_path, std::uint64_t epoch = 0) {
        return audit_path + ".ledger" + epoch_tag(epoch) + ".checkpoint";
    }
    static std::string opening_path(const std::string& audit_path) { return audit_path + ".ledger.opening"; }
    static std::string seed_path(const std::string& audit_path, std::uint64_t epoch) {
        return audit_path + ".ledger.e" + std::to_string(epoch) + ".seed";
    }

    [[nodiscard]] bool recover() noexcept {
        if (!valid_config()) return fail_recovery(DurableLedgerStatus::Corrupt);
        // The current epoch is the highest one whose seed is on disk; epoch 0 has none (it starts from nothing). Seeds are contiguous from 1: a
        // gap, or one beyond the limit, is not something to guess about.
        std::uint64_t epoch = 0;
        while (epoch < kLedgerMaxEpochs && exists(seed_path(config_.audit_log_path, epoch + 1))) ++epoch;
        if (exists(seed_path(config_.audit_log_path, epoch + 1)) || exists(seed_path(config_.audit_log_path, epoch + 2))) {
            return fail_recovery(DurableLedgerStatus::Corrupt);
        }
        // A seed write that never completed leaves a temporary of the NEXT epoch. It was never committed and holds nothing the ledger does not
        // already hold, so it is removed; one that cannot be removed fails closed.
        const std::string stale_seed = seed_path(config_.audit_log_path, epoch + 1) + ".tmp";
        if (exists(stale_seed)) {
            std::error_code ec;
            std::filesystem::remove(stale_seed, ec);
            if (ec || exists(stale_seed)) return fail_recovery(DurableLedgerStatus::Corrupt);
        }
        SeedRecord seed{};
        if (epoch > 0 && (read_seed(epoch, seed) != OpeningReadResult::Ok || !links_to_previous_epoch(epoch, seed))) {
            return fail_recovery(DurableLedgerStatus::Corrupt);
        }
        genesis_mac_ = epoch > 0 ? seed.mac : std::array<std::byte, kMacLen>{};
        if (!select_epoch(epoch)) return fail_recovery(DurableLedgerStatus::Corrupt);
        const bool base_wal_existed = exists(wal_path(config_.audit_log_path));
        const bool wal_existed = exists(wal_path(config_.audit_log_path, epoch_));
        if (!wal_->acquire_lock() || !wal_->open_log()) return fail_recovery(DurableLedgerStatus::Corrupt);
        const bool wal_tip_existed = exists(wal_tip_path(config_.audit_log_path, epoch_));
        const bool checkpoint_existed = exists(checkpoint_path(config_.audit_log_path, epoch_));
        if (exists(wal_tip_path(config_.audit_log_path, epoch_) + ".tmp") ||
            exists(checkpoint_path(config_.audit_log_path, epoch_) + ".tmp")) {
            return fail_recovery(DurableLedgerStatus::Corrupt);
        }
        // The opening snapshot is evidence of where the ledger started. A leftover temporary (a write that
        // never completed), an opening file without a ledger (the WAL was removed), or one that does not
        // verify all fail closed; none is ever overwritten.
        if (exists(opening_path(config_.audit_log_path) + ".tmp")) return fail_recovery(DurableLedgerStatus::Corrupt);
        if (exists(opening_path(config_.audit_log_path))) {
            OpeningRecord ignored{};
            if (!base_wal_existed || read_opening(ignored) != OpeningReadResult::Ok) {
                return fail_recovery(DurableLedgerStatus::Corrupt);
            }
        }
        if (!wal_existed && !wal_tip_existed && !checkpoint_existed) {
            if (!reset_projection(seed)) return fail_recovery(DurableLedgerStatus::Corrupt);
            wal_sequence_ = 0;
            projected_sequence_ = 0;
            wal_mac_ = genesis_mac_;
            projected_mac_ = genesis_mac_;
            status_ = DurableLedgerStatus::Ready;
            return write_wal_tip(0, genesis_mac_) && write_checkpoint();
        }
        if (!wal_existed || !checkpoint_existed) return fail_recovery(DurableLedgerStatus::Corrupt);

        std::vector<std::byte> log;
        if (wal_->log_size() > kSpotLedgerFrameSize * kLedgerMaxEvents || !wal_->read_whole_log(log)) {
            return fail_recovery(DurableLedgerStatus::CapacityExceeded);
        }
        Tip wal_tip{}, checkpoint{};
        if ((wal_tip_existed && !load_anchor(wal_tip_, kSpotLedgerWalTipMagic, wal_tip)) ||
            !load_anchor(checkpoint_anchor_, kSpotLedgerCheckpointMagic, checkpoint)) {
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
        std::array<std::byte, kMacLen> previous_mac = genesis_mac_;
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
            : (wal_tip.sequence == 0 ? wal_tip.frame_mac != genesis_mac_
                                     : wal_tip.frame_mac != macs[wal_tip.sequence - 1]);
        if (wal_tip_mac_bad) {
            return fail_recovery(DurableLedgerStatus::Corrupt);
        }
        if (trailing != 0) {
            if (!wal_->truncate_log(complete_frames * kSpotLedgerFrameSize)) return fail_recovery(DurableLedgerStatus::Corrupt);
            recovered_torn_bytes_ = trailing;
        }
        if (checkpoint.sequence > events.size() ||
            (checkpoint.sequence == 0 && checkpoint.frame_mac != genesis_mac_) ||
            (checkpoint.sequence != 0 && checkpoint.frame_mac != macs[checkpoint.sequence - 1])) {
            return fail_recovery(DurableLedgerStatus::Corrupt);
        }

        if (!reset_projection(seed)) return fail_recovery(DurableLedgerStatus::Corrupt);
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
        wal_mac_ = macs.empty() ? genesis_mac_ : macs.back();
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
        if (!wal_->append_and_fsync(frame)) {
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

    // Closes the current epoch and starts the next one from the ledger's own state: the balances posted so far, the progress of the orders in
    // `live_order_ids` (the exchange order ids that may still receive fills), and a fence for every other order. The exchange's account
    // snapshot is never consulted, so the one-way chain (execution -> WAL -> projection) is intact across the boundary. Nothing is deleted:
    // the closed epoch's files stay as they are. The commit point is the atomic write of the next epoch's seed; before it the store is still
    // in the old epoch, after it recover() finds the new one, and a store this call leaves unusable (status Degraded) is repaired by recover().
    // `now_ms` is the caller's clock (never read here, so a rotation is reproducible); it stamps the orders retired now, and fences older than
    // `retention_ms` (default 7 days) are not carried into the new epoch.
    [[nodiscard]] RotationResult rotate_epoch(std::span<const std::int64_t> live_order_ids, std::int64_t now_ms,
                                              std::int64_t retention_ms = kLedgerDefaultFenceRetentionMs) noexcept {
        if (now_ms <= 0 || retention_ms < 0) return RotationResult::BadArguments;
        if (status_ != DurableLedgerStatus::Ready || projected_sequence_ != wal_sequence_) return RotationResult::NotReady;
        if (wal_sequence_ == 0) return RotationResult::EmptyEpoch;
        OpeningRecord opening{};
        if (read_opening(opening) != OpeningReadResult::Ok) return RotationResult::NoOpening;
        if (epoch_ >= kLedgerMaxEpochs) return RotationResult::EpochLimit;

        SeedRecord seed{};
        seed.epoch = epoch_ + 1;
        seed.prev_sequence = wal_sequence_;
        seed.prev_state_hash = projection_.state_hash();
        seed.prev_wal_mac = wal_mac_;
        if (!projection_.export_seed(live_order_ids, now_ms, retention_ms, seed.projection)) return RotationResult::FenceCapacity;
        const std::unique_ptr<std::array<std::byte, kSpotLedgerSeedSize>> bytes(new (std::nothrow) std::array<std::byte, kSpotLedgerSeedSize>{});
        if (!bytes || !encode_seed(seed, *bytes)) return RotationResult::WriteFailed;
        std::memcpy(seed.mac.data(), bytes->data() + kSpotLedgerSeedSize - kMacLen, kMacLen);

        if (take_crash(LedgerCrashPoint::BeforeSeedCommit)) return rotation_crash();
        {
            auto seed_store = make_seed_store(seed.epoch);
            if (!seed_store.write_tip_anchor(*bytes)) return RotationResult::WriteFailed;
        }
        if (take_crash(LedgerCrashPoint::AfterSeedCommit)) return rotation_crash();

        // The seed is committed. From here a failure leaves the store Degraded and recover() completes the switch from the seed.
        status_ = DurableLedgerStatus::Degraded;
        const auto previous_epoch = epoch_;
        if (!select_epoch(seed.epoch)) return RotationResult::WriteFailed;
        if (!wal_->acquire_lock() || !wal_->open_log()) {
            (void)select_epoch(previous_epoch);
            return RotationResult::WriteFailed;
        }
        genesis_mac_ = seed.mac;
        if (!reset_projection(seed)) return RotationResult::WriteFailed;
        wal_sequence_ = 0;
        projected_sequence_ = 0;
        wal_mac_ = genesis_mac_;
        projected_mac_ = genesis_mac_;
        if (!write_wal_tip(0, genesis_mac_) || !write_checkpoint()) return RotationResult::WriteFailed;
        return RotationResult::Rotated;
    }

    // Records the authoritative account snapshot taken while the ledger is still empty. It is written at
    // most once, atomically, and never replaced; the reconciler compares later balances against it.
    [[nodiscard]] OpeningRecordResult record_opening_snapshot(const AccountSnapshot& snapshot) noexcept {
        if (status_ != DurableLedgerStatus::Ready) return OpeningRecordResult::NotReady;
        if (wal_sequence_ != 0) return OpeningRecordResult::LedgerNotEmpty;
        if (exists(opening_path(config_.audit_log_path))) return OpeningRecordResult::AlreadyRecorded;
        std::array<std::byte, kSpotLedgerOpeningSize> bytes{};
        if (!encode_opening(snapshot, bytes)) return OpeningRecordResult::InvalidSnapshot;
        return opening_.write_tip_anchor(bytes) ? OpeningRecordResult::Recorded : OpeningRecordResult::WriteFailed;
    }

    // Reads the recorded opening snapshot back. `out` is assigned only on Ok.
    [[nodiscard]] OpeningReadResult opening_snapshot(AccountSnapshot& out) noexcept {
        OpeningRecord record{};
        const auto result = read_opening(record);
        if (result != OpeningReadResult::Ok) return result;
        AccountSnapshotBuilder builder;
        builder.set_can_trade(record.can_trade);
        for (std::size_t i = 0; i < record.count; ++i) {
            if (builder.add_asset(std::string_view(record.names[i].data()), record.totals[i]) !=
                AccountSnapshotError::None) {
                return OpeningReadResult::Corrupt;
            }
        }
        AccountSnapshot built{};
        if (builder.build(record.timestamp_ms, built) != AccountSnapshotError::None) return OpeningReadResult::Corrupt;
        out = built;
        return OpeningReadResult::Ok;
    }

private:
    struct SeedRecord {
        std::uint64_t epoch{0};
        std::uint64_t prev_sequence{0};
        std::uint64_t prev_state_hash{0};
        std::array<std::byte, kMacLen> prev_wal_mac{};
        SpotLedgerProjection::ProjectionSeed projection{};
        std::array<std::byte, kMacLen> mac{};  // the seed's own MAC: the genesis of the epoch's frame chain
    };

    static std::string epoch_tag(std::uint64_t epoch) { return epoch == 0 ? std::string{} : ".e" + std::to_string(epoch); }

    [[nodiscard]] DurableLogStore make_seed_store(std::uint64_t epoch) const {
        return DurableLogStore(seed_path(config_.audit_log_path, epoch) + ".log", seed_path(config_.audit_log_path, epoch) + ".lock",
                               seed_path(config_.audit_log_path, epoch));
    }

    // Points wal_ and checkpoint_ at an epoch's files. Opens nothing; an epoch already selected keeps its objects (and the locks they hold).
    [[nodiscard]] bool select_epoch(std::uint64_t epoch) noexcept {
        if (wal_ && checkpoint_ && wal_tip_ && checkpoint_anchor_ && epoch_ == epoch) return true;
        try {
            const auto tag = ".ledger" + epoch_tag(epoch);
            auto wal = std::make_unique<DurableLogStore>(config_.audit_log_path + tag + ".wal", config_.audit_log_path + tag + ".lock",
                                                          config_.audit_log_path + tag + ".tip");
            auto checkpoint = std::make_unique<DurableLogStore>(config_.audit_log_path + tag + ".projection",
                                                                 config_.audit_log_path + tag + ".projection.lock",
                                                                 config_.audit_log_path + tag + ".checkpoint");
            auto wal_tip = std::make_unique<Anchor>(wal_tip_path(config_.audit_log_path, epoch));
            auto checkpoint_anchor = std::make_unique<Anchor>(checkpoint_path(config_.audit_log_path, epoch));
            wal_ = std::move(wal);
            checkpoint_ = std::move(checkpoint);
            wal_tip_ = std::move(wal_tip);
            checkpoint_anchor_ = std::move(checkpoint_anchor);
            epoch_ = epoch;
            return true;
        } catch (...) {
            return false;
        }
    }

    // The projection an epoch starts from: empty for epoch 0, the seed's carried state afterwards.
    [[nodiscard]] bool reset_projection(const SeedRecord& seed) noexcept {
        projection_ = SpotLedgerProjection{};
        return epoch_ == 0 || projection_.load_seed(seed.projection);
    }

    [[nodiscard]] bool encode_seed(const SeedRecord& seed, std::array<std::byte, kSpotLedgerSeedSize>& out) const noexcept {
        const auto& proj = seed.projection;
        if (proj.order_count > kLedgerMaxOrders || proj.fence_count > kLedgerMaxFences) return false;
        auto* p = out.data();
        write_magic(p, kSpotLedgerSeedMagic);
        detail::write_u8(p, 2);
        detail::write_u8(p, static_cast<std::uint8_t>(config_.environment));
        detail::write_u8(p, static_cast<std::uint8_t>(proj.order_count));
        detail::write_u8(p, 0);
        detail::write_u8(p, static_cast<std::uint8_t>(proj.fence_count & 0xFFU));
        detail::write_u8(p, static_cast<std::uint8_t>(proj.fence_count >> 8U));
        detail::write_u8(p, 0);
        detail::write_u8(p, 0);
        detail::write_u64_le(p, config_.account_uid);
        detail::write_u64_le(p, config_.store_uuid_lo);
        detail::write_u64_le(p, config_.store_uuid_hi);
        detail::write_u64_le(p, seed.epoch);
        detail::write_u64_le(p, seed.prev_sequence);
        detail::write_u64_le(p, seed.prev_state_hash);
        detail::write_bytes(p, seed.prev_wal_mac.data(), seed.prev_wal_mac.size());
        for (const auto& a : proj.assets) {
            detail::write_bytes(p, a.asset, sizeof(a.asset));
            detail::write_i64_le(p, a.balance_ticks);
        }
        for (const auto& o : proj.orders) {
            detail::write_i64_le(p, o.exchange_order_id);
            detail::write_u32_le(p, o.symbol_id);
            detail::write_bytes(p, o.client_order_id.id, sizeof(o.client_order_id.id));
            detail::write_i64_le(p, o.cumulative_filled_qty_ticks);
            detail::write_i64_le(p, o.cumulative_quote_qty_ticks);
        }
        for (const auto& fence : proj.fences) {
            detail::write_i64_le(p, fence.exchange_order_id);
            detail::write_i64_le(p, fence.retired_at_ms);
        }
        detail::write_u32_le(p, config_.key_id);
        const auto mac = mac_for(std::span<const std::byte>(out.data(), out.size() - kMacLen));
        detail::write_bytes(p, mac.data(), mac.size());
        return p == out.data() + out.size();
    }

    [[nodiscard]] OpeningReadResult read_seed(std::uint64_t epoch, SeedRecord& record) const noexcept {
        if (!exists(seed_path(config_.audit_log_path, epoch))) return OpeningReadResult::Missing;
        std::vector<std::byte> raw;
        {
            auto store = make_seed_store(epoch);
            if (!store.read_tip_anchor(raw) || raw.size() != kSpotLedgerSeedSize) return OpeningReadResult::Corrupt;
        }
        const auto* p = raw.data();
        if (std::memcmp(p, kSpotLedgerSeedMagic, sizeof(kSpotLedgerSeedMagic) - 1) != 0) return OpeningReadResult::Corrupt;
        p += sizeof(kSpotLedgerSeedMagic) - 1;
        const auto version = detail::read_u8(p);
        const auto environment = detail::read_u8(p);
        // Decoded in place: a seed is ~64 KB and a second copy would sit on the stack. `record` is only meaningful when this returns Ok.
        SeedRecord& candidate = record;
        candidate.projection.order_count = detail::read_u8(p);
        const auto reserved_a = detail::read_u8(p);
        const auto fences_lo = detail::read_u8(p);
        const auto fences_hi = detail::read_u8(p);
        const auto reserved_b = detail::read_u8(p);
        const auto reserved_c = detail::read_u8(p);
        candidate.projection.fence_count = static_cast<std::size_t>(fences_lo) | (static_cast<std::size_t>(fences_hi) << 8U);
        const auto account = detail::read_u64_le(p);
        const auto uuid_lo = detail::read_u64_le(p);
        const auto uuid_hi = detail::read_u64_le(p);
        candidate.epoch = detail::read_u64_le(p);
        candidate.prev_sequence = detail::read_u64_le(p);
        candidate.prev_state_hash = detail::read_u64_le(p);
        detail::read_bytes(p, candidate.prev_wal_mac.data(), candidate.prev_wal_mac.size());
        if (version != 2 || environment != static_cast<std::uint8_t>(config_.environment) || reserved_a != 0 || reserved_b != 0 ||
            reserved_c != 0 || candidate.projection.order_count > kLedgerMaxOrders ||
            candidate.projection.fence_count > kLedgerMaxFences || account != config_.account_uid ||
            uuid_lo != config_.store_uuid_lo || uuid_hi != config_.store_uuid_hi || candidate.epoch != epoch) {
            return OpeningReadResult::Corrupt;
        }
        for (auto& a : candidate.projection.assets) {
            detail::read_bytes(p, a.asset, sizeof(a.asset));
            a.balance_ticks = detail::read_i64_le(p);
        }
        for (auto& o : candidate.projection.orders) {
            o.exchange_order_id = detail::read_i64_le(p);
            o.symbol_id = detail::read_u32_le(p);
            detail::read_bytes(p, o.client_order_id.id, sizeof(o.client_order_id.id));
            o.cumulative_filled_qty_ticks = detail::read_i64_le(p);
            o.cumulative_quote_qty_ticks = detail::read_i64_le(p);
        }
        for (auto& fence : candidate.projection.fences) {
            fence.exchange_order_id = detail::read_i64_le(p);
            fence.retired_at_ms = detail::read_i64_le(p);
        }
        if (detail::read_u32_le(p) != config_.key_id) return OpeningReadResult::Corrupt;
        const auto expected = mac_for(std::span<const std::byte>(raw.data(), raw.size() - kMacLen));
        std::array<std::byte, kMacLen> stored{};
        detail::read_bytes(p, stored.data(), stored.size());
        if (!crypto::constant_time_equal(expected, stored)) return OpeningReadResult::Corrupt;
        candidate.mac = stored;
        return OpeningReadResult::Ok;
    }

    // The seed names the last frame of the epoch it closed. While that epoch's WAL tip is still on disk it must agree; an archived-away
    // tip is not an error (the seed's own MAC already authenticates what it says).
    [[nodiscard]] bool links_to_previous_epoch(std::uint64_t epoch, const SeedRecord& seed) const noexcept {
        const auto previous = epoch - 1;
        const auto tip_path = wal_tip_path(config_.audit_log_path, previous);
        if (!exists(tip_path)) return true;
        Tip tip{};
        std::size_t slot = 0;
        if (!newest_anchor_record(tip_path, kSpotLedgerWalTipMagic, tip, slot)) return false;
        return tip.sequence == seed.prev_sequence && tip.frame_mac == seed.prev_wal_mac;
    }

    struct OpeningRecord {
        bool can_trade{false};
        std::int64_t timestamp_ms{0};
        std::uint8_t count{0};
        std::array<std::array<char, kLedgerAssetNameLen>, kMaxAssets> names{};
        std::array<std::int64_t, kMaxAssets> totals{};
    };

    [[nodiscard]] bool encode_opening(const AccountSnapshot& snapshot,
                                      std::array<std::byte, kSpotLedgerOpeningSize>& out) const noexcept {
        if (snapshot.timestamp_ms() <= 0 || snapshot.asset_count() > kMaxAssets) return false;
        auto* p = out.data();
        write_magic(p, kSpotLedgerOpeningMagic);
        detail::write_u8(p, 1);
        detail::write_u8(p, static_cast<std::uint8_t>(config_.environment));
        detail::write_u8(p, snapshot.can_trade() ? 1 : 0);
        detail::write_u8(p, static_cast<std::uint8_t>(snapshot.asset_count()));
        detail::write_u64_le(p, config_.account_uid);
        detail::write_u64_le(p, config_.store_uuid_lo);
        detail::write_u64_le(p, config_.store_uuid_hi);
        detail::write_i64_le(p, snapshot.timestamp_ms());
        std::size_t slot = 0;
        for (const auto& balance : snapshot.assets()) {
            std::int64_t total = 0;
            const auto name = balance.asset_name();
            if (!balance.total(total) || name.empty() || name.size() >= kLedgerAssetNameLen) return false;
            char padded[kLedgerAssetNameLen]{};
            std::memcpy(padded, name.data(), name.size());
            detail::write_bytes(p, padded, sizeof(padded));
            detail::write_i64_le(p, total);
            ++slot;
        }
        for (; slot < kMaxAssets; ++slot) {
            const char padded[kLedgerAssetNameLen]{};
            detail::write_bytes(p, padded, sizeof(padded));
            detail::write_i64_le(p, 0);
        }
        detail::write_u32_le(p, config_.key_id);
        const auto mac = mac_for(std::span<const std::byte>(out.data(), out.size() - kMacLen));
        detail::write_bytes(p, mac.data(), mac.size());
        return p == out.data() + out.size();
    }

    [[nodiscard]] OpeningReadResult read_opening(OpeningRecord& record) noexcept {
        if (!exists(opening_path(config_.audit_log_path))) return OpeningReadResult::Missing;
        std::vector<std::byte> raw;
        if (!opening_.read_tip_anchor(raw) || raw.size() != kSpotLedgerOpeningSize) return OpeningReadResult::Corrupt;
        const auto* p = raw.data();
        if (std::memcmp(p, kSpotLedgerOpeningMagic, sizeof(kSpotLedgerOpeningMagic) - 1) != 0) {
            return OpeningReadResult::Corrupt;
        }
        p += sizeof(kSpotLedgerOpeningMagic) - 1;
        OpeningRecord candidate{};
        const auto version = detail::read_u8(p);
        const auto environment = detail::read_u8(p);
        const auto can_trade = detail::read_u8(p);
        candidate.count = detail::read_u8(p);
        const auto account = detail::read_u64_le(p);
        const auto uuid_lo = detail::read_u64_le(p);
        const auto uuid_hi = detail::read_u64_le(p);
        candidate.timestamp_ms = detail::read_i64_le(p);
        if (version != 1 || environment != static_cast<std::uint8_t>(config_.environment) || can_trade > 1 ||
            candidate.count > kMaxAssets || account != config_.account_uid || uuid_lo != config_.store_uuid_lo ||
            uuid_hi != config_.store_uuid_hi || candidate.timestamp_ms <= 0) {
            return OpeningReadResult::Corrupt;
        }
        candidate.can_trade = can_trade == 1;
        for (std::size_t i = 0; i < kMaxAssets; ++i) {
            detail::read_bytes(p, candidate.names[i].data(), kLedgerAssetNameLen);
            candidate.totals[i] = detail::read_i64_le(p);
            const auto& name = candidate.names[i];
            std::size_t length = 0;
            while (length < name.size() && name[length] != '\0') ++length;
            if (i < candidate.count) {
                if (length == 0 || length == name.size() || candidate.totals[i] < 0) return OpeningReadResult::Corrupt;
            } else if (length != 0 || candidate.totals[i] != 0) {
                return OpeningReadResult::Corrupt;
            }
            for (std::size_t k = length; k < name.size(); ++k) {
                if (name[k] != '\0') return OpeningReadResult::Corrupt;
            }
        }
        if (detail::read_u32_le(p) != config_.key_id) return OpeningReadResult::Corrupt;
        const auto expected = mac_for(std::span<const std::byte>(raw.data(), raw.size() - kMacLen));
        std::array<std::byte, kMacLen> stored{};
        detail::read_bytes(p, stored.data(), stored.size());
        if (!crypto::constant_time_equal(expected, stored)) return OpeningReadResult::Corrupt;
        record = candidate;
        return OpeningReadResult::Ok;
    }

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
        return write_tip(wal_tip_, kSpotLedgerWalTipMagic, sequence, 0, frame_mac);
    }

    [[nodiscard]] bool write_checkpoint() noexcept {
        if (status_ == DurableLedgerStatus::Corrupt || status_ == DurableLedgerStatus::CapacityExceeded) return false;
        const bool ok = write_tip(checkpoint_anchor_, kSpotLedgerCheckpointMagic, projected_sequence_, projection_.state_hash(), projected_mac_);
        status_ = ok ? DurableLedgerStatus::Ready : DurableLedgerStatus::Degraded;
        return ok;
    }

    // An anchor of the ledger: a two-slot file overwritten in place (durable_anchor_file.hpp), and which slot holds the newest valid record, so the next
    // write goes to the other one.
    struct Anchor {
        explicit Anchor(std::string path) : file(std::move(path)) {}
        DurableAnchorFile file;
        std::size_t newest_slot{0};
    };

    // The newest valid record of the anchor file at `path`: of the two slots, the one that decodes under `magic` with the higher sequence. False when
    // the file is missing, is not exactly the anchor size, or neither slot holds a valid record. `slot` says which one it was.
    [[nodiscard]] bool newest_anchor_record(const std::string& path, std::string_view magic, Tip& out, std::size_t& slot) const noexcept {
        DurableAnchorFile::Image image{};
        if (!DurableAnchorFile::read_image(path, image)) return false;
        bool found = false;
        for (std::size_t i = 0; i < DurableAnchorFile::kSlots; ++i) {
            Tip candidate{};
            const auto raw = std::span<const std::byte>(image.data() + i * DurableAnchorFile::kSlotSize, kSpotLedgerTipSize);
            if (!decode_tip(raw, magic, candidate)) continue;
            if (!found || candidate.sequence > out.sequence) {
                out = candidate;
                slot = i;
                found = true;
            }
        }
        return found;
    }

    // Reads the anchor's newest valid record and opens the file for the writes that follow.
    [[nodiscard]] bool load_anchor(const std::unique_ptr<Anchor>& anchor, std::string_view magic, Tip& out) noexcept {
        if (!anchor || !newest_anchor_record(anchor->file.path(), magic, out, anchor->newest_slot)) return false;
        return anchor->file.open_existing();
    }

    // Writes one record of an anchor. A file that does not exist yet is created with it (atomically); an existing one that is not open yet is read
    // first, so the newest valid slot is known and is never the one overwritten; an open one has its other slot overwritten in place.
    [[nodiscard]] bool write_anchor(const std::unique_ptr<Anchor>& anchor, std::string_view magic,
                                    std::span<const std::byte> record) noexcept {
        if (!anchor) return false;
        if (!anchor->file.is_open()) {
            if (!exists(anchor->file.path())) {
                if (!anchor->file.create_with(record)) return false;
                anchor->newest_slot = 0;
                return true;
            }
            Tip ignored{};
            if (!load_anchor(anchor, magic, ignored)) return false;
        }
        const std::size_t target = anchor->newest_slot == 0 ? 1 : 0;
        if (!anchor->file.write_slot(target, record)) return false;
        anchor->newest_slot = target;
        return true;
    }

    [[nodiscard]] bool write_tip(const std::unique_ptr<Anchor>& anchor, std::string_view magic, std::uint64_t sequence,
                                 std::uint64_t state_hash, const std::array<std::byte, kMacLen>& frame_mac) noexcept {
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
        return p == tip.data() + tip.size() && write_anchor(anchor, magic, tip);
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

    [[nodiscard]] RotationResult rotation_crash() noexcept {
        status_ = DurableLedgerStatus::Degraded;
        return RotationResult::CrashInjected;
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
    std::unique_ptr<DurableLogStore> wal_;         // the current epoch's WAL and checkpoint (see select_epoch)
    std::unique_ptr<DurableLogStore> checkpoint_;
    std::unique_ptr<Anchor> wal_tip_;               // the WAL tip and the checkpoint themselves: in-place two-slot files
    std::unique_ptr<Anchor> checkpoint_anchor_;
    std::uint64_t epoch_{0};
    std::array<std::byte, kMacLen> genesis_mac_{};  // epoch 0: zeros; later: the epoch's seed MAC
    DurableLogStore opening_;  // only its tip-anchor file is used (atomic replace); the log and lock are never opened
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
