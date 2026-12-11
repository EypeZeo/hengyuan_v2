// SPDX-License-Identifier: proprietary
//
// Latency probe for the durable spot ledger (LEDGER-01, the number P2-004's budget still needs). It is a measuring tool, not a test: it prints
// numbers and asserts nothing about how large they are. Whether a number is acceptable is the owner's call.
//
// The feeder appends every fill on the thread that drains the user-data stream, and that append is synchronous (it returns after the frame is durable).
// What it measures, on the real DurableSpotLedgerStore with its real durable writes, in microseconds:
//   append_us             one whole append_execution() call (check, durable write, projection), over every fill of every scratch store
//   append_after_rotation one such call in the epoch a rotation just opened (a fresh WAL and checkpoint)
//   rotate_epoch_us       one whole rotate_epoch(): the seed file, the new epoch's files, with two orders carried live
//   opening_us            one record_opening_snapshot() (a tip-anchor write)
// Each scratch store is fresh (its own files); the numbers of one store do not include another's. Latencies are exact (sorted samples).
//
// With the extra argument `primitives` it also measures the pieces one append is made of, one at a time on the real DurableLogStore, next to two
// prototypes (not production code) that say what a cheaper anchor could cost, so a change to the append can be judged before it is designed:
//   wal_append_fsync_us         one frame appended to a log and fsynced (the part no design can drop)
//   tip_anchor_replace_us       one write_tip_anchor(): temporary file, fsync, rename, directory fsync (what the WAL tip and the checkpoint each cost now)
//   anchor_inplace_slot_us      one anchor record overwritten in place in a preallocated two-slot file, then flushed (fdatasync on Linux)
//   wal_plus_inplace_slot_us    a frame append and an in-place anchor back to back: what an append would cost with one anchor written that way
//   wal_append_8_frames_us      eight frames in one append and one fsync: what a group commit pays for a burst of eight
//
// What it does NOT measure: the rest of the drain (parsing, the other taps), contention with another process on the same disk, or the end-to-end
// latency of a submit path. A number from here is an input to the budget, not the answer to "may the ledger sit on the real submit path".
//
// usage: spot_ledger_append_latency_probe <stores 1..50> <fills-per-store 1..200> <scratch-path-prefix> [primitives]
// <scratch-path-prefix> names files, not a directory: its parent directory must exist, and the probe refuses to start if any file with that prefix
// is already there. It removes what it created when it finishes. The ledger uses a test key and a scratch account; nothing of a real store is touched.
#include <hengyuan/account_truth.hpp>
#include <hengyuan/durable_spot_ledger.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <span>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::size_t kMaxStores = 50;
constexpr std::size_t kMaxFillsPerStore = 200;
constexpr std::int64_t kOne = 100'000'000;
constexpr std::size_t kOrdersPerStore = 8;  // fills are spread over this many orders, each one cumulative fill after another
constexpr std::uint64_t kScratchAccountUid = 41;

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

