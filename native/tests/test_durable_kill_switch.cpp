// SAFE-04: real sidecar recovery, failure ordering and concurrent snapshots.
#include <gtest/gtest.h>
#include <hengyuan/durable_kill_switch.hpp>

#include "durable_log_store_test_hooks.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {

std::uint64_t process_id() {
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return static_cast<std::uint64_t>(::getpid());
#endif
}

struct Notification {
    void signal() {
        {
            std::lock_guard lock(mutex);
            signaled = true;
        }
        changed.notify_all();
    }

    bool wait_for(std::chrono::milliseconds timeout) {
        std::unique_lock lock(mutex);
        return changed.wait_for(lock, timeout, [&] { return signaled; });
    }

    std::mutex mutex;
    std::condition_variable changed;
    bool signaled{false};
};

struct BlockingPersistenceProbe {
    static bool persist(void* user_data, const hy::KillSwitchSnapshot&) noexcept {
        auto& probe = *static_cast<BlockingPersistenceProbe*>(user_data);
        std::unique_lock lock(probe.mutex);
        const int call = ++probe.calls;
        probe.changed.notify_all();
        probe.changed.wait(lock, [&] { return probe.released >= call; });
        return true;
    }

    bool wait_until_entered(int call) {
        std::unique_lock lock(mutex);
        return changed.wait_for(lock, std::chrono::seconds(2), [&] { return calls >= call; });
    }

    void unblock(int call) {
        {
            std::lock_guard lock(mutex);
            released = call;
        }
        changed.notify_all();
    }

    std::mutex mutex;
    std::condition_variable changed;
    int calls{0};
    int released{0};
};

class DurableKillSwitchTest : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<std::uint64_t> sequence{0};
        directory_ = std::filesystem::temp_directory_path() /
                     ("hy-kill-switch-" + std::to_string(process_id()) + "-" + std::to_string(++sequence));
        std::filesystem::create_directories(directory_);

        std::array<std::byte, hy::kKekSize> kek{};
        for (std::size_t i = 0; i < kek.size(); ++i) kek[i] = static_cast<std::byte>(0x20 + i);
        keys_ = std::make_unique<hy::KeyRing>(kek);
        std::array<std::byte, hy::kKeyBlockSize> key{};
        for (std::size_t i = 0; i < key.size(); ++i) key[i] = static_cast<std::byte>(0x51 + i);
        hy::WrappedKeyRecord wrapped{};
        ASSERT_EQ(keys_->add_key(1, key, wrapped), hy::KeyRingAddStatus::Ok);
    }

    void TearDown() override {
        keys_.reset();
        std::error_code ec;
        std::filesystem::remove_all(directory_, ec);
    }

    std::string audit_path() const { return (directory_ / "audit.log").string(); }
    std::string tip_path() const { return hy::DurableKillSwitchStore::tip_path(audit_path()); }
    std::string tmp_path() const { return hy::DurableKillSwitchStore::tip_tmp_path(audit_path()); }

    hy::DurableKillSwitchConfig config() const {
        return hy::DurableKillSwitchConfig{audit_path(), hy::StoreEnvironment::Testnet,
                                           7'654'321, 0x1122334455667788, 0x99AABBCCDDEEFF01, 1,
                                           true};
    }

    std::unique_ptr<hy::DurableKillSwitchStore> make_store() const {
        return std::make_unique<hy::DurableKillSwitchStore>(config(), *keys_);
    }

    static void write_text(const std::string& path, const std::string& text) {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(out.good());
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        ASSERT_TRUE(out.good());
    }

    static std::string read_text(const std::string& path) {
        std::ifstream in(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }

    static constexpr std::size_t kSlotBytes = hy::DurableAnchorFile::kSlotSize;

    static std::string slot_of(const std::string& image, std::size_t slot) { return image.substr(slot * kSlotBytes, kSlotBytes); }

    static bool is_empty_slot(const std::string& slot) {
        return std::all_of(slot.begin(), slot.end(), [](char c) { return c == '\0'; });
    }

    // Flips one bit of the record's MAC: the slot still holds bytes, none of which authenticate any more.
    static void damage_slot(std::string& image, std::size_t slot) {
        char& last = image[slot * kSlotBytes + hy::kDurableKillSwitchRecordSize - 1];
        last = static_cast<char>(last ^ 0x01);
    }

    // Leaves the tip as the first transition makes it: slot 0 = revision 0 Normal, slot 1 = revision 1 Triggered (the newest), no store open.
    void make_two_records() {
        auto store = make_store();
        hy::KillSwitch kill;
        ASSERT_TRUE(store->recover(kill));
        kill.trigger();
        ASSERT_EQ(kill.revision(), 1u);
        ASSERT_EQ(kill.persistence_health(), hy::KillPersistenceHealth::Ready);
    }

    std::filesystem::path directory_;
    std::unique_ptr<hy::KeyRing> keys_;
};

