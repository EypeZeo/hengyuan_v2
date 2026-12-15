// SPDX-License-Identifier: proprietary
// A small fuzz driver for the native parsers (docs/FUZZ_AND_MUTATION_PROGRESS.md). It needs nothing but the C++ standard library: the build hosts have no
// clang, so no libFuzzer. Each target defines the libFuzzer entry point `LLVMFuzzerTestOneInput`, so the same target also links against libFuzzer where that is
// available.
//
//   fuzz_<name> [options] <corpus dir or file>...
//
// Without options it only REPLAYS every input once (what the ctest entry fuzz_replay_<name> does: seconds, deterministic, the same under every sanitizer). With
// --seconds=N it then mutates the corpus for N seconds; an input that reaches code no earlier input reached is kept and written to --out at the end. The
// coverage feedback is GCC's -fsanitize-coverage=trace-pc (the target's translation unit is built with it when HY_FUZZ_COVERAGE=ON; this file never is); without
// it the loop is blind mutation of the seeds and reports edges=0.
//
// Options: --seconds=N  --max-execs=N  --seed=N (default 1)  --max-len=N (default 1024)  --out=DIR (new corpus entries; default: none written)
//          --minimize  (replay, then write to --out a subset of the inputs that reaches every edge the whole corpus reaches; needs coverage)
//
// A crash (a sanitizer report, a failed check, a hang over 10 s) writes the input that was running to <out>/crash-<hash> (or ./crash-<hash>) first.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#ifndef _WIN32
#include <csignal>
#include <fcntl.h>
#include <unistd.h>
#endif

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size);

namespace {

constexpr std::size_t kMapBits = 16;
constexpr std::size_t kMapSize = std::size_t{1} << kMapBits;

std::uint8_t g_edges[kMapSize];  // edges the current execution reached (set by the coverage callback)
std::uint8_t g_seen[kMapSize];   // every edge any execution reached

// What is running now, for the crash dump. A pointer into storage the main loop owns; read only from the signal handler.
const std::uint8_t* g_current = nullptr;
std::size_t g_current_size = 0;
char g_crash_dir[1024] = ".";

std::uint64_t fnv1a(const std::uint8_t* data, std::size_t size) {
    std::uint64_t h = 1469598103934665603ULL;
    for (std::size_t i = 0; i < size; ++i) {
        h ^= data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

std::string hex64(std::uint64_t v) {
    char buffer[17];
    std::snprintf(buffer, sizeof buffer, "%016llx", static_cast<unsigned long long>(v));
    return buffer;
}

class Rng {
public:
    explicit Rng(std::uint64_t seed) : state_(seed) {}
    std::uint64_t next() {
        state_ += 0x9E3779B97F4A7C15ULL;
        std::uint64_t z = state_;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }
    std::size_t below(std::size_t n) { return n == 0 ? 0 : static_cast<std::size_t>(next() % n); }
    bool chance(unsigned percent) { return below(100) < percent; }

private:
    std::uint64_t state_;
};

using Input = std::vector<std::uint8_t>;

#ifndef _WIN32
void write_all(int fd, const void* data, std::size_t size) {
    const char* p = static_cast<const char*>(data);
    while (size > 0) {
        const ssize_t n = ::write(fd, p, size);
        if (n <= 0) return;
        p += n;
        size -= static_cast<std::size_t>(n);
    }
}

// Async-signal-safe: no allocation, no stdio.
void on_fatal_signal(int sig) {
    if (g_current != nullptr) {
        char path[1100];
        std::size_t len = 0;
        for (const char* d = g_crash_dir; *d != '\0' && len < 1000; ++d) path[len++] = *d;
        const char* name = "/crash-";
        for (const char* d = name; *d != '\0'; ++d) path[len++] = *d;
        const std::uint64_t h = fnv1a(g_current, g_current_size);
        for (int shift = 60; shift >= 0; shift -= 4) path[len++] = "0123456789abcdef"[(h >> shift) & 0xF];
        path[len] = '\0';
        const int fd = ::open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            write_all(fd, g_current, g_current_size);
            ::close(fd);
        }
        static const char message[] = "fuzz: the running input was written to the crash file above\n";
        write_all(2, message, sizeof message - 1);
        write_all(2, path, len);
        write_all(2, "\n", 1);
    }
    if (sig == SIGALRM) _exit(70);  // a hang: nothing else to run
    std::signal(sig, SIG_DFL);
    std::raise(sig);
}

void install_handlers() {
    for (const int sig : {SIGABRT, SIGSEGV, SIGILL, SIGFPE, SIGBUS, SIGALRM}) std::signal(sig, on_fatal_signal);
}
void arm_watchdog() { ::alarm(10); }
void disarm_watchdog() { ::alarm(0); }
#else
void install_handlers() {}
void arm_watchdog() {}
void disarm_watchdog() {}
#endif

bool read_file(const std::filesystem::path& path, Input& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

bool write_file(const std::filesystem::path& path, const Input& data) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(out);
}

struct Options {
    std::uint64_t seconds{0};
    std::uint64_t max_execs{0};
    std::uint64_t seed{1};
    std::size_t max_len{1024};
    std::filesystem::path out;
    bool minimize{false};
    std::vector<std::filesystem::path> inputs;
};

bool parse_number(const char* text, std::uint64_t& out) {
    if (*text == '\0') return false;
    std::uint64_t value = 0;
    for (; *text != '\0'; ++text) {
        if (*text < '0' || *text > '9') return false;
        value = value * 10 + static_cast<std::uint64_t>(*text - '0');
    }
    out = value;
    return true;
}

bool parse_options(int argc, char** argv, Options& options) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        std::uint64_t number = 0;
        if (arg.rfind("--seconds=", 0) == 0 && parse_number(arg.c_str() + 10, number)) options.seconds = number;
        else if (arg.rfind("--max-execs=", 0) == 0 && parse_number(arg.c_str() + 12, number)) options.max_execs = number;
        else if (arg.rfind("--seed=", 0) == 0 && parse_number(arg.c_str() + 7, number)) options.seed = number;
        else if (arg.rfind("--max-len=", 0) == 0 && parse_number(arg.c_str() + 10, number) && number > 0) options.max_len = static_cast<std::size_t>(number);
        else if (arg.rfind("--out=", 0) == 0) options.out = arg.substr(6);
        else if (arg == "--minimize") options.minimize = true;
        else if (arg.rfind("--", 0) == 0) {
            std::fprintf(stderr, "fuzz: unknown or malformed option %s\n", arg.c_str());
            return false;
        } else {
            options.inputs.emplace_back(arg);
        }
    }
    return true;
}

