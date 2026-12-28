// SPDX-License-Identifier: proprietary
// owner_freeze_clear.hpp: a permanent 429/418 freeze ends on the Owner's signature, for one freeze of one store and only while its control-plane log is
// as it was. Real stores and throwaway P-256 keys in temporary directories. Which clears the log itself takes is in test_control_plane_log_sink.cpp; the
// tool, the harness and a real client over such a store are in test_rate_freeze_restart.cmake (permanent-418-cleared).
#include <hengyuan/owner_freeze_clear.hpp>
#include <hengyuan/spot_cancel_control.hpp>
#include <hengyuan/store_binding_writer.hpp>

#include "test_helpers/temp_directory.hpp"

#include <gtest/gtest.h>

#include <openssl/evp.h>
#include <openssl/x509.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace hy;
namespace fc = hy::freeze_clear;
namespace fs = std::filesystem;
using fc::Status;

constexpr std::uint32_t kKeyId = 1;
constexpr std::uint64_t kUid = 71;
constexpr std::uint64_t kOwnerKeyId = 7;
constexpr std::int64_t kNow = 1'798'365'605'000;  // 2026-12-27 10:00:05 UTC, this machine's clock
constexpr std::int64_t kFrozenAt = kNow - 7'200'000;

std::span<const std::byte> bytes_of(std::string_view text) { return std::as_bytes(std::span(text)); }

std::string file_text(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void write_file(const std::string& path, std::span<const std::byte> bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    out.close();
    ASSERT_TRUE(out.good()) << path;
}

class OwnerKey {
public:
    OwnerKey() : key_(EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "prime256v1"), EVP_PKEY_free) {}

    std::vector<std::byte> public_der() const {
        const int size = i2d_PUBKEY(key_.get(), nullptr);
        EXPECT_GT(size, 0);
        std::vector<std::byte> der(static_cast<std::size_t>(size));
        auto* cursor = reinterpret_cast<unsigned char*>(der.data());
        EXPECT_EQ(i2d_PUBKEY(key_.get(), &cursor), size);
        return der;
    }

    std::vector<std::byte> sign(std::string_view text) const {
        const std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
        std::size_t size = owner_signature::kMaxSignatureBytes;
        std::vector<std::byte> signature(size);
        EXPECT_EQ(EVP_DigestSignInit(context.get(), nullptr, EVP_sha256(), nullptr, key_.get()), 1);
        EXPECT_EQ(EVP_DigestSign(context.get(), reinterpret_cast<unsigned char*>(signature.data()), &size,
                                 reinterpret_cast<const unsigned char*>(text.data()), text.size()), 1);
        signature.resize(size);
        return signature;
    }

private:
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key_;
};

// A bound Testnet store as hy_r6_prepare_drill --empty leaves it, plus one uncleared freeze.
class Store {
public:
    explicit Store(std::byte key_byte = std::byte{0x20}) {
        std::array<std::byte, kKekSize> kek{};
        kek.fill(std::byte{0x5a});
        KeyRing keys(kek);
        const std::vector<std::byte> key(32, key_byte);
        WrappedKeyRecord record{};
        EXPECT_EQ(keys.add_key(kKeyId, key, record), KeyRingAddStatus::Ok);
        write_file(files().kek, kek);
        std::error_code ec;
        fs::permissions(files().kek, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace, ec);
        write_file(files().wrapped_keys, encode_audit_key_file(std::span(&record, 1)));
        DurableAuditSink audit(files().log, keys, kKeyId);
        EXPECT_EQ(ensure_store_binding(audit, files().log, keys, StoreEnvironment::Testnet, kUid, kNow - 86'400'000), EnsureBindingStatus::BoundNew);
        ControlPlaneLogSink control(control_path(), keys, kKeyId);
        EXPECT_TRUE(control.append_usage_snapshot({}).acked());
    }

    spot_owner_key_store::StoreFiles files() const {
        return {dir_.file("audit.log"), kKeyId, dir_.file("operator.kek"), dir_.file("audit.keys")};
    }
    std::string control_path() const { return dir_.file("control.log"); }
    std::string control_bytes() const { return file_text(control_path()) + file_text(control_path() + ".cp.tip"); }