TEST_F(DurableKillSwitchTest, MissingPersistentStateDefaultsToLatchedWithoutNormalStartPermission) {
    auto config = this->config();
    config.allow_normal_start = false;
    hy::DurableKillSwitchStore store(config, *keys_);
    hy::KillSwitch kill;

    ASSERT_TRUE(store.recover(kill));
    EXPECT_EQ(kill.state(), hy::KillState::Latched);
    EXPECT_EQ(kill.persistence_health(), hy::KillPersistenceHealth::Ready);
    EXPECT_FALSE(kill.can_open());
    EXPECT_TRUE(std::filesystem::exists(tip_path()));
}

TEST_F(DurableKillSwitchTest, PreviouslyPersistedNormalStateIsLatchedOnDefaultRestart) {
    {
        auto store = make_store();
        hy::KillSwitch kill;
        ASSERT_TRUE(store->recover(kill));
        ASSERT_EQ(kill.state(), hy::KillState::Normal);
        ASSERT_TRUE(kill.can_open());
    }

    auto config = this->config();
    config.allow_normal_start = false;
    hy::DurableKillSwitchStore store(config, *keys_);
    hy::KillSwitch kill;
    ASSERT_TRUE(store.recover(kill));
    EXPECT_EQ(kill.state(), hy::KillState::Latched);
    EXPECT_EQ(kill.revision(), 1u);
    EXPECT_FALSE(kill.can_open());
    EXPECT_EQ(kill.persistence_health(), hy::KillPersistenceHealth::Ready);
}

TEST_F(DurableKillSwitchTest, TipDirectoryFailsClosedWithoutReplacingTheUnsafeEntry) {
    ASSERT_TRUE(std::filesystem::create_directory(tip_path()));
    auto store = make_store();
    hy::KillSwitch kill;

    EXPECT_FALSE(store->recover(kill));
    EXPECT_EQ(kill.state(), hy::KillState::Latched);
    EXPECT_EQ(kill.persistence_health(), hy::KillPersistenceHealth::Corrupt);
    EXPECT_TRUE(std::filesystem::is_directory(tip_path()));

    EXPECT_EQ(kill.reset_persistent(0, []() noexcept { return true; }), hy::PersistentResetResult::Unavailable);
    EXPECT_EQ(kill.state(), hy::KillState::Latched);
    EXPECT_TRUE(std::filesystem::is_directory(tip_path()));
}

TEST_F(DurableKillSwitchTest, NonNormalStateAndRevisionSurviveRestartWithoutAutomaticReset) {
    {
        auto store = make_store();
        hy::KillSwitch kill;
        ASSERT_TRUE(store->recover(kill));
        EXPECT_EQ(kill.state(), hy::KillState::Normal);
        EXPECT_EQ(kill.persistence_health(), hy::KillPersistenceHealth::Ready);

        kill.trigger();
        EXPECT_EQ(kill.state(), hy::KillState::Triggered);
        EXPECT_EQ(kill.revision(), 1u);
        kill.latch();
        EXPECT_EQ(kill.state(), hy::KillState::Latched);
        EXPECT_EQ(kill.revision(), 2u);
    }
    {
        auto store = make_store();
        hy::KillSwitch kill;
        ASSERT_TRUE(store->recover(kill));
        EXPECT_EQ(kill.state(), hy::KillState::Latched);
        EXPECT_EQ(kill.revision(), 2u);
        EXPECT_EQ(kill.trigger_count(), 1u);
        EXPECT_FALSE(kill.can_open());
    }
}

TEST_F(DurableKillSwitchTest, OnlyExplicitOperatorResetPublishesNormalAndKeepsRevisionMonotonic) {
    {
        auto store = make_store();
        hy::KillSwitch kill;
        ASSERT_TRUE(store->recover(kill));
        kill.trigger();
        EXPECT_EQ(kill.reset_persistent(kill.revision(), []() noexcept { return true; }),
                  hy::PersistentResetResult::Applied);
        EXPECT_EQ(kill.state(), hy::KillState::Normal);
        EXPECT_EQ(kill.revision(), 2u);
    }
    {
        auto store = make_store();
        hy::KillSwitch kill;
        ASSERT_TRUE(store->recover(kill));
        EXPECT_EQ(kill.state(), hy::KillState::Normal);
        EXPECT_EQ(kill.revision(), 2u);
        kill.arm();
        EXPECT_EQ(kill.state(), hy::KillState::Armed);
        EXPECT_EQ(kill.revision(), 3u);
    }
    {
        auto store = make_store();
        hy::KillSwitch kill;
        ASSERT_TRUE(store->recover(kill));
        EXPECT_EQ(kill.state(), hy::KillState::Armed);
        EXPECT_EQ(kill.revision(), 3u);
        EXPECT_EQ(kill.arm_count(), 1u);
    }
}

