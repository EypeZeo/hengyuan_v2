// SPDX-License-Identifier: proprietary
//
// Latency probe for the durable order audit chain (audit P2-004, the segment "budget"). It is a measuring tool, not a test: it prints numbers and
// asserts nothing about how large they are. Whether a number is acceptable is the owner's call.
//
// Every frame of the order path is one DurableAuditSink::append_durable() call: the frame is appended to the log and fsynced, then the tip anchor is
// replaced (temporary file, fsync, rename, directory fsync). The spot ledger's anchors were the same pattern and were most of its append cost
// (spot_ledger_append_latency_probe); this says what they cost here, on the real DurableAuditSink with its real durable writes, in microseconds:
//   intent_us / submitted_us / accepted_us / filled_us   one whole append_durable() call of that frame (the four frames of a filled order)
//   order_us                                             the four calls of one order added up: what an order costs on the audit chain
//   sink_open_us                                         constructing a sink over a fresh store (lock, recovery scan of an empty log, store identity)
// Each scratch store is fresh (its own files). Latencies are exact (sorted samples).
//
// append_cancel_prepared() and the scope-control frames are not driven here: they need a recovered working order and a signed grant, and they end in
// the same append_impl() (log append, then tip anchor) as the four frames above, so their cost is the same two durable writes.
//
// With the extra argument `primitives` it also measures the pieces one append is made of, one at a time on the real DurableLogStore, next to the
// in-place two-slot anchor file the spot ledger uses (DurableAnchorFile), so the saving a change would bring can be read off before it is designed:
//   wal_append_fsync_us         one frame appended to a log and fsynced
//   tip_anchor_replace_us       one write_tip_anchor(): temporary file, fsync, rename, directory fsync (what each audit frame pays after its append)
//   anchor_inplace_slot_us      one anchor record overwritten in place in a two-slot file, then flushed (fdatasync on Linux)
//   wal_plus_inplace_slot_us    a frame append and an in-place anchor back to back: what an audit frame would cost with that anchor
//   wal_plus_tip_replace_us     a frame append and a tip replacement back to back: what an audit frame costs today, measured on the pieces
//
// What it does NOT measure: the rest of the order path (risk checks, signing, the HTTP round trip), contention with another process on the same disk,
// or the control-plane and kill-switch stores. A number from here is an input to the budget, not the answer to any submit-path question.
//
// usage: audit_append_latency_probe <stores 1..50> <orders-per-store 1..200> <scratch-path-prefix> [primitives]
// <scratch-path-prefix> names files, not a directory: its parent directory must exist, and the probe refuses to start if any file with that prefix
// is already there. It removes what it created when it finishes. The sink uses a test key; nothing of a real store is touched.
#include <hengyuan/durable_anchor_file.hpp>
#include <hengyuan/durable_audit_sink.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::size_t kMaxStores = 50;
constexpr std::size_t kMaxOrdersPerStore = 200;

int fail(const char* reason) {
    std::fprintf(stderr, "%s\n", reason);
    return 1;
}

std::int64_t elapsed_ns(Clock::time_point from, Clock::time_point to) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(to - from).count();
}

double to_us(std::int64_t ns) { return static_cast<double>(ns) / 1000.0; }

std::int64_t nearest_rank(const std::vector<std::int64_t>& sorted, std::uint64_t permille) {
    if (sorted.empty()) return 0;
    std::size_t rank = (sorted.size() * static_cast<std::size_t>(permille) + 999U) / 1000U;
    if (rank == 0) rank = 1;
    return sorted[rank - 1];
}

void print_exact(const char* label, std::vector<std::int64_t>& samples) {
    std::sort(samples.begin(), samples.end());
    std::printf("%s: n=%zu min=%.1f p50=%.1f p95=%.1f p99=%.1f p999=%.1f max=%.1f\n", label, samples.size(),
                to_us(samples.empty() ? 0 : samples.front()), to_us(nearest_rank(samples, 500)),
                to_us(nearest_rank(samples, 950)), to_us(nearest_rank(samples, 990)),
                to_us(nearest_rank(samples, 999)), to_us(samples.empty() ? 0 : samples.back()));
}

bool parse_count(const char* text, std::size_t lo, std::size_t hi, std::size_t& out) {
    std::size_t value = 0;
    const std::string_view view{text};
    const auto [end, ec] = std::from_chars(view.data(), view.data() + view.size(), value);
    if (ec != std::errc{} || end != view.data() + view.size() || value < lo || value > hi) return false;
    out = value;
    return true;
}

constexpr std::uint32_t kSymbolId = 1;
constexpr std::int64_t kPriceTicks = 100;
constexpr std::int64_t kQtyTicks = 10;

hy::AuditRecord make_record(const std::string& coid, hy::AuditEventType type, hy::OrderState state, std::int64_t timestamp_ms) {
    hy::AuditRecord rec{};
    rec.timestamp_ms = timestamp_ms;
    rec.event_type = type;
    rec.mode = hy::ExecutionMode::Live;
    rec.symbol_id = kSymbolId;
    rec.set_client_order_id(coid.c_str());
    rec.price_ticks = kPriceTicks;
    rec.qty_ticks = kQtyTicks;
    rec.resulting_state = state;
    return rec;
}