    // Something with the store open, as the harness opens it: the audit log first, then the control-plane log.
    template <typename Use>
    void with_control_log(Use&& use) const {
        const auto order = spot_owner_key_store::open_existing_store(files(), StoreEnvironment::Testnet);
        ASSERT_TRUE(order.sink);
        const auto control = open_store_control_log(files().log, *order.keys, kKeyId);
        ASSERT_TRUE(control.sink) << control_log_open_status_text(control.status);
        use(*control.sink);
    }

    void freeze(std::uint32_t epoch, std::uint8_t source, std::int64_t deadline_ms = 0) const {
        with_control_log([&](ControlPlaneLogSink& log) {
            ASSERT_TRUE(log.append_freeze_epoch_watermark(epoch + 1, FrameTimeKind::ServerCorrectedUtc).acked());
            RateLimitFreezePayload event{};
            event.freeze_epoch = epoch;
            event.source = source;
            event.deadline_utc_ms = deadline_ms;
            event.recorded_utc_ms = kFrozenAt;
            ASSERT_TRUE(log.append_rate_freeze(event, FrameTimeKind::ServerCorrectedUtc).acked());
        });
    }

    void enroll(const OwnerKey& key, std::uint64_t key_id = kOwnerKeyId) const {
        const std::string der = dir_.file("owner.der");
        write_file(der, key.public_der());
        ASSERT_EQ(fc::enroll(files(), StoreEnvironment::Testnet, key_id, der), ExportStatus::Ok);
    }

    // make_request() over the store, or its refusal.
    Status request(fc::Request& out, std::int64_t now = kNow) const {
        fc::FreezeClearStore store;
        const Status opened = fc::open(files(), StoreEnvironment::Testnet, store);
        return opened != Status::Done ? opened : fc::make_request(store, now, out);
    }

    Status clear(std::string_view text, std::span<const std::byte> signature, std::int64_t now = kNow + 60'000) const {
        fc::FreezeClearStore store;
        const Status opened = fc::open(files(), StoreEnvironment::Testnet, store);
        std::uint64_t record = 0;
        return opened != Status::Done ? opened : fc::apply_request(store, bytes_of(text), signature, now, record);
    }

    // What the next process would find: restore() before its first byte.
    RateFreezeRestore restored() const {
        RateFreezeRestore state = RateFreezeRestore::NotUnderstood;
        with_control_log([&](ControlPlaneLogSink& log) {
            RestRateLimitFreeze freeze;
            state = DurableRateFreeze(freeze, log).restore();
            EXPECT_EQ(freeze.frozen(), state != RateFreezeRestore::NoFreeze);
        });
        return state;
    }

    test_helpers::TempDirectory dir_;
};

class OwnerFreezeClearTest : public ::testing::Test {
protected:
    Store store_;
    OwnerKey owner_;
    fc::Request request_{};
    std::string text_;

    // A permanent freeze, an enrolled key and a request for it.
    void prepare() {
        store_.freeze(1, kFreezeSourcePermanent);
        store_.enroll(owner_);
        ASSERT_EQ(store_.request(request_), Status::Done);
        text_ = fc::request_text(request_);
    }

    // Refused as `expected`, the freeze in force and not one byte of the log or its anchor changed.
    void expect_refused(Status expected, const std::string& text, std::span<const std::byte> signature, std::int64_t now = kNow + 60'000) {
        const std::string before = store_.control_bytes();
        EXPECT_EQ(store_.clear(text, signature, now), expected) << fc::status_text(expected);
        EXPECT_EQ(store_.control_bytes(), before);
        EXPECT_EQ(store_.restored(), RateFreezeRestore::Permanent);
    }
    void expect_refused_when_signed(Status expected, const fc::Request& changed) {
        const std::string text = fc::request_text(changed);
        expect_refused(expected, text, owner_.sign(text));
    }
};

