// SPDX-License-Identifier: proprietary
// D5 R6: create a standalone, synthetic Testnet store at the Prepared boundary.
// --cancel-prepared leaves a drill store as a process that stopped between recording a cancel and sending the DELETE.
#include <hengyuan/control_plane_log_sink.hpp>
#include <hengyuan/durable_audit_export.hpp>
#include <hengyuan/spot_cancel_control.hpp>
#include <hengyuan/store_binding_writer.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace {

constexpr std::uint32_t kDrillKeyId = 1;
constexpr std::string_view kDrillSymbol = "BTCUSDT";
constexpr std::uint32_t kDrillSymbolId = 0;
constexpr std::int64_t kMinDrillTimeMs = 1'577'836'800'000;  // 2020-01-01 UTC
constexpr std::int64_t kMaxDrillTimeMs = 4'102'444'800'000;  // 2100-01-01 UTC

void usage(std::FILE* out) {
    std::fputs("Usage: hy_r6_prepare_drill --output-dir <new-directory> --uid <Testnet-account-uid> [--empty]\n"
               "Creates a synthetic Prepared BTCUSDT order and local keys for the R6 Testnet drill.\n"
               "Use --empty to create a bound store without a synthetic order.\n"
               "\n"
               "       hy_r6_prepare_drill --cancel-prepared <drill-directory> --uid <Testnet-account-uid> "
               "--coid <clientOrderId> --scales <price> <qty> <quote>\n"
               "Drill only: records a cancel for a working BTCUSDT order in an existing Testnet drill store and sends no DELETE.\n"
               "The scales are the BTCUSDT decimal places (0..18).\n"
               "\n"
               "Use a private parent directory. No credentials or exchange connection are used.\n", out);
}

int failure(const char* message) {
    std::fprintf(stderr, "ERROR: %s\n", message);
    return 1;
}

bool write_file(const std::string& path, std::string_view bytes) {
    hy::ExclusiveOutputFile file;
    return file.create(path) == hy::ExclusiveOutputFile::OpenStatus::Ok &&
           file.write(bytes) && file.commit();
}