TEST_F(DurableKillSwitchTest, DefaultRestartOfPersistedArmedStateRetiresItsTradeScope) {
    {
        auto store = make_store();
        hy::KillSwitch kill;
        ASSERT_TRUE(store->recover(kill));
        ASSERT_EQ(kill.state(), hy::KillState::Normal);

        const auto initial_scope = kill.trade_scope_epoch();
        ASSERT_TRUE(initial_scope.has_value());
        ASSERT_EQ(initial_scope->value, 0u);

        kill.trigger();
        ASSERT_EQ(kill.state(), hy::KillState::Triggered);
        ASSERT_EQ(kill.snapshot().scope_epoch.value, 1u);
        ASSERT_EQ(kill.reset_persistent(kill.revision(), []() noexcept { return true; }),
                  hy::PersistentResetResult::Applied);
        ASSERT_EQ(kill.state(), hy::KillState::Normal);

        const auto reset_scope = kill.trade_scope_epoch();
        ASSERT_TRUE(reset_scope.has_value());
        ASSERT_EQ(reset_scope->value, 1u);

        kill.arm();
        ASSERT_EQ(kill.state(), hy::KillState::Armed);
        EXPECT_EQ(kill.snapshot().scope_epoch.value, 1u);
        EXPECT_FALSE(kill.trade_scope_epoch().has_value());
    }

    auto restart_config = this->config();
    restart_config.allow_normal_start = false;
    hy::DurableKillSwitchStore restart_store(restart_config, *keys_);
    hy::KillSwitch restarted;
    ASSERT_TRUE(restart_store.recover(restarted));

    const auto recovered = restarted.snapshot();
    EXPECT_NE(recovered.state, hy::KillState::Normal);
    EXPECT_FALSE(restarted.can_open());
    EXPECT_GT(recovered.scope_epoch.value, 1u);
    EXPECT_EQ(recovered.scope_epoch.value, recovered.revision);
    EXPECT_FALSE(restarted.trade_scope_epoch().has_value());
}

TEST_F(DurableKillSwitchTest, ARetiredScopeRepublishedAtTheSameRevisionIsTheRecordARestartPicks) {
    {
        auto store = make_store();
        hy::KillSwitch kill;
        ASSERT_TRUE(store->recover(kill));
        kill.trigger();
        ASSERT_EQ(kill.reset_persistent(kill.revision(), []() noexcept { return true; }), hy::PersistentResetResult::Applied);
        kill.arm();
        ASSERT_EQ(kill.revision(), 3u);
        ASSERT_EQ(kill.snapshot().scope_epoch.value, 1u);
    }
    {
        auto config = this->config();
        config.allow_normal_start = false;  // retires the scope of the Armed record: revision 3 is written again, with scope epoch 3
        hy::DurableKillSwitchStore store(config, *keys_);
        hy::KillSwitch kill;
        ASSERT_TRUE(store.recover(kill));
        ASSERT_EQ(kill.revision(), 3u);
        ASSERT_EQ(kill.snapshot().scope_epoch.value, 3u);
    }
    // Both slots now hold revision 3; only the retired scope tells them apart, and which slot holds which does not matter: put the newer record in
    // slot 1. allow_normal_start = true adds no restriction of its own.
    const auto image = read_text(tip_path());
    ASSERT_EQ(image.size(), hy::DurableAnchorFile::kFileSize);
    write_text(tip_path(), slot_of(image, 1) + slot_of(image, 0));
    auto store = make_store();
    hy::KillSwitch kill;
    ASSERT_TRUE(store->recover(kill));
    EXPECT_EQ(kill.state(), hy::KillState::Armed);
    EXPECT_EQ(kill.revision(), 3u);
    EXPECT_EQ(kill.snapshot().scope_epoch.value, 3u);
}