template <typename Fn>
bool time_calls(std::size_t samples, std::vector<std::int64_t>& out, Fn&& fn) {
    out.reserve(samples);
    const std::size_t warmup = samples / 10 < 5 ? samples / 10 : 5;
    for (std::size_t i = 0; i < warmup + samples; ++i) {
        const auto t0 = Clock::now();
        if (!fn(i)) return false;
        const auto t1 = Clock::now();
        if (i >= warmup) out.push_back(elapsed_ns(t0, t1));
    }
    return true;
}

// One phase per primitive, each on its own scratch files under `<prefix>.prim.*` (swept by the cleanup like every other file with the prefix).
int run_primitives(const std::string& prefix, std::size_t samples) {
    std::array<std::byte, hy::kOrderEventFrameSize> frame{};
    for (std::size_t i = 0; i < frame.size(); ++i) frame[i] = static_cast<std::byte>(i * 7U + 1U);
    std::array<std::byte, hy::kTipAnchorSize> tip{};
    for (std::size_t i = 0; i < tip.size(); ++i) tip[i] = static_cast<std::byte>(i * 5U + 3U);

    hy::DurableLogStore wal(prefix + ".prim.wal", prefix + ".prim.wal.lock", prefix + ".prim.wal.tip");
    if (!wal.acquire_lock() || !wal.open_log()) return fail("The scratch log for the primitives could not be opened.");
    hy::DurableLogStore combined_log(prefix + ".prim.comb", prefix + ".prim.comb.lock", prefix + ".prim.comb.tip");
    if (!combined_log.acquire_lock() || !combined_log.open_log()) return fail("The scratch combined log could not be opened.");
    hy::DurableLogStore inplace_log(prefix + ".prim.inpl", prefix + ".prim.inpl.lock", prefix + ".prim.inpl.tip");
    if (!inplace_log.acquire_lock() || !inplace_log.open_log()) return fail("The scratch in-place log could not be opened.");
    hy::DurableAnchorFile slots(prefix + ".prim.slots");
    if (!slots.create_with(tip)) return fail("The scratch slot file could not be created.");

    std::vector<std::int64_t> wal_ns, tip_ns, slot_ns, inplace_ns, combined_ns;
    if (!time_calls(samples, wal_ns, [&](std::size_t) { return wal.append_and_fsync(frame); })) return fail("A scratch frame append failed.");
    if (!time_calls(samples, tip_ns, [&](std::size_t) { return wal.write_tip_anchor(tip); })) return fail("A scratch tip anchor write failed.");
    if (!time_calls(samples, slot_ns, [&](std::size_t i) { return slots.write_slot(i % 2, tip); })) return fail("A scratch slot write failed.");
    if (!time_calls(samples, inplace_ns, [&](std::size_t i) { return inplace_log.append_and_fsync(frame) && slots.write_slot(i % 2, tip); })) {
        return fail("A scratch append plus slot write failed.");
    }
    if (!time_calls(samples, combined_ns, [&](std::size_t) { return combined_log.append_and_fsync(frame) && combined_log.write_tip_anchor(tip); })) {
        return fail("A scratch append plus tip replacement failed.");
    }

    std::printf("primitives (each n=%zu)\n", samples);
    print_exact("wal_append_fsync_us", wal_ns);
    print_exact("tip_anchor_replace_us", tip_ns);
    print_exact("anchor_inplace_slot_us", slot_ns);
    print_exact("wal_plus_inplace_slot_us", inplace_ns);
    print_exact("wal_plus_tip_replace_us", combined_ns);
    return 0;
}

// Removes every file the probe's stores created when it goes out of scope. The prefix was fresh when the probe started (nothing with it existed), so
// whatever carries it now was made here. Declared before the stores so that it runs after they are gone (an open file cannot be removed on Windows).
class ScratchCleanup {
public:
    explicit ScratchCleanup(std::filesystem::path prefix) : prefix_(std::move(prefix)) {}
    ScratchCleanup(const ScratchCleanup&) = delete;
    ScratchCleanup& operator=(const ScratchCleanup&) = delete;
    ~ScratchCleanup() {
        std::error_code ec;
        const auto parent = prefix_.parent_path().empty() ? std::filesystem::path{"."} : prefix_.parent_path();
        const std::string stem = prefix_.filename().string();
        std::vector<std::filesystem::path> found;
        for (const auto& entry : std::filesystem::directory_iterator(parent, ec)) {
            if (entry.path().filename().string().rfind(stem, 0) == 0) found.push_back(entry.path());
        }
        for (const auto& path : found) std::filesystem::remove(path, ec);
    }

private:
    std::filesystem::path prefix_;
};