// Every regular file under the given paths, in name order (so a replay is the same on every run).
bool load_corpus(const Options& options, std::vector<Input>& corpus) {
    std::vector<std::filesystem::path> files;
    for (const auto& path : options.inputs) {
        std::error_code ec;
        if (std::filesystem::is_directory(path, ec)) {
            for (const auto& entry : std::filesystem::recursive_directory_iterator(path, ec)) {
                if (entry.is_regular_file()) files.push_back(entry.path());
            }
        } else if (std::filesystem::is_regular_file(path, ec)) {
            files.push_back(path);
        } else {
            std::fprintf(stderr, "fuzz: %s is neither a directory nor a file\n", path.string().c_str());
            return false;
        }
    }
    std::sort(files.begin(), files.end());
    for (const auto& file : files) {
        Input data;
        if (!read_file(file, data)) {
            std::fprintf(stderr, "fuzz: cannot read %s\n", file.string().c_str());
            return false;
        }
        corpus.push_back(std::move(data));
    }
    return true;
}

// Runs one input; returns true when it reached an edge no earlier input did (and records it).
bool run_one(const Input& input, bool use_watchdog) {
    std::memset(g_edges, 0, sizeof g_edges);
    g_current = input.data();
    g_current_size = input.size();
    if (use_watchdog) arm_watchdog();
    (void)LLVMFuzzerTestOneInput(input.data(), input.size());
    if (use_watchdog) disarm_watchdog();
    g_current = nullptr;
    bool fresh = false;
    for (std::size_t i = 0; i < kMapSize; ++i) {
        if (g_edges[i] != 0 && g_seen[i] == 0) {
            g_seen[i] = 1;
            fresh = true;
        }
    }
    return fresh;
}