TEST_F(DurableKillSwitchTest, DurableResetPreservesTheNewScopeAndRejectsClaimsFromTheOldScope) {
    auto store = make_store();
    hy::KillSwitch kill;
    ASSERT_TRUE(store->recover(kill));

    int claim_calls = 0;
    ASSERT_TRUE(kill.claim_normal(0, [&]() noexcept {
        ++claim_calls;
        return true;
    }, hy::TradeScopeEpoch{0}));
    ASSERT_EQ(claim_calls, 1);

    kill.trigger();
    ASSERT_EQ(kill.snapshot().scope_epoch.value, 1u);
    ASSERT_EQ(kill.reset_persistent(kill.revision(), []() noexcept { return true; }),
              hy::PersistentResetResult::Applied);
    ASSERT_EQ(kill.state(), hy::KillState::Normal);
    ASSERT_EQ(kill.revision(), 2u);
    ASSERT_EQ(kill.snapshot().scope_epoch.value, 1u);

    const auto current_scope = kill.trade_scope_epoch();
    ASSERT_TRUE(current_scope.has_value());
    EXPECT_EQ(current_scope->value, 1u);
    EXPECT_FALSE(kill.open_revision(hy::TradeScopeEpoch{0}).has_value());
    ASSERT_EQ(kill.open_revision(hy::TradeScopeEpoch{1}), 2u);

    EXPECT_FALSE(kill.claim_normal(2, [&]() noexcept {
        ++claim_calls;
        return true;
    }, hy::TradeScopeEpoch{0}));
    EXPECT_EQ(claim_calls, 1);
    EXPECT_TRUE(kill.claim_normal(2, [&]() noexcept {
        ++claim_calls;
        return true;
    }, hy::TradeScopeEpoch{1}));
    EXPECT_EQ(claim_calls, 2);
}

TEST_F(DurableKillSwitchTest, WriteFailureLatchesUntilAnExplicitDurableReset) {
    {
        auto store = make_store();
        hy::KillSwitch kill;
        ASSERT_TRUE(store->recover(kill));

        {
            const hy::AnchorWriteFailureSeamGuard refuse_next_write(1);  // the in-place write of the trigger is refused
            kill.trigger();
        }
        EXPECT_EQ(kill.state(), hy::KillState::Latched);
        EXPECT_EQ(kill.persistence_health(), hy::KillPersistenceHealth::Degraded);

        EXPECT_EQ(kill.reset_persistent(kill.revision(), []() noexcept { return true; }),
                  hy::PersistentResetResult::Applied);
        EXPECT_EQ(kill.state(), hy::KillState::Normal);
        EXPECT_EQ(kill.persistence_health(), hy::KillPersistenceHealth::Ready);
        EXPECT_EQ(kill.revision(), 2u);
    }
    {
        auto store = make_store();
        hy::KillSwitch kill;
        ASSERT_TRUE(store->recover(kill));
        EXPECT_EQ(kill.state(), hy::KillState::Normal);
        EXPECT_EQ(kill.revision(), 2u);
    }
}

TEST_F(DurableKillSwitchTest, CorruptRecoveryNeverOverwritesEvidence) {
    write_text(tip_path(), "not a valid kill-switch record");
    const auto before = read_text(tip_path());
    auto store = make_store();
    hy::KillSwitch kill;
    EXPECT_FALSE(store->recover(kill));
    EXPECT_EQ(kill.state(), hy::KillState::Latched);
    EXPECT_EQ(kill.persistence_health(), hy::KillPersistenceHealth::Corrupt);

    EXPECT_EQ(kill.reset_persistent(0, []() noexcept { return true; }), hy::PersistentResetResult::Unavailable);
    EXPECT_EQ(kill.state(), hy::KillState::Latched);
    EXPECT_EQ(kill.persistence_health(), hy::KillPersistenceHealth::Corrupt);
    EXPECT_EQ(store->status(), hy::KillPersistenceHealth::Corrupt);
    EXPECT_EQ(read_text(tip_path()), before);
}

TEST_F(DurableKillSwitchTest, StaleTemporaryFileBlocksFreshNormalInitialization) {
    write_text(tmp_path(), "uncertain previous migration");
    auto store = make_store();
    hy::KillSwitch kill;
    EXPECT_FALSE(store->recover(kill));
    EXPECT_EQ(kill.state(), hy::KillState::Latched);
    EXPECT_EQ(kill.persistence_health(), hy::KillPersistenceHealth::Corrupt);

    EXPECT_EQ(kill.reset_persistent(0, []() noexcept { return true; }), hy::PersistentResetResult::Unavailable);
    EXPECT_EQ(kill.state(), hy::KillState::Latched);
    EXPECT_FALSE(std::filesystem::exists(tip_path()));
    EXPECT_EQ(read_text(tmp_path()), "uncertain previous migration");
}