bool write_bytes(const std::string& path, std::span<const std::byte> bytes) {
    return write_file(path, {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
}

std::int64_t wall_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

bool parse_scale(std::string_view text, std::uint8_t& scale) {
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, scale);
    return parsed.ec == std::errc{} && parsed.ptr == end && scale <= 18;
}

// Every refusal returns before the one append, so a refused run records nothing.
int prepare_unsent_cancel(const std::filesystem::path& directory, std::uint64_t uid, std::string_view coid,
                          const hy::SymbolRules& rules) {
    namespace control = hy::spot_cancel_control;
    const auto now_ms = wall_now_ms();
    if (now_ms < kMinDrillTimeMs || now_ms > kMaxDrillTimeMs) {
        return failure("Set the system clock to the current time before preparing the cancel.");
    }
    const control::StoreFiles files{(directory / "audit.log").string(), kDrillKeyId,
                                    (directory / "operator.kek").string(), (directory / "audit.keys").string()};
    const auto store = control::open_existing_store(files, hy::StoreEnvironment::Testnet);
    if (!store.sink) return failure("Could not open and recover a Testnet-bound drill store in that directory.");
    if (store.sink->read_binding().binding.account_uid != uid) {
        return failure("The store is bound to a different account uid.");
    }
    const auto checkpoints = store.sink->recovered_checkpoints();
    const auto found = std::find_if(checkpoints.begin(), checkpoints.end(),
                                    [coid](const auto& cp) { return cp.client_order_id.view() == coid; });
    if (found == checkpoints.end()) return failure("The store holds no unresolved order with that clientOrderId.");
    if (found->pending_cancel.present()) return failure("A cancel is already pending for that order.");
    if (found->mode != hy::ExecutionMode::Live || found->symbol_id != kDrillSymbolId ||
        !hy::cancel_prepared::working(found->resulting_state) || found->exchange_order_id <= 0 ||
        found->exchange_order_id_conflict) {
        return failure("That order is not a Live BTCUSDT order working on the exchange "
                       "(Accepted or PartialFill with one exchange order id).");
    }
    const auto exchange_order_id = found->exchange_order_id;
    const auto alias = control::new_cancel_alias();
    if (!alias) return failure("Could not generate a cancel alias.");
    if (!store.sink->append_cancel_prepared(coid, *alias, rules, now_ms).acked()) {
        return failure("The cancel preparation was not acknowledged.");
    }
    std::printf("Cancel prepared. No DELETE was sent.\ncoid=%.*s\norderId=%lld\nalias=%s\n",
                static_cast<int>(coid.size()), coid.data(), static_cast<long long>(exchange_order_id), alias->id);
    return 0;
}

int create_drill(const std::filesystem::path& directory, std::uint64_t uid, bool empty) {
    const auto now_ms = wall_now_ms();
    if (now_ms < kMinDrillTimeMs + 1'000 || now_ms > kMaxDrillTimeMs) {
        return failure("Set the system clock to the current time before creating the drill.");
    }

    if (!std::filesystem::create_directory(directory)) {
        return failure("The output directory already exists. Choose a new directory.");
    }
#ifndef _WIN32
    std::filesystem::permissions(directory, std::filesystem::perms::owner_all);
#endif
    const auto audit_path = (directory / "audit.log").string();
    const auto control_path = (directory / "control.log").string();
    const auto kek_path = (directory / "operator.kek").string();
    const auto key_path = (directory / "audit.keys").string();

    auto ring = [&]() -> std::unique_ptr<hy::KeyRing> {
        std::array<std::byte, hy::kKekSize> kek{};
        hy::ScopedSecureWipe wipe_kek(kek);
        std::array<std::byte, 32> key{};
        hy::ScopedSecureWipe wipe_key(key);
        if (!hy::detail::fill_random_bytes(kek) || !hy::detail::fill_random_bytes(key)) return {};

        auto keys = std::make_unique<hy::KeyRing>(kek);
        hy::WrappedKeyRecord record{};
        if (keys->add_key(kDrillKeyId, key, record) != hy::KeyRingAddStatus::Ok) return {};
        const auto encoded = hy::encode_audit_key_file(std::span(&record, 1));
        if (encoded.empty() || !write_bytes(kek_path, kek) || !write_bytes(key_path, encoded)) return {};
        return keys;
    }();
    if (!ring) return failure("Could not create local drill keys.");

    std::uint32_t sequence{};
    if (!hy::detail::fill_random_bytes(std::as_writable_bytes(std::span(&sequence, 1)))) {
        return failure("Could not generate a drill order ID.");
    }
    const auto coid = hy::make_client_order_id(now_ms, sequence, kDrillSymbolId);
    {
        auto audit = std::make_unique<hy::DurableAuditSink>(audit_path, *ring, kDrillKeyId);
        auto control = std::make_unique<hy::ControlPlaneLogSink>(control_path, *ring, kDrillKeyId);
        if (!audit->is_open() || audit->fenced() || !control->is_open() || control->fenced()) {
            return failure("Could not open both drill logs.");
        }
        if (hy::ensure_store_binding(*audit, audit_path, *ring, hy::StoreEnvironment::Testnet, uid, now_ms) !=
            hy::EnsureBindingStatus::BoundNew) {
            return failure("Could not bind the new drill store to the Testnet account.");
        }

        hy::SymbolRules rules{};
        kDrillSymbol.copy(rules.symbol, kDrillSymbol.size());
        rules.is_trading = true;
        rules.rules_version = 1;
        hy::SymbolRegistrySnapshotPayload snapshot{};
        snapshot.timestamp_ms = now_ms - 1'000;
        snapshot.rules_version = rules.rules_version;
        snapshot.symbol_count = 1;
        if (!control->append_snapshot(snapshot, std::span(&rules, 1)).acked()) {
            return failure("The symbol snapshot was not acknowledged.");
        }

        if (empty) {
            std::puts("Empty Testnet store created. audit_key_id=1 control_key_id=1");
            return 0;
        }
        hy::AuditRecord order{};
        order.timestamp_ms = now_ms;
        // The resolver treats this as a possible exchange order. Storage and network
        // environments are independent of the order-event mode.
        order.mode = hy::ExecutionMode::Live;
        order.symbol_id = kDrillSymbolId;
        order.price_ticks = 500'000;
        order.qty_ticks = 100;
        order.side = hy::OrderSide::Buy;
        order.set_client_order_id(coid.view());
        order.event_type = hy::AuditEventType::OrderIntentCreated;
        order.resulting_state = hy::OrderState::Intent;
        if (!audit->append_durable(order, now_ms).acked()) return failure("Intent was not acknowledged.");

        order.event_type = hy::AuditEventType::OrderSubmitPrepared;
        order.resulting_state = hy::OrderState::Submitting;
        if (!audit->append_durable(order, now_ms).acked()) return failure("Prepared was not acknowledged.");
    }

    const std::string report = "R6 synthetic Testnet drill. No order was sent.\ncoid=" + std::string(coid.view()) + "\n";
    if (!write_file((directory / "r6-drill.txt").string(), report)) {
        return failure("Could not write the drill completion record.");
    }
    std::fputs(report.c_str(), stdout);
    std::printf("audit_key_id=%u control_key_id=%u\n", kDrillKeyId, kDrillKeyId);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        usage(stdout);
        return 0;
    }
    const std::string_view command = argc > 1 ? argv[1] : "";
    const bool empty = argc == 6 && std::string_view(argv[5]) == "--empty";
    const bool create = command == "--output-dir" && (argc == 5 || empty);
    const bool cancel = command == "--cancel-prepared" && argc == 11 && std::string_view(argv[5]) == "--coid" &&
                        std::string_view(argv[7]) == "--scales";
    if ((!create && !cancel) || argv[2][0] == '\0' || std::string_view(argv[3]) != "--uid") {
        usage(stderr);
        return 2;
    }
    const std::string_view uid_text(argv[4]);
    std::uint64_t uid{};
    const auto end = uid_text.data() + uid_text.size();
    const auto parsed = std::from_chars(uid_text.data(), end, uid);
    if (parsed.ec != std::errc{} || parsed.ptr != end || uid == 0) {
        std::fputs("ERROR: --uid must be a nonzero decimal Testnet account UID.\n", stderr);
        return 2;
    }
    hy::SymbolRules rules{};
    if (cancel) {
        kDrillSymbol.copy(rules.symbol, kDrillSymbol.size());
        if (!parse_scale(argv[8], rules.price_scale) || !parse_scale(argv[9], rules.qty_scale) ||
            !parse_scale(argv[10], rules.quote_scale)) {
            std::fputs("ERROR: --scales must be three decimal integers from 0 to 18: price, qty, quote.\n", stderr);
            return 2;
        }
    }
    try {
        if (cancel) return prepare_unsent_cancel(argv[2], uid, argv[6], rules);
        return create_drill(argv[2], uid, empty);
    } catch (const std::exception& e) {
        return failure(e.what());
    }
}