std::size_t edge_count() {
    std::size_t count = 0;
    for (const auto v : g_seen) count += v != 0 ? 1 : 0;
    return count;
}

constexpr std::uint8_t kInteresting[] = {0x00, 0x01, 0x7F, 0x80, 0xFF, '0', '9', '.', '-', '+', 'e', 'E', '"', '\\', '{', '}', '[', ']', ':', ',', ' ', '\n'};

void mutate(Input& data, const std::vector<Input>& corpus, Rng& rng, std::size_t max_len) {
    const unsigned rounds = 1 + static_cast<unsigned>(rng.below(4));
    for (unsigned r = 0; r < rounds; ++r) {
        switch (rng.below(9)) {
            case 0:
                if (!data.empty()) data[rng.below(data.size())] ^= static_cast<std::uint8_t>(1U << rng.below(8));
                break;
            case 1:
                if (!data.empty()) data[rng.below(data.size())] = static_cast<std::uint8_t>(rng.next());
                break;
            case 2:
                if (!data.empty()) data[rng.below(data.size())] = kInteresting[rng.below(sizeof kInteresting)];
                break;
            case 3:  // insert a byte
                if (data.size() < max_len) data.insert(data.begin() + static_cast<std::ptrdiff_t>(rng.below(data.size() + 1)), static_cast<std::uint8_t>(rng.next()));
                break;
            case 4:  // delete a run
                if (!data.empty()) {
                    const std::size_t at = rng.below(data.size());
                    const std::size_t len = 1 + rng.below(std::min<std::size_t>(8, data.size() - at));
                    data.erase(data.begin() + static_cast<std::ptrdiff_t>(at), data.begin() + static_cast<std::ptrdiff_t>(at + len));
                }
                break;
            case 5:  // duplicate a run
                if (!data.empty() && data.size() < max_len) {
                    const std::size_t at = rng.below(data.size());
                    const std::size_t len = 1 + rng.below(std::min<std::size_t>(16, data.size() - at));
                    const Input run(data.begin() + static_cast<std::ptrdiff_t>(at), data.begin() + static_cast<std::ptrdiff_t>(at + len));
                    data.insert(data.begin() + static_cast<std::ptrdiff_t>(rng.below(data.size() + 1)), run.begin(), run.end());
                }
                break;
            case 6:  // splice in a run of another input
                if (!corpus.empty()) {
                    const Input& other = corpus[rng.below(corpus.size())];
                    if (!other.empty()) {
                        const std::size_t at = rng.below(other.size());
                        const std::size_t len = 1 + rng.below(std::min<std::size_t>(32, other.size() - at));
                        data.insert(data.begin() + static_cast<std::ptrdiff_t>(rng.below(data.size() + 1)), other.begin() + static_cast<std::ptrdiff_t>(at),
                                    other.begin() + static_cast<std::ptrdiff_t>(at + len));
                    }
                }
                break;
            case 7:  // a small arithmetic change to one byte
                if (!data.empty()) data[rng.below(data.size())] = static_cast<std::uint8_t>(data[rng.below(data.size())] + 1 + rng.below(3));
                break;
            default:  // truncate
                if (!data.empty()) data.resize(rng.below(data.size() + 1));
                break;
        }
    }
    if (data.size() > max_len) data.resize(max_len);
}

}  // namespace

#ifdef HY_FUZZ_TRACE_PC
// GCC's -fsanitize-coverage=trace-pc calls this at every basic block of the instrumented translation unit. This file is not instrumented itself.
extern "C" void __sanitizer_cov_trace_pc() {
    static thread_local std::uintptr_t previous = 0;
    const auto pc = reinterpret_cast<std::uintptr_t>(__builtin_return_address(0));
    const std::uintptr_t edge = (pc ^ (previous >> 1)) * 0x9E3779B97F4A7C15ULL;
    g_edges[(edge >> (64 - kMapBits)) & (kMapSize - 1)] = 1;
    previous = pc;
}
#endif