TEST_F(OwnerFreezeClearTest, TheSignedRequestEndsTheFreezeOnceAndTheNextFreezeIsANewOne) {
    prepare();
    ASSERT_EQ(store_.restored(), RateFreezeRestore::Permanent);
    const auto signature = owner_.sign(text_);
    ASSERT_EQ(store_.clear(text_, signature), Status::Done);
    EXPECT_EQ(store_.restored(), RateFreezeRestore::NoFreeze) << "the next process may send";

    EXPECT_EQ(store_.clear(text_, signature), Status::NoFreeze) << "a signature is good for one clear";
    fc::Request again{};
    EXPECT_EQ(store_.request(again), Status::NoFreeze);

    // The ban was not over after all: the next answer freezes again, under a new epoch, and the old signature does not fit it.
    store_.with_control_log([](ControlPlaneLogSink& log) {
        RestRateLimitFreeze freeze;
        DurableRateFreeze durable(freeze, log);
        ASSERT_EQ(durable.restore(), RateFreezeRestore::NoFreeze);
        freeze.extend_forever();
        ASSERT_EQ(durable.persist(ClockOffsetPublisher{}), RateFreezePersist::Recorded);
        EXPECT_EQ(durable.known().freeze_epoch, 2u);
    });
    expect_refused(Status::OtherFreeze, text_, signature);
}

