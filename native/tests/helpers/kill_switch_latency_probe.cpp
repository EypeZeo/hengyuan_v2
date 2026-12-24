// SPDX-License-Identifier: proprietary
//
// Latency probe for the durable kill switch (audit P2-004, segment "budget"). It is a measuring tool, not a test: it
// prints numbers and asserts nothing about how large they are. Whether a number is acceptable is the owner's call.
//
// What it measures, on the real DurableKillSwitchStore with its real synchronous durable write:
//   write.reset_us / write.trigger_us   one whole reset_persistent() / trigger() call. Both publish the restriction in
//                                       memory first, then block on the durable write, so this is the latency of a
//                                       persistent confirmation.
//   reader.snapshot / reader.claim      what a risk-path reader pays while a writer is in that durable write ("during")
//                                       versus while nothing is writing ("idle"). The point is that readers contend only
//                                       with the short publication sections (kill_switch.hpp), never with the write.
// Reader latencies go into a log-linear histogram (8 sub-buckets per power of two), so a percentile is reported as the
// upper bound of its bucket; the exact maximum is kept separately. Write latencies are exact (sorted samples).
//
// usage: kill_switch_latency_probe <iterations 1..100000> <scratch-path-prefix> [reader-threads 0..4, default 1]
// <scratch-path-prefix> names files, not a directory: its parent directory must exist, and the probe refuses to start if
// any file with that prefix is already there. It removes what it created when it finishes.
#include <hengyuan/durable_kill_switch.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::size_t kMaxIterations = 100000;
constexpr std::size_t kMaxReaders = 4;
constexpr std::size_t kHistogramBuckets = 496;  // 62 powers of two * 8 sub-buckets
constexpr std::uint64_t kNormalStoreUid = 41;

int fail(const char* reason) {
    std::fprintf(stderr, "%s\n", reason);
    return 1;
}

std::int64_t elapsed_ns(Clock::time_point from, Clock::time_point to) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(to - from).count();
}

double to_us(std::int64_t ns) { return static_cast<double>(ns) / 1000.0; }

class Histogram {
public:
    void add(std::int64_t ns) noexcept {
        const std::uint64_t value = ns < 0 ? 0U : static_cast<std::uint64_t>(ns);
        ++counts_[index_of(value)];
        ++total_;
        if (ns > max_ns_) max_ns_ = ns;
    }

    void merge(const Histogram& other) noexcept {
        for (std::size_t i = 0; i < counts_.size(); ++i) counts_[i] += other.counts_[i];
        total_ += other.total_;
        if (other.max_ns_ > max_ns_) max_ns_ = other.max_ns_;
    }

    std::uint64_t total() const noexcept { return total_; }
    std::int64_t max_ns() const noexcept { return max_ns_; }

    // Upper bound (ns) of the bucket holding the sample of nearest rank for the given per-mille.
    std::int64_t percentile_upper_ns(std::uint64_t permille) const noexcept {
        if (total_ == 0) return 0;
        std::uint64_t rank = (total_ * permille + 999U) / 1000U;
        if (rank == 0) rank = 1;
        std::uint64_t seen = 0;
        for (std::size_t i = 0; i < counts_.size(); ++i) {
            seen += counts_[i];
            if (seen >= rank) return static_cast<std::int64_t>(upper_of(i));
        }
        return max_ns_;
    }

private:
    static std::size_t index_of(std::uint64_t value) noexcept {
        if (value < 8U) return static_cast<std::size_t>(value);
        const unsigned msb = static_cast<unsigned>(std::bit_width(value)) - 1U;
        const std::uint64_t sub = (value >> (msb - 3U)) & 7U;
        return static_cast<std::size_t>((msb - 2U) * 8U + sub);
    }

    static std::uint64_t upper_of(std::size_t index) noexcept {
        if (index < 8U) return static_cast<std::uint64_t>(index);
        const unsigned msb = static_cast<unsigned>(index / 8U) + 2U;
        const std::uint64_t sub = index % 8U;
        const std::uint64_t width = std::uint64_t{1} << (msb - 3U);
        return ((8U + sub) << (msb - 3U)) + width - 1U;
    }