TEST_F(DurableKillSwitchTest, EveryTransitionOverwritesTheOtherSlotAndNeverTheNewestOne) {
    auto store = make_store();
    hy::KillSwitch kill;
    ASSERT_TRUE(store->recover(kill));

    const auto first = read_text(tip_path());
    ASSERT_EQ(first.size(), hy::DurableAnchorFile::kFileSize) << "the tip is one two-slot file";
    EXPECT_FALSE(is_empty_slot(slot_of(first, 0)));
    EXPECT_TRUE(is_empty_slot(slot_of(first, 1)));

    kill.trigger();
    const auto second = read_text(tip_path());
    ASSERT_EQ(second.size(), hy::DurableAnchorFile::kFileSize);
    EXPECT_EQ(slot_of(second, 0), slot_of(first, 0)) << "the newest record is never the one overwritten";
    EXPECT_FALSE(is_empty_slot(slot_of(second, 1)));

    kill.latch();
    const auto third = read_text(tip_path());
    EXPECT_EQ(slot_of(third, 1), slot_of(second, 1));
    EXPECT_NE(slot_of(third, 0), slot_of(second, 0));
    EXPECT_FALSE(std::filesystem::exists(tmp_path())) << "an in-place write leaves no temporary file";
}

TEST_F(DurableKillSwitchTest, TheFirstWriteAfterARestartNeverOverwritesTheNewestSlot) {
    make_two_records();
    const auto before = read_text(tip_path());
    ASSERT_EQ(before.size(), hy::DurableAnchorFile::kFileSize);

    auto store = make_store();
    hy::KillSwitch kill;
    ASSERT_TRUE(store->recover(kill));
    ASSERT_EQ(kill.state(), hy::KillState::Triggered);
    ASSERT_EQ(kill.revision(), 1u);
    kill.latch();
    ASSERT_EQ(kill.revision(), 2u);

    const auto after = read_text(tip_path());
    EXPECT_EQ(slot_of(after, 1), slot_of(before, 1)) << "slot 1 held the newest record when the process started";
    EXPECT_NE(slot_of(after, 0), slot_of(before, 0));
}

TEST_F(DurableKillSwitchTest, ASingleRecordTipOfTheOlderLayoutIsReadAndThenReplacedByTheTwoSlotFile) {
    make_two_records();
    const auto image = read_text(tip_path());
    const auto legacy = slot_of(image, 1).substr(0, hy::kDurableKillSwitchRecordSize);  // revision 1, Triggered
    write_text(tip_path(), legacy);

    auto store = make_store();
    hy::KillSwitch kill;
    ASSERT_TRUE(store->recover(kill));
    EXPECT_EQ(kill.state(), hy::KillState::Triggered);
    EXPECT_EQ(kill.revision(), 1u);
    EXPECT_EQ(read_text(tip_path()), legacy) << "reading the older layout does not rewrite it";

    kill.latch();
    const auto converted = read_text(tip_path());
    ASSERT_EQ(converted.size(), hy::DurableAnchorFile::kFileSize);
    EXPECT_FALSE(is_empty_slot(slot_of(converted, 0)));
    EXPECT_TRUE(is_empty_slot(slot_of(converted, 1)));
    EXPECT_FALSE(std::filesystem::exists(tmp_path()));

    store.reset();
    auto again = make_store();
    hy::KillSwitch restarted;
    ASSERT_TRUE(again->recover(restarted));
    EXPECT_EQ(restarted.state(), hy::KillState::Latched);
    EXPECT_EQ(restarted.revision(), 2u);
}

TEST_F(DurableKillSwitchTest, ATornNewestSlotRecoversTheOlderRecordAsLatchedWithARetiredScopeEvenWhenNormalStartIsAllowed) {
    make_two_records();
    auto image = read_text(tip_path());
    damage_slot(image, 1);  // the revision 1 Triggered record no longer authenticates; revision 0 Normal does
    write_text(tip_path(), image);
    const auto slot_zero = slot_of(image, 0);

    {
        auto store = make_store();  // allow_normal_start = true: only the lost record can restrict this recovery
        hy::KillSwitch kill;
        ASSERT_TRUE(store->recover(kill));
        EXPECT_EQ(kill.state(), hy::KillState::Latched) << "an older Normal record must not be what a torn newer slot falls back to";
        EXPECT_EQ(kill.revision(), 1u);
        EXPECT_EQ(kill.snapshot().scope_epoch.value, 1u);
        EXPECT_FALSE(kill.can_open());
        EXPECT_FALSE(kill.trade_scope_epoch().has_value());
        EXPECT_EQ(kill.persistence_health(), hy::KillPersistenceHealth::Ready);
    }

    const auto repaired = read_text(tip_path());
    EXPECT_EQ(slot_of(repaired, 0), slot_zero) << "the authentic record was not touched";
    EXPECT_FALSE(is_empty_slot(slot_of(repaired, 1)));
    EXPECT_NE(slot_of(repaired, 1), slot_of(image, 1)) << "the torn slot was the one overwritten";

    auto again = make_store();
    hy::KillSwitch restarted;
    ASSERT_TRUE(again->recover(restarted));
    EXPECT_EQ(restarted.state(), hy::KillState::Latched);
    EXPECT_EQ(restarted.revision(), 1u) << "once repaired, a restart does not advance the revision again";
}