TEST_F(OwnerFreezeClearTest, TheRecordSaysWhoClearedWhatAndWhen) {
    prepare();
    ASSERT_EQ(store_.clear(text_, owner_.sign(text_), kNow + 90'000), Status::Done);
    store_.with_control_log([this](ControlPlaneLogSink& log) {
        RateLimitFreezePayload freeze{};
        bool has_freeze = true, permanent = true, has[8]{};
        std::uint8_t epochs = 9;
        EndpointWeightConfig weights{};
        RateLimitUsageSnapshotPayload usage{};
        GenerationBridgePayload bridge{};
        std::uint32_t next_epoch = 0;
        std::array<FreezeProbeAttemptPayload, 8> attempts{};
        std::size_t attempt_count = 0;
        FreezeClearPayload clear{};
        FreezeWaitSatisfiedPayload satisfied{};
        FreezeWaitArmPayload arm{};
        ASSERT_EQ(log.recover_control_plane(freeze, has_freeze, permanent, epochs, weights, has[0], usage, has[1], bridge, has[2], next_epoch, has[3], attempts,
                                            attempt_count, clear, has[4], satisfied, has[5], arm, has[6]), RecoveryScanStatus::Recovered);
        EXPECT_FALSE(has_freeze);
        EXPECT_EQ(epochs, 0);
        ASSERT_TRUE(has[4]);
        EXPECT_EQ(clear.clear_kind, FreezeClearKind::OperatorAuthorized);
        EXPECT_EQ(clear.freeze_epoch, 1u);
        EXPECT_EQ(clear.store_uuid_lo, request_.store.store_uuid_lo);
        EXPECT_EQ(clear.store_uuid_hi, request_.store.store_uuid_hi);
        EXPECT_EQ(clear.bound_generation, 0u);
        EXPECT_EQ(clear.bound_tip_seq, request_.tip_sequence);
        EXPECT_EQ(fc::hex(std::as_bytes(std::span(clear.bound_tip_mac))), request_.tip_mac);
        EXPECT_EQ(clear.wall_utc_ms, kNow + 90'000);
        EXPECT_EQ(clear.expires_utc_ms, kNow + fc::kRequestLifeMs);
        EXPECT_EQ(clear.nonce, request_.nonce);
        EXPECT_STREQ(clear.operator_id, "owner-key-7");
    });
}

// What the Owner reads and signs, byte for byte: changing it needs a new version in the first line.
TEST(OwnerFreezeClearRequest, IsAPlainTextThatSaysWhatIsClearedAndWhatThatDoesNotMean) {
    fc::Request r{{StoreEnvironment::Production, 71, 11, 12}, 7, 3, kFrozenAt, 0, 0, 42, std::string(64, 'a'), 99, kNow, kNow + fc::kRequestLifeMs};
    const std::string text = fc::request_text(r);
    EXPECT_EQ(text,
              "HY-OWNER-FREEZE-CLEAR-v1\n"
              "purpose=Let this order store send signed requests again after a permanent HTTP 418 freeze.\n"
              "warning=This does not lift a ban, and nothing here can tell whether the exchange did. A request during a ban can make it longer.\n"
              "statement=By signing, the Owner states that the ban was checked with the exchange and is over.\n"
              "environment=PRODUCTION\n"
              "account_uid=71\n"
              "store_uuid_lo=11\n"
              "store_uuid_hi=12\n"
              "owner_key_id=7\n"
              "freeze_epoch=3\n"
              "freeze_cause=HTTP 418 without a usable Retry-After, or a wait too long to be written down\n"
              "frozen_at_exchange_ms=1798358405000\n"
              "frozen_at=2026-12-27 08:00:05 UTC (exchange time)\n"
              "timed_end_exchange_ms=0\n"
              "timed_end=none\n"
              "timed_wait_ms=0\n"
              "control_log_last_record=42\n"
              "control_log_last_mac=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\n"
              "nonce=99\n"
              "requested_at_local_ms=1798365605000\n"
              "requested_at=2026-12-27 10:00:05 UTC (this machine's clock)\n"
              "expires_at_local_ms=1798369205000\n"
              "expires_at=2026-12-27 11:00:05 UTC (this machine's clock)\n");
    ASSERT_TRUE(fc::parse_request(text));
    r.timed_end_exchange_ms = kNow;
    EXPECT_NE(fc::request_text(r).find("timed_end=2026-12-27 10:00:05 UTC (exchange time; another answer of this freeze named it, and the clear ends that wait too)\n"),
              std::string::npos);
    r.frozen_at_exchange_ms = 0;
    EXPECT_NE(fc::request_text(r).find("frozen_at=unknown (recorded without exchange time)\n"), std::string::npos);
}

TEST_F(OwnerFreezeClearTest, OnlyTheEnrolledKeysSignatureOfExactlyThisTextCounts) {
    prepare();
    const auto signature = owner_.sign(text_);
    expect_refused(Status::BadSignature, text_, OwnerKey{}.sign(text_));
    expect_refused(Status::BadSignature, text_, owner_.sign(text_ + " "));
    expect_refused(Status::BadSignature, text_, {});
    expect_refused(Status::BadSignature, text_, std::span(signature).first(signature.size() - 1));
    auto damaged = signature;
    damaged.back() ^= std::byte{1};
    expect_refused(Status::BadSignature, text_, damaged);
    fc::Request other_nonce = request_;
    ++other_nonce.nonce;
    expect_refused(Status::BadSignature, fc::request_text(other_nonce), signature);
}

// Each text is signed by the right key, so only the check that is named can refuse it.
TEST_F(OwnerFreezeClearTest, ASignedRequestForSomethingElseIsRefused) {
    prepare();
    auto changed = [this](auto change) {
        fc::Request r = request_;
        change(r);
        return r;
    };
    expect_refused_when_signed(Status::OtherStore, changed([](auto& r) { ++r.store.store_uuid_lo; }));
    expect_refused_when_signed(Status::OtherStore, changed([](auto& r) { ++r.store.account_uid; }));
    expect_refused_when_signed(Status::OtherStore, changed([](auto& r) { r.store.environment = StoreEnvironment::Production; }));
    expect_refused_when_signed(Status::OtherOwnerKey, changed([](auto& r) { ++r.owner_key_id; }));
    expect_refused_when_signed(Status::OtherFreeze, changed([](auto& r) { r.freeze_epoch = 2; }));
    expect_refused_when_signed(Status::LogChanged, changed([](auto& r) { --r.tip_sequence; }));
    expect_refused_when_signed(Status::LogChanged, changed([](auto& r) { r.tip_mac[0] = r.tip_mac[0] == '0' ? '1' : '0'; }));
    expect_refused_when_signed(Status::NotARequest, changed([](auto& r) { r.frozen_at_exchange_ms += 1'000; }));
    expect_refused_when_signed(Status::NotARequest, changed([](auto& r) { r.timed_end_exchange_ms = kNow; }));
    expect_refused_when_signed(Status::NotARequest, changed([](auto& r) { r.timed_wait_ms = 1; }));
    expect_refused_when_signed(Status::NotARequest, changed([](auto& r) { r.expires_at_local_ms += 1; }));
    expect_refused_when_signed(Status::NotARequest, changed([](auto& r) { r.nonce = 0; }));

    std::string crlf = text_;
    crlf.insert(crlf.find('\n'), "\r");
    for (const std::string& text : {crlf, text_ + "note=x\n", text_.substr(0, text_.size() - 1), std::string{}, std::string("\n")}) {
        expect_refused(Status::NotARequest, text, owner_.sign(text));
    }
}

TEST_F(OwnerFreezeClearTest, ARequestDoesNotOutliveAChangeOfTheLogOrItsHour) {
    prepare();
    const auto signature = owner_.sign(text_);
    expect_refused(Status::BadClock, text_, signature, 0);
    expect_refused(Status::FromTheFuture, text_, signature, kNow - 1);
    expect_refused(Status::Expired, text_, signature, kNow + fc::kRequestLifeMs);

    // Any record will do: here the same freeze, answered once more.
    store_.with_control_log([](ControlPlaneLogSink& log) {
        RateLimitFreezePayload event = log.active_freeze().folded;
        ASSERT_TRUE(log.append_rate_freeze(event, FrameTimeKind::ServerCorrectedUtc).acked());
    });
    expect_refused(Status::LogChanged, text_, signature, kNow + 1);

    ASSERT_EQ(store_.request(request_), Status::Done);
    text_ = fc::request_text(request_);
    EXPECT_EQ(store_.clear(text_, owner_.sign(text_), kNow + fc::kRequestLifeMs - 1), Status::Done) << "a new request, up to its last millisecond";
}

// A 429 with an end and a wait, made permanent by a 418 without one: one freeze, and the Owner is shown what else ends with it.
TEST_F(OwnerFreezeClearTest, TheTimedPartOfAPermanentFreezeIsShownAndEndsWithIt) {
    store_.enroll(owner_);
    store_.with_control_log([](ControlPlaneLogSink& log) {
        RateLimitFreezePayload event{};
        event.freeze_epoch = 1;
        event.source = kFreezeSourceTimed429;
        event.deadline_utc_ms = kNow + 1'000'000;
        event.conservative_wait_ms = 420'000;
        event.wait_generation = 1;
        ASSERT_TRUE(log.append_rate_freeze(event, FrameTimeKind::ServerCorrectedUtc).acked());
        event.source = kFreezeSourcePermanent;
        event.conservative_wait_ms = 0;
        ASSERT_TRUE(log.append_rate_freeze(event, FrameTimeKind::ServerCorrectedUtc).acked());
    });
    ASSERT_EQ(store_.request(request_), Status::Done);
    EXPECT_EQ(request_.timed_end_exchange_ms, kNow + 1'000'000);
    EXPECT_EQ(request_.timed_wait_ms, 420'000);
    text_ = fc::request_text(request_);
    EXPECT_EQ(store_.clear(text_, owner_.sign(text_)), Status::Done);
    EXPECT_EQ(store_.restored(), RateFreezeRestore::NoFreeze);
}

TEST_F(OwnerFreezeClearTest, ARequestOfAnotherStoreWithTheSameOwnerKeyIsRefused) {
    prepare();
    Store other(std::byte{0x21});
    other.freeze(1, kFreezeSourcePermanent);
    other.enroll(owner_);
    fc::Request of_other{};
    ASSERT_EQ(other.request(of_other), Status::Done);
    expect_refused_when_signed(Status::OtherStore, of_other);
}

TEST_F(OwnerFreezeClearTest, NothingButOnePermanentFreezeCanBeCleared) {
    store_.enroll(owner_);
    fc::Request r{};
    EXPECT_EQ(store_.request(r), Status::NoFreeze);

    // Even a request that somebody writes by hand and the Owner signs.
    const auto signed_by_hand = [this](std::uint32_t epoch) {
        fc::Request by_hand{};
        store_.with_control_log([&](ControlPlaneLogSink& log) {
            by_hand.tip_sequence = log.tip()->sequence;
            by_hand.tip_mac = fc::hex(log.tip()->mac);
            by_hand.frozen_at_exchange_ms = log.active_freeze().folded.recorded_utc_ms;
        });
        fc::FreezeClearStore store;
        EXPECT_EQ(fc::open(store_.files(), StoreEnvironment::Testnet, store), Status::Done);
        by_hand.store = fc::scope_of(store);
        by_hand.owner_key_id = kOwnerKeyId;
        by_hand.freeze_epoch = epoch;
        by_hand.nonce = 1;
        by_hand.requested_at_local_ms = kNow;
        by_hand.expires_at_local_ms = kNow + fc::kRequestLifeMs;
        return fc::request_text(by_hand);
    };
    const auto expect_nothing_cleared = [&](Status expected, std::uint32_t epoch) {
        EXPECT_EQ(store_.request(r), expected);
        const std::string text = signed_by_hand(epoch);
        const std::string before = store_.control_bytes();
        EXPECT_EQ(store_.clear(text, owner_.sign(text)), expected);
        EXPECT_EQ(store_.control_bytes(), before);
    };
    expect_nothing_cleared(Status::NoFreeze, 1);
    store_.freeze(1, kFreezeSourceTimed418, kNow + 1'000'000);
    expect_nothing_cleared(Status::NotPermanent, 1);
    store_.freeze(2, kFreezeSourcePermanent);  // the timed one is still uncleared: a log this code base does not write
    expect_nothing_cleared(Status::SeveralEpochs, 2);
    expect_nothing_cleared(Status::SeveralEpochs, 1);

    Store broken(std::byte{0x21});
    broken.enroll(owner_);
    broken.freeze(1, 7);
    EXPECT_EQ(broken.request(r), Status::NotUnderstood);
}

TEST_F(OwnerFreezeClearTest, TheKeyHasToBeEnrolledForThisPurpose) {
    store_.freeze(1, kFreezeSourcePermanent);
    fc::Request r{};
    EXPECT_EQ(store_.request(r), Status::NoOwnerKey);

    const std::string der = store_.dir_.file("owner.der");
    write_file(der, owner_.public_der());
    ASSERT_EQ(spot_cancel_control::enroll(store_.files(), StoreEnvironment::Testnet, kOwnerKeyId, der), ExportStatus::Ok);
    EXPECT_EQ(store_.request(r), Status::NoOwnerKey);
    const std::string log = store_.files().log;
    fs::copy_file(spot_cancel_control::enrollment_path(log), fc::enrollment_path(log));
    EXPECT_EQ(store_.request(r), Status::NoOwnerKey) << "not even under the right name";
    fs::remove(fc::enrollment_path(log));

    store_.enroll(owner_);
    EXPECT_EQ(store_.request(r), Status::Done);
    EXPECT_NE(fc::enroll(store_.files(), StoreEnvironment::Testnet, kOwnerKeyId + 1, der), ExportStatus::Ok) << "an enrolled key is not replaced";
    EXPECT_NE(fc::enroll(store_.files(), StoreEnvironment::Production, kOwnerKeyId, der), ExportStatus::Ok);
}

TEST_F(OwnerFreezeClearTest, TheToolAndARunningHarnessExcludeEachOther) {
    prepare();
    store_.with_control_log([this](ControlPlaneLogSink&) {
        fc::Request r{};
        EXPECT_EQ(store_.request(r), Status::StoreNotOpened);
        EXPECT_EQ(store_.clear(text_, owner_.sign(text_)), Status::StoreNotOpened);
    });
    {
        fc::FreezeClearStore held;
        ASSERT_EQ(fc::open(store_.files(), StoreEnvironment::Testnet, held), Status::Done);
        EXPECT_FALSE(spot_owner_key_store::open_existing_store(store_.files(), StoreEnvironment::Testnet).sink);
        EXPECT_EQ(open_store_control_log(store_.files().log, *held.order.keys, kKeyId).status, ControlLogOpenStatus::Unavailable);
    }
    // Somebody with the control-plane log alone.
    std::array<std::byte, kKekSize> kek{};
    KeyRing keys(kek);
    ControlPlaneLogSink holder(store_.control_path(), keys, kKeyId);
    fc::FreezeClearStore refused;
    EXPECT_EQ(fc::open(store_.files(), StoreEnvironment::Testnet, refused), Status::ControlLogNotOpened);
    EXPECT_EQ(refused.control.status, ControlLogOpenStatus::Unavailable);
}

// The clear reaches the file but its anchor cannot be written: not "done". The next open decides, and here the record is whole.
TEST_F(OwnerFreezeClearTest, AClearTheLogDoesNotAcknowledgeIsNotReportedAsDone) {
    prepare();
    const fs::path in_the_way = store_.control_path() + ".cp.tip.tmp";
    fs::create_directory(in_the_way);
    EXPECT_EQ(store_.clear(text_, owner_.sign(text_)), Status::OutcomeUnknown);
    fs::remove(in_the_way);
    fc::Request r{};
    EXPECT_EQ(store_.request(r), Status::NoFreeze);
}

}  // namespace