    std::array<std::uint64_t, kHistogramBuckets> counts_{};
    std::uint64_t total_{0};
    std::int64_t max_ns_{0};
};

struct ReaderStats {
    Histogram snapshot_during;
    Histogram snapshot_idle;
    Histogram claim_during;
    Histogram claim_idle;
    std::uint64_t claims_granted{0};
    std::uint64_t claims_refused{0};
};

void reader_main(const hy::KillSwitch& kill, const std::atomic<bool>& start, const std::atomic<bool>& writing,
                 const std::atomic<bool>& done, ReaderStats& out) {
    while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
    while (!done.load(std::memory_order_acquire)) {
        const bool during = writing.load(std::memory_order_relaxed);
        const auto t0 = Clock::now();
        const auto snapshot = kill.snapshot();
        const auto t1 = Clock::now();
        const bool granted = kill.claim_normal(snapshot.revision, []() noexcept { return true; });
        const auto t2 = Clock::now();
        (during ? out.snapshot_during : out.snapshot_idle).add(elapsed_ns(t0, t1));
        (during ? out.claim_during : out.claim_idle).add(elapsed_ns(t1, t2));
        ++(granted ? out.claims_granted : out.claims_refused);
    }
}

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

void print_histogram(const char* label, const Histogram& h) {
    std::printf("%s: n=%llu p50<=%lld p99<=%lld p999<=%lld max=%lld\n", label,
                static_cast<unsigned long long>(h.total()), static_cast<long long>(h.percentile_upper_ns(500)),
                static_cast<long long>(h.percentile_upper_ns(990)), static_cast<long long>(h.percentile_upper_ns(999)),
                static_cast<long long>(h.max_ns()));
}

// Removes the scratch files when it goes out of scope. It is declared before the store so that it is destroyed after it:
// the store keeps its lock file open, and an open file cannot be removed on Windows.
class ScratchCleanup {
public:
    explicit ScratchCleanup(const std::array<std::string, 4>& paths) : paths_(paths) {}
    ScratchCleanup(const ScratchCleanup&) = delete;
    ScratchCleanup& operator=(const ScratchCleanup&) = delete;
    ~ScratchCleanup() {
        for (const auto& path : paths_) {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    }

private:
    const std::array<std::string, 4>& paths_;
};

bool parse_count(const char* text, std::size_t lo, std::size_t hi, std::size_t& out) {
    std::size_t value = 0;
    const std::string_view view{text};
    const auto [end, ec] = std::from_chars(view.data(), view.data() + view.size(), value);
    if (ec != std::errc{} || end != view.data() + view.size() || value < lo || value > hi) return false;
    out = value;
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3 || argc > 4) {
        return fail("Usage: kill_switch_latency_probe <iterations 1..100000> <scratch-path-prefix> [reader-threads 0..4]");
    }
    std::size_t iterations = 0;
    std::size_t readers = 1;
    if (!parse_count(argv[1], 1, kMaxIterations, iterations)) return fail("iterations must be an integer in 1..100000.");
    if (argc == 4 && !parse_count(argv[3], 0, kMaxReaders, readers)) return fail("reader-threads must be an integer in 0..4.");

    const std::string prefix{argv[2]};
    const std::array<std::string, 4> sidecars{prefix + ".kill-switch", prefix + ".kill-switch.lock",
                                              prefix + ".kill-switch.tip", prefix + ".kill-switch.tip.tmp"};
    for (const auto& path : sidecars) {
        std::error_code ec;
        const auto status = std::filesystem::symlink_status(path, ec);
        if (ec && ec != std::errc::no_such_file_or_directory) return fail("Cannot inspect the scratch prefix.");
        if (std::filesystem::exists(status)) return fail("A file with the scratch prefix already exists; pass a fresh prefix.");
    }

    const ScratchCleanup cleanup{sidecars};

    const std::array<std::byte, hy::kKekSize> kek{};
    constexpr std::array key{std::byte{0x01}, std::byte{0x02}, std::byte{0x03}};
    hy::KeyRing keys{kek};
    hy::WrappedKeyRecord wrapped{};
    if (keys.add_key(1, key, wrapped) != hy::KeyRingAddStatus::Ok) return fail("Test key initialization failed.");