// One buy fill of an order: +1 BTC, -100 USDT, a small BNB commission (the figures the ledger tests use). `nth` is the order's own fill number.
hy::CanonicalSpotExecution make_fill(std::int64_t order_id, std::int64_t trade_id, std::int64_t nth) {
    hy::CanonicalSpotExecution e{};
    e.event_time_ms = 1'700'000'000'000 + trade_id;
    e.trade_id = trade_id;
    e.exchange_order_id = order_id;
    e.side = hy::OrderSide::Buy;
    e.price_scale = 2;
    e.qty_scale = 3;
    e.quote_scale = 4;
    e.commission_scale = 8;
    e.last_price_ticks = 10'000;
    e.last_fill_qty_ticks = 1'000;
    e.cumulative_filled_qty_ticks = 1'000 * nth;
    e.last_quote_qty_ticks = 1'000'000;
    e.cumulative_quote_qty_ticks = 1'000'000 * nth;
    e.commission_ticks = 100;
    e.client_order_id = hy::make_client_order_id(1'700'000'000'000, static_cast<std::uint32_t>(order_id % 60'000), 0);
    std::memcpy(e.symbol, "BTCUSDT", 8);
    std::memcpy(e.base_asset, "BTC", 4);
    std::memcpy(e.quote_asset, "USDT", 5);
    std::memcpy(e.commission_asset, "BNB", 4);
    return e;
}

bool make_opening(hy::AccountSnapshot& out) {
    const std::array<hy::AssetBalanceInput, 3> assets{{{"USDT", 10'000 * kOne, 0}, {"BNB", kOne, 0}, {"BTC", 0, 0}}};
    return hy::make_account_snapshot(1'000, true, assets, out) == hy::AccountSnapshotError::None;
}

// A prototype, only for measuring: two anchor slots in a preallocated file, one overwritten in place per call and then flushed. Not used by the ledger.
class InPlaceSlotFile {
public:
    static constexpr std::size_t kSlotStride = 512;  // one disk sector each, so a torn write can only reach the slot being written

    InPlaceSlotFile() = default;
    InPlaceSlotFile(const InPlaceSlotFile&) = delete;
    InPlaceSlotFile& operator=(const InPlaceSlotFile&) = delete;

#if defined(_WIN32)
    ~InPlaceSlotFile() {
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
    }
    bool open(const std::string& path) {
        handle_ = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle_ == INVALID_HANDLE_VALUE) return false;
        const std::array<std::byte, 2 * kSlotStride> zeros{};
        DWORD written = 0;
        return WriteFile(handle_, zeros.data(), static_cast<DWORD>(zeros.size()), &written, nullptr) != 0 && written == zeros.size() &&
               FlushFileBuffers(handle_) != 0;
    }
    bool write_slot(std::size_t slot, std::span<const std::byte> record) {
        LARGE_INTEGER pos{};
        pos.QuadPart = static_cast<LONGLONG>(slot * kSlotStride);
        if (!SetFilePointerEx(handle_, pos, nullptr, FILE_BEGIN)) return false;
        DWORD written = 0;
        return WriteFile(handle_, record.data(), static_cast<DWORD>(record.size()), &written, nullptr) != 0 && written == record.size() &&
               FlushFileBuffers(handle_) != 0;
    }

private:
    HANDLE handle_{INVALID_HANDLE_VALUE};
#else
    ~InPlaceSlotFile() {
        if (fd_ >= 0) ::close(fd_);
    }
    bool open(const std::string& path) {
        fd_ = ::open(path.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
        if (fd_ < 0) return false;
        const std::array<std::byte, 2 * kSlotStride> zeros{};
        return ::write(fd_, zeros.data(), zeros.size()) == static_cast<ssize_t>(zeros.size()) && ::fsync(fd_) == 0;
    }
    bool write_slot(std::size_t slot, std::span<const std::byte> record) {
        if (::pwrite(fd_, record.data(), record.size(), static_cast<off_t>(slot * kSlotStride)) != static_cast<ssize_t>(record.size())) return false;
#if defined(__linux__)
        return ::fdatasync(fd_) == 0;
#else
        return ::fsync(fd_) == 0;
#endif
    }

private:
    int fd_{-1};
#endif
};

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
    std::array<std::byte, hy::kSpotLedgerFrameSize> frame{};
    for (std::size_t i = 0; i < frame.size(); ++i) frame[i] = static_cast<std::byte>(i * 7U + 1U);
    std::array<std::byte, hy::kSpotLedgerTipSize> tip{};
    for (std::size_t i = 0; i < tip.size(); ++i) tip[i] = static_cast<std::byte>(i * 5U + 3U);
    std::array<std::byte, 8 * hy::kSpotLedgerFrameSize> batch{};
    for (std::size_t i = 0; i < batch.size(); ++i) batch[i] = static_cast<std::byte>(i * 3U + 2U);

    hy::DurableLogStore wal(prefix + ".prim.wal", prefix + ".prim.wal.lock", prefix + ".prim.wal.tip");
    if (!wal.acquire_lock() || !wal.open_log()) return fail("The scratch log for the primitives could not be opened.");
    hy::DurableLogStore batch_log(prefix + ".prim.batch", prefix + ".prim.batch.lock", prefix + ".prim.batch.tip");
    if (!batch_log.acquire_lock() || !batch_log.open_log()) return fail("The scratch batch log could not be opened.");
    InPlaceSlotFile slots;
    if (!slots.open(prefix + ".prim.slots")) return fail("The scratch slot file could not be created.");

    std::vector<std::int64_t> wal_ns, tip_ns, slot_ns, combined_ns, batch_ns;
    if (!time_calls(samples, wal_ns, [&](std::size_t) { return wal.append_and_fsync(frame); })) return fail("A scratch frame append failed.");
    if (!time_calls(samples, tip_ns, [&](std::size_t) { return wal.write_tip_anchor(tip); })) return fail("A scratch tip anchor write failed.");
    if (!time_calls(samples, slot_ns, [&](std::size_t i) { return slots.write_slot(i % 2, tip); })) return fail("A scratch slot write failed.");
    if (!time_calls(samples, combined_ns, [&](std::size_t i) { return wal.append_and_fsync(frame) && slots.write_slot(i % 2, tip); })) {
        return fail("A scratch append plus slot write failed.");
    }
    if (!time_calls(samples, batch_ns, [&](std::size_t) { return batch_log.append_and_fsync(batch); })) return fail("A scratch batch append failed.");

    std::printf("primitives (each n=%zu)\n", samples);
    print_exact("wal_append_fsync_us", wal_ns);
    print_exact("tip_anchor_replace_us", tip_ns);
    print_exact("anchor_inplace_slot_us", slot_ns);
    print_exact("wal_plus_inplace_slot_us", combined_ns);
    print_exact("wal_append_8_frames_us", batch_ns);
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
        return fail("Usage: spot_ledger_append_latency_probe <stores 1..50> <fills-per-store 1..200> <scratch-path-prefix> [primitives]");
    }
    const bool with_primitives = argc == 5;
    if (with_primitives && std::string_view{argv[4]} != "primitives") return fail("The fourth argument can only be 'primitives'.");
    std::size_t stores = 0;
    std::size_t fills = 0;
    if (!parse_count(argv[1], 1, kMaxStores, stores)) return fail("stores must be an integer in 1..50.");
    if (!parse_count(argv[2], 1, kMaxFillsPerStore, fills)) return fail("fills-per-store must be an integer in 1..200.");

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

    hy::AccountSnapshot opening{};
    if (!make_opening(opening)) return fail("The scratch opening snapshot could not be built.");

    std::vector<std::int64_t> append_ns;
    std::vector<std::int64_t> after_rotation_ns;
    std::vector<std::int64_t> rotate_ns;
    std::vector<std::int64_t> opening_ns;
    append_ns.reserve(stores * fills);
    after_rotation_ns.reserve(stores * 3);
    rotate_ns.reserve(stores);
    opening_ns.reserve(stores);

    for (std::size_t s = 0; s < stores; ++s) {
        const std::string audit = std::string{argv[3]} + ".s" + std::to_string(s);
        hy::DurableSpotLedgerStore store(
            hy::DurableSpotLedgerConfig{audit, hy::StoreEnvironment::Testnet, kScratchAccountUid, 11, 31, 1}, keys);
        if (!store.recover()) return fail("A scratch store could not be initialized.");

        const auto o0 = Clock::now();
        const auto recorded = store.record_opening_snapshot(opening);
        const auto o1 = Clock::now();
        if (recorded != hy::OpeningRecordResult::Recorded) return fail("The scratch opening snapshot was not recorded.");
        opening_ns.push_back(elapsed_ns(o0, o1));

        std::array<std::int64_t, kOrdersPerStore> nth{};
        for (std::size_t i = 0; i < fills; ++i) {
            const std::size_t order = i % kOrdersPerStore;
            const auto event = make_fill(9001 + static_cast<std::int64_t>(order), static_cast<std::int64_t>(i) + 1, ++nth[order]);
            const auto a0 = Clock::now();
            const auto result = store.append_execution(event);
            const auto a1 = Clock::now();
            if (result != hy::LedgerAppendResult::Applied) return fail("A fill was not appended.");
            append_ns.push_back(elapsed_ns(a0, a1));
        }

        const std::array<std::int64_t, 2> live{9001, 9002};
        const auto r0 = Clock::now();
        const auto rotated = store.rotate_epoch(live, 1'700'000'100'000);
        const auto r1 = Clock::now();
        if (rotated != hy::RotationResult::Rotated) return fail("A scratch store did not rotate.");
        rotate_ns.push_back(elapsed_ns(r0, r1));

        for (std::int64_t k = 0; k < 3; ++k) {
            const auto event = make_fill(9001, static_cast<std::int64_t>(fills) + 1 + k, nth[0] + 1 + k);
            const auto a0 = Clock::now();
            const auto result = store.append_execution(event);
            const auto a1 = Clock::now();
            if (result != hy::LedgerAppendResult::Applied) return fail("A fill after the rotation was not appended.");
            after_rotation_ns.push_back(elapsed_ns(a0, a1));
        }
    }

    std::printf("stores=%zu fills_per_store=%zu\n", stores, fills);
    print_exact("append_us", append_ns);
    print_exact("append_after_rotation_us", after_rotation_ns);
    print_exact("rotate_epoch_us", rotate_ns);
    print_exact("opening_us", opening_ns);
    if (with_primitives) return run_primitives(std::string{argv[3]}, stores * fills);
    return 0;
}