int main(int argc, char** argv) {
    Options options;
    if (!parse_options(argc, argv, options)) return 2;
    if (options.inputs.empty()) {
        std::fprintf(stderr, "usage: %s [--seconds=N] [--max-execs=N] [--seed=N] [--max-len=N] [--out=DIR] [--minimize] <corpus dir or file>...\n", argv[0]);
        return 2;
    }
    if (!options.out.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(options.out, ec);
        std::snprintf(g_crash_dir, sizeof g_crash_dir, "%s", options.out.string().c_str());
    }
    std::vector<Input> corpus;
    if (!load_corpus(options, corpus)) return 2;
    if (corpus.empty()) {
        std::fprintf(stderr, "fuzz: no input files under the given paths\n");
        return 2;
    }
    install_handlers();

    const auto start = std::chrono::steady_clock::now();
    const auto elapsed = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(); };

    // Replay. Under --minimize the coverage of each input is kept to choose a covering subset.
    std::vector<std::vector<std::uint16_t>> coverage_of;
    std::uint64_t execs = 0;
    for (const auto& input : corpus) {
        (void)run_one(input, options.seconds > 0);
        ++execs;
        if (options.minimize) {
            std::vector<std::uint16_t> edges;
            for (std::size_t i = 0; i < kMapSize; ++i) {
                if (g_edges[i] != 0) edges.push_back(static_cast<std::uint16_t>(i));
            }
            coverage_of.push_back(std::move(edges));
        }
    }
    std::printf("fuzz: replayed %zu inputs, edges=%zu\n", corpus.size(), edge_count());

    if (options.minimize) {
        if (edge_count() == 0) {
            std::fprintf(stderr, "fuzz: --minimize needs coverage (build with HY_FUZZ_COVERAGE=ON under GCC)\n");
            return 2;
        }
        if (options.out.empty()) {
            std::fprintf(stderr, "fuzz: --minimize needs --out=DIR\n");
            return 2;
        }
        std::vector<std::size_t> order(corpus.size());
        for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
        std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return corpus[a].size() < corpus[b].size(); });
        std::vector<std::uint8_t> covered(kMapSize, 0);
        std::size_t kept = 0;
        for (const std::size_t index : order) {
            bool adds = false;
            for (const auto edge : coverage_of[index]) adds = adds || covered[edge] == 0;
            if (!adds) continue;
            for (const auto edge : coverage_of[index]) covered[edge] = 1;
            if (!write_file(options.out / hex64(fnv1a(corpus[index].data(), corpus[index].size())), corpus[index])) return 2;
            ++kept;
        }
        std::printf("fuzz: minimized %zu inputs to %zu, edges=%zu\n", corpus.size(), kept, edge_count());
        return 0;
    }

    std::size_t added = 0;
    std::vector<Input> fresh;
    if (options.seconds > 0 || options.max_execs > 0) {
        Rng rng(options.seed);
        double next_report = 60.0;
        const std::size_t seeds = corpus.size();
        while ((options.seconds == 0 || elapsed() < static_cast<double>(options.seconds)) && (options.max_execs == 0 || execs < options.max_execs)) {
            Input candidate = corpus[rng.below(corpus.size())];
            mutate(candidate, corpus, rng, options.max_len);
            const bool interesting = run_one(candidate, true);
            ++execs;
            if (interesting) {
                fresh.push_back(candidate);
                corpus.push_back(std::move(candidate));
                ++added;
            }
            if (elapsed() >= next_report) {
                std::printf("fuzz: execs=%llu edges=%zu corpus=%zu (+%zu) seconds=%.0f\n", static_cast<unsigned long long>(execs), edge_count(), corpus.size(),
                            added, elapsed());
                std::fflush(stdout);
                next_report += 60.0;
            }
        }
        (void)seeds;
    }
    if (!options.out.empty()) {
        for (const auto& input : fresh) {
            if (!write_file(options.out / hex64(fnv1a(input.data(), input.size())), input)) return 2;
        }
    }
    std::printf("fuzz: done execs=%llu edges=%zu corpus=%zu new=%zu seconds=%.1f\n", static_cast<unsigned long long>(execs), edge_count(), corpus.size(), added,
                elapsed());
    return 0;
}