TEST_F(DurableKillSwitchTest, ARottedOlderSlotNextToAnAuthenticNewestOneIsTreatedTheSameWay) {
    make_two_records();
    auto image = read_text(tip_path());
    damage_slot(image, 0);  // revision 0 Normal is gone; revision 1 Triggered is intact
    write_text(tip_path(), image);

    auto store = make_store();
    hy::KillSwitch kill;
    ASSERT_TRUE(store->recover(kill));
    EXPECT_EQ(kill.state(), hy::KillState::Latched);
    EXPECT_EQ(kill.revision(), 2u);
    EXPECT_EQ(kill.snapshot().scope_epoch.value, 2u);
    EXPECT_EQ(kill.trigger_count(), 1u);

    const auto repaired = read_text(tip_path());
    EXPECT_EQ(slot_of(repaired, 1), slot_of(image, 1)) << "the authentic newest record was not touched";
    EXPECT_NE(slot_of(repaired, 0), slot_of(image, 0));
}

TEST_F(DurableKillSwitchTest, BytesAfterTheRecordInASlotAreNotAnAuthenticSlot) {
    {
        auto store = make_store();
        hy::KillSwitch kill;
        ASSERT_TRUE(store->recover(kill));
        ASSERT_EQ(kill.state(), hy::KillState::Normal);
    }
    auto image = read_text(tip_path());
    ASSERT_EQ(image.size(), hy::DurableAnchorFile::kFileSize);
    image[kSlotBytes + 100] = 'x';  // slot 1 was empty; it now holds something that is not a record
    write_text(tip_path(), image);

    auto store = make_store();
    hy::KillSwitch kill;
    ASSERT_TRUE(store->recover(kill));
    EXPECT_EQ(kill.state(), hy::KillState::Latched);
    EXPECT_EQ(kill.revision(), 1u);
}

TEST_F(DurableKillSwitchTest, NoAuthenticSlotFailsClosedAndLeavesTheFileUntouched) {
    make_two_records();
    auto image = read_text(tip_path());
    damage_slot(image, 0);
    damage_slot(image, 1);
    write_text(tip_path(), image);

    auto store = make_store();
    hy::KillSwitch kill;
    EXPECT_FALSE(store->recover(kill));
    EXPECT_EQ(kill.state(), hy::KillState::Latched);
    EXPECT_EQ(kill.persistence_health(), hy::KillPersistenceHealth::Corrupt);
    EXPECT_EQ(kill.reset_persistent(0, []() noexcept { return true; }), hy::PersistentResetResult::Unavailable);
    EXPECT_EQ(read_text(tip_path()), image);
}

TEST_F(DurableKillSwitchTest, AnAllZeroTipAndATipOfAnotherSizeFailClosed) {
    for (const std::size_t size : {hy::DurableAnchorFile::kFileSize, hy::DurableAnchorFile::kFileSize - 24}) {
        const std::string zeros(size, '\0');
        write_text(tip_path(), zeros);
        {
            auto store = make_store();
            hy::KillSwitch kill;
            EXPECT_FALSE(store->recover(kill)) << size;
            EXPECT_EQ(kill.state(), hy::KillState::Latched);
            EXPECT_EQ(kill.persistence_health(), hy::KillPersistenceHealth::Corrupt);
        }
        EXPECT_EQ(read_text(tip_path()), zeros) << size;
        std::error_code ec;
        std::filesystem::remove(tip_path(), ec);
    }
}

TEST_F(DurableKillSwitchTest, AnotherAccountsStoreCannotBeRecoveredOrReset) {
    {
        auto store = make_store();
        hy::KillSwitch kill;
        ASSERT_TRUE(store->recover(kill));
        kill.trigger();
    }
    auto config = this->config();
    ++config.account_uid;
    hy::DurableKillSwitchStore other(config, *keys_);
    hy::KillSwitch kill;
    EXPECT_FALSE(other.recover(kill));
    EXPECT_EQ(kill.state(), hy::KillState::Latched);
    EXPECT_EQ(kill.reset_persistent(0, []() noexcept { return true; }), hy::PersistentResetResult::Unavailable);
    EXPECT_EQ(kill.state(), hy::KillState::Latched);
    EXPECT_EQ(other.status(), hy::KillPersistenceHealth::Corrupt);
}