    const hy::DurableKillSwitchConfig config{prefix, hy::StoreEnvironment::Testnet, kNormalStoreUid, 11, 31, 1};
    hy::DurableKillSwitchStore store(config, keys);
    hy::KillSwitch kill;
    if (!store.recover(kill)) return fail("The scratch store could not be initialized.");
    if (kill.state() != hy::KillState::Latched || kill.revision() != 0) return fail("A new store did not start latched.");

    std::atomic<bool> start{false};
    std::atomic<bool> writing{false};
    std::atomic<bool> done{false};
    std::vector<ReaderStats> stats(readers);
    std::vector<std::thread> threads;
    threads.reserve(readers);
    for (std::size_t i = 0; i < readers; ++i) {
        threads.emplace_back(reader_main, std::cref(kill), std::cref(start), std::cref(writing), std::cref(done),
                             std::ref(stats[i]));
    }

    const std::size_t warmup = std::min<std::size_t>(10, iterations / 10);
    std::vector<std::int64_t> reset_ns;
    std::vector<std::int64_t> trigger_ns;
    reset_ns.reserve(iterations);
    trigger_ns.reserve(iterations);
    const char* failure = nullptr;

    start.store(true, std::memory_order_release);
    for (std::size_t i = 0; i < warmup + iterations && failure == nullptr; ++i) {
        writing.store(true, std::memory_order_relaxed);
        const auto r0 = Clock::now();
        const auto reset = kill.reset_persistent(kill.revision(), []() noexcept { return true; });
        const auto r1 = Clock::now();
        writing.store(false, std::memory_order_relaxed);
        if (reset != hy::PersistentResetResult::Applied || kill.state() != hy::KillState::Normal) {
            failure = "The persisted reset did not publish Normal.";
            break;
        }

        writing.store(true, std::memory_order_relaxed);
        const auto t0 = Clock::now();
        kill.trigger();
        const auto t1 = Clock::now();
        writing.store(false, std::memory_order_relaxed);
        if (kill.state() != hy::KillState::Triggered || kill.persistence_health() != hy::KillPersistenceHealth::Ready) {
            failure = "The restriction did not become durable.";
            break;
        }
        if (i >= warmup) {
            reset_ns.push_back(elapsed_ns(r0, r1));
            trigger_ns.push_back(elapsed_ns(t0, t1));
        }
    }
    done.store(true, std::memory_order_release);
    for (auto& thread : threads) thread.join();

    if (failure != nullptr) return fail(failure);

#ifdef NDEBUG
    constexpr const char* kAssertions = "off";
#else
    constexpr const char* kAssertions = "on";
#endif
    std::printf("kill_switch_latency_probe\n");
    std::printf("iterations=%zu warmup=%zu readers=%zu assertions=%s hardware_threads=%u\n", iterations, warmup, readers,
                kAssertions, std::thread::hardware_concurrency());
    print_exact("write.reset_us", reset_ns);
    print_exact("write.trigger_us", trigger_ns);

    ReaderStats total;
    for (const auto& s : stats) {
        total.snapshot_during.merge(s.snapshot_during);
        total.snapshot_idle.merge(s.snapshot_idle);
        total.claim_during.merge(s.claim_during);
        total.claim_idle.merge(s.claim_idle);
        total.claims_granted += s.claims_granted;
        total.claims_refused += s.claims_refused;
    }
    if (readers == 0) {
        std::printf("reader: none (reader-threads=0)\n");
    } else {
        print_histogram("reader.snapshot.during_write_ns", total.snapshot_during);
        print_histogram("reader.snapshot.idle_ns", total.snapshot_idle);
        print_histogram("reader.claim.during_write_ns", total.claim_during);
        print_histogram("reader.claim.idle_ns", total.claim_idle);
        std::printf("reader.claims: granted=%llu refused=%llu\n", static_cast<unsigned long long>(total.claims_granted),
                    static_cast<unsigned long long>(total.claims_refused));
    }
    return 0;
}