bool prefix_is_fresh(const std::filesystem::path& prefix, bool& inspected) {
    std::error_code ec;
    const auto parent = prefix.parent_path().empty() ? std::filesystem::path{"."} : prefix.parent_path();
    const std::string stem = prefix.filename().string();
    inspected = false;
    if (stem.empty()) return false;
    for (const auto& entry : std::filesystem::directory_iterator(parent, ec)) {
        if (entry.path().filename().string().rfind(stem, 0) == 0) {
            inspected = true;
            return false;
        }
    }
    if (ec) return false;
    inspected = true;
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 4 && argc != 5) {
        return fail("Usage: audit_append_latency_probe <stores 1..50> <orders-per-store 1..200> <scratch-path-prefix> [primitives]");
    }
    const bool with_primitives = argc == 5;
    if (with_primitives && std::string_view{argv[4]} != "primitives") return fail("The fourth argument can only be 'primitives'.");
    std::size_t stores = 0;
    std::size_t orders = 0;
    if (!parse_count(argv[1], 1, kMaxStores, stores)) return fail("stores must be an integer in 1..50.");
    if (!parse_count(argv[2], 1, kMaxOrdersPerStore, orders)) return fail("orders-per-store must be an integer in 1..200.");

    const std::filesystem::path prefix{argv[3]};
    bool inspected = false;
    if (!prefix_is_fresh(prefix, inspected)) {
        return fail(inspected ? "A file with the scratch prefix already exists; pass a fresh prefix."
                              : "Cannot inspect the scratch prefix (its parent directory must exist).");
    }
    const ScratchCleanup cleanup{prefix};

    std::array<std::byte, hy::kKekSize> kek{};
    for (std::size_t i = 0; i < kek.size(); ++i) kek[i] = static_cast<std::byte>(0x20 + i);
    hy::KeyRing keys{kek};
    std::array<std::byte, hy::kKeyBlockSize> key{};
    for (std::size_t i = 0; i < key.size(); ++i) key[i] = static_cast<std::byte>(0x41 + i);
    hy::WrappedKeyRecord wrapped{};
    if (keys.add_key(1, key, wrapped) != hy::KeyRingAddStatus::Ok) return fail("Test key initialization failed.");

    std::vector<std::int64_t> intent_ns, submitted_ns, accepted_ns, filled_ns, order_ns, open_ns;
    intent_ns.reserve(stores * orders);
    submitted_ns.reserve(stores * orders);
    accepted_ns.reserve(stores * orders);
    filled_ns.reserve(stores * orders);
    order_ns.reserve(stores * orders);
    open_ns.reserve(stores);

    for (std::size_t s = 0; s < stores; ++s) {
        const std::string path = std::string{argv[3]} + ".s" + std::to_string(s) + ".log";
        const auto o0 = Clock::now();
        hy::DurableAuditSink sink(path, keys, 1);
        const auto o1 = Clock::now();
        if (!sink.is_open() || sink.recovery_status() != hy::RecoveryScanStatus::Clean || sink.fenced()) {
            return fail("A scratch audit sink did not open clean.");
        }
        open_ns.push_back(elapsed_ns(o0, o1));

        for (std::size_t i = 0; i < orders; ++i) {
            const std::string coid = "HY-P" + std::to_string(i);
            const std::int64_t exchange_id = 5000 + static_cast<std::int64_t>(i);
            const std::int64_t now_ms = 1'700'000'000'000 + static_cast<std::int64_t>(i) * 10;
            std::array<std::int64_t, 4> cost{};

            auto intent = make_record(coid, hy::AuditEventType::OrderIntentCreated, hy::OrderState::Intent, now_ms);
            auto submitted = make_record(coid, hy::AuditEventType::OrderSubmitted, hy::OrderState::Submitting, now_ms + 1);
            auto accepted = make_record(coid, hy::AuditEventType::OrderAccepted, hy::OrderState::Accepted, now_ms + 2);
            accepted.exchange_order_id = exchange_id;
            auto filled = make_record(coid, hy::AuditEventType::OrderReconciled, hy::OrderState::Filled, now_ms + 3);
            filled.exchange_order_id = exchange_id;
            filled.filled_qty_ticks = kQtyTicks;
            filled.avg_fill_price_ticks = kPriceTicks;

            const std::array<const hy::AuditRecord*, 4> frames{&intent, &submitted, &accepted, &filled};
            for (std::size_t f = 0; f < frames.size(); ++f) {
                const auto a0 = Clock::now();
                const auto result = sink.append_durable(*frames[f], frames[f]->timestamp_ms);
                const auto a1 = Clock::now();
                if (!result.acked()) return fail("An audit frame was not acknowledged.");
                cost[f] = elapsed_ns(a0, a1);
            }
            intent_ns.push_back(cost[0]);
            submitted_ns.push_back(cost[1]);
            accepted_ns.push_back(cost[2]);
            filled_ns.push_back(cost[3]);
            order_ns.push_back(cost[0] + cost[1] + cost[2] + cost[3]);
        }
    }

    std::printf("stores=%zu orders_per_store=%zu frames_per_order=4\n", stores, orders);
    print_exact("intent_us", intent_ns);
    print_exact("submitted_us", submitted_ns);
    print_exact("accepted_us", accepted_ns);
    print_exact("filled_us", filled_ns);
    print_exact("order_us", order_ns);
    print_exact("sink_open_us", open_ns);
    if (with_primitives) return run_primitives(std::string{argv[3]}, stores * orders * 4);
    return 0;
}