TEST_F(DurableKillSwitchTest, SecondRecoveryOwnerFailsClosed) {
    auto first = make_store();
    hy::KillSwitch first_kill;
    ASSERT_TRUE(first->recover(first_kill));
    first_kill.trigger();
    ASSERT_EQ(first_kill.state(), hy::KillState::Triggered);
    const auto first_revision = first_kill.revision();

    auto second = make_store();
    hy::KillSwitch second_kill;
    EXPECT_FALSE(second->recover(second_kill));
    EXPECT_EQ(second_kill.state(), hy::KillState::Latched);
    EXPECT_EQ(second_kill.persistence_health(), hy::KillPersistenceHealth::Corrupt);
    EXPECT_EQ(first_kill.state(), hy::KillState::Triggered);
    EXPECT_EQ(first_kill.revision(), first_revision);
}

TEST(KillSwitchPersistencePort, PublishesOnlyAfterThePortAcknowledges) {
    struct Probe {
        hy::KillSwitchSnapshot offered{};
        int calls{0};
    } probe;
    hy::KillSwitch kill;
    kill.attach_persistent(
        {[](void* user_data, const hy::KillSwitchSnapshot& offered) noexcept {
             auto* p = static_cast<Probe*>(user_data);
             ++p->calls;
             p->offered = offered;
             return false;
         }, &probe},
        {}, hy::KillPersistenceHealth::Ready);

    kill.trigger();
    EXPECT_EQ(probe.calls, 1);
    EXPECT_EQ(probe.offered.state, hy::KillState::Triggered);
    EXPECT_EQ(probe.offered.scope_epoch.value, 1u);
    EXPECT_EQ(kill.state(), hy::KillState::Latched) << "the failed Triggered write cannot publish a weaker state";
    EXPECT_EQ(kill.snapshot().scope_epoch.value, 1u);
    EXPECT_EQ(kill.persistence_health(), hy::KillPersistenceHealth::Degraded);
}

TEST(KillSwitchPersistencePort, PersistentResetRejectsStaleAndUnauthorizedRequestsBeforePersisting) {
    struct Probe {
        int persistence_calls{0};
        int authorization_calls{0};
    } probe;
    hy::KillSwitch kill;
    kill.attach_persistent(
        {[](void* user_data, const hy::KillSwitchSnapshot&) noexcept {
             ++static_cast<Probe*>(user_data)->persistence_calls;
             return true;
         },
         &probe},
        {}, hy::KillPersistenceHealth::Ready);

    kill.trigger();
    ASSERT_EQ(kill.state(), hy::KillState::Triggered);
    ASSERT_EQ(kill.revision(), 1u);
    ASSERT_EQ(probe.persistence_calls, 1);

    EXPECT_EQ(kill.reset_persistent(0, [&]() noexcept {
                      ++probe.authorization_calls;
                      return true;
                  }),
              hy::PersistentResetResult::StateChanged);
    EXPECT_EQ(probe.authorization_calls, 0);
    EXPECT_EQ(probe.persistence_calls, 1);

    EXPECT_EQ(kill.reset_persistent(1, [&]() noexcept {
                      ++probe.authorization_calls;
                      return false;
                  }),
              hy::PersistentResetResult::Refused);
    EXPECT_EQ(probe.authorization_calls, 1);
    EXPECT_EQ(probe.persistence_calls, 1);
    EXPECT_EQ(kill.state(), hy::KillState::Triggered);
    EXPECT_EQ(kill.revision(), 1u);

    EXPECT_EQ(kill.reset_persistent(1, [&]() noexcept {
                      ++probe.authorization_calls;
                      return true;
                  }),
              hy::PersistentResetResult::Applied);
    EXPECT_EQ(probe.authorization_calls, 2);
    EXPECT_EQ(probe.persistence_calls, 2);
    EXPECT_EQ(kill.state(), hy::KillState::Normal);
    EXPECT_EQ(kill.revision(), 2u);
}

TEST(KillSwitchPersistencePort, LegacyOperatorResetCannotClearPersistentLatch) {
    struct Probe {
        int persistence_calls{0};
    } probe;
    hy::KillSwitch kill;
    kill.attach_persistent(
        {[](void* user_data, const hy::KillSwitchSnapshot&) noexcept {
             ++static_cast<Probe*>(user_data)->persistence_calls;
             return true;
         },
         &probe},
        {hy::KillState::Latched, 7, 0, 1}, hy::KillPersistenceHealth::Ready);

    kill.operator_reset();

    EXPECT_EQ(kill.state(), hy::KillState::Latched);
    EXPECT_EQ(kill.revision(), 7u);
    EXPECT_EQ(kill.persistence_health(), hy::KillPersistenceHealth::Ready);
    EXPECT_EQ(probe.persistence_calls, 0);
}

TEST(KillSwitchPersistencePort, FailedPersistentResetConsumesThePriorRevision) {
    struct Probe {
        int persistence_calls{0};
    } probe;
    hy::KillSwitch kill;
    kill.attach_persistent(
        {[](void* user_data, const hy::KillSwitchSnapshot&) noexcept {
             ++static_cast<Probe*>(user_data)->persistence_calls;
             return false;
         },
         &probe},
        {hy::KillState::Triggered, 4, 0, 1}, hy::KillPersistenceHealth::Ready);

    EXPECT_EQ(kill.reset_persistent(4, []() noexcept { return true; }),
              hy::PersistentResetResult::WriteFailed);
    EXPECT_EQ(kill.state(), hy::KillState::Latched);
    EXPECT_EQ(kill.revision(), 5u);
    EXPECT_EQ(kill.persistence_health(), hy::KillPersistenceHealth::Degraded);
    EXPECT_EQ(probe.persistence_calls, 1);

    EXPECT_EQ(kill.reset_persistent(4, []() noexcept { return true; }),
              hy::PersistentResetResult::StateChanged);
    EXPECT_EQ(probe.persistence_calls, 1);
}

TEST(KillSwitchConcurrency, RestrictiveWriteKeepsReadersAvailableAndBlocksNormalClaims) {
    BlockingPersistenceProbe probe;
    hy::KillSwitch kill;
    kill.attach_persistent({&BlockingPersistenceProbe::persist, &probe}, {},
                           hy::KillPersistenceHealth::Ready);

    const auto check_pending = [&](int call, auto transition) {
        std::thread writer(transition);
        if (!probe.wait_until_entered(call)) {
            probe.unblock(call);
            writer.join();
            ADD_FAILURE() << "the persistence callback did not start";
            return;
        }

        Notification read_done;
        hy::KillSwitchSnapshot snapshot{};
        hy::KillPersistenceHealth health{};
        bool can_open = true;
        bool claim_called = false;
        bool claim_succeeded = true;
        std::thread reader([&] {
            snapshot = kill.snapshot();
            health = kill.persistence_health();
            can_open = kill.can_open();
            claim_succeeded = kill.claim_normal(snapshot.revision, [&]() noexcept {
                claim_called = true;
                return true;
            });
            read_done.signal();
        });
        const bool read_while_writing = read_done.wait_for(std::chrono::seconds(2));
        probe.unblock(call);
        writer.join();
        reader.join();

        ASSERT_TRUE(read_while_writing) << "the read or claim waited for persistence";
        EXPECT_EQ(snapshot.state, hy::KillState::Triggered);
        EXPECT_EQ(snapshot.revision, static_cast<std::uint64_t>(call));
        EXPECT_EQ(health, hy::KillPersistenceHealth::Writing);
        EXPECT_FALSE(can_open);
        EXPECT_FALSE(claim_succeeded);
        EXPECT_FALSE(claim_called);
    };

    check_pending(1, [&] { kill.trigger(); });
    hy::PersistentResetResult reset_result = hy::PersistentResetResult::StateChanged;
    check_pending(2, [&] {
        reset_result = kill.reset_persistent(1, []() noexcept { return true; });
    });
    EXPECT_EQ(reset_result, hy::PersistentResetResult::Applied);
    EXPECT_EQ(probe.calls, 2);
    EXPECT_EQ(kill.state(), hy::KillState::Normal);
    EXPECT_EQ(kill.revision(), 2u);
    EXPECT_EQ(kill.persistence_health(), hy::KillPersistenceHealth::Ready);
}

TEST(KillSwitchConcurrency, SnapshotsRemainConsistentWhileTheSwitchEscalates) {
    hy::KillSwitch kill;
    std::atomic<bool> start{false};
    std::atomic<bool> done{false};
    std::atomic<bool> valid{true};
    std::vector<std::thread> readers;
    for (int i = 0; i < 4; ++i) {
        readers.emplace_back([&] {
            while (!start.load(std::memory_order_acquire)) {}
            while (!done.load(std::memory_order_acquire)) {
                const auto snapshot = kill.snapshot();
                if (snapshot.arm_count > snapshot.revision || snapshot.trigger_count > snapshot.revision ||
                    (snapshot.state != hy::KillState::Normal && snapshot.state != hy::KillState::Armed &&
                     snapshot.state != hy::KillState::Triggered && snapshot.state != hy::KillState::Latched)) {
                    valid.store(false, std::memory_order_release);
                }
            }
        });
    }
    start.store(true, std::memory_order_release);
    for (int i = 0; i < 1000; ++i) kill.trigger();
    kill.latch();
    done.store(true, std::memory_order_release);
    for (auto& reader : readers) reader.join();

    EXPECT_TRUE(valid.load(std::memory_order_acquire));
    EXPECT_EQ(kill.state(), hy::KillState::Latched);
    EXPECT_EQ(kill.revision(), 1001u);
    EXPECT_EQ(kill.trigger_count(), 1000u);
}

}  // namespace
