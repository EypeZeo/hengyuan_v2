// SPDX-License-Identifier: proprietary
// test_operator_resolution_guard.cpp -- D5 slice R1 guard (docs/OPERATOR_RESOLUTION_DESIGN.md 9, "R-guard").
//
// R1 teaches the recovery reader to accept ONE new kind of frame, OrderOperatorResolved, written by an offline operator
// tool (slices R3-0, R3a and R3b). What keeps that acceptance safe is not the reader alone but the absence of anything
// else that could produce such a frame, or open a store the way the tool does. Behaviour cannot see an absence, so this
// test reads the sources:
//
//   1. AuditEventType::OrderOperatorResolved is NAMED only where it is defined, where the codec decides which
//      version may carry it, where the reader recognises it, and (R3a) in the tool's flow, which builds the one frame
//      it may write. A further file naming it is a producer (or a new reader) somebody has to look at. Each pin carries
//      the exact number of mentions.
//   2. OperatorOpen -- the sink mode that tolerates the capacity bounds -- is named by no source but the sink header
//      and (R3a) the tool's flow, which refuses any other mode. The trading process must never open a store that way;
//      the day the command line exists (R3b), its translation unit is added here with the reason.
//   3. validate_operator_resolution() is called by the reader and nothing else. (That validate_transition() still
//      refuses every edge out of EscalatedToOperator is a behaviour, pinned in test_order_lifecycle.cpp.)
//   4. The sink's write version is assigned exactly once, by its recovery scan, and the only production call of
//      encode_order_event_frame() passes it as the version. So no code path writes the first v6 frame of a store.
//   5. Format version 6 is named only by the codec, the sink and the read-only audit export verifier; every control-plane
//      record is still written and read at kFrameFormatVersion (5).
//
// The scan strips comments and the contents of string/char literals first, so prose that mentions a name does not
// count and a string that contains one cannot hide a real use. (The helpers are copies of the ones in
// test_reconcile_durable_guard.cpp; the guards share no header on purpose, so neither can break the other.)

#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "test_helpers/cxx_source_view.hpp"

#ifndef HY_NATIVE_SOURCE_DIR
#error "HY_NATIVE_SOURCE_DIR must name the native/ directory (see native/CMakeLists.txt)"
#endif

namespace fs = std::filesystem;

namespace {

// Source text with comments removed and the contents of string, char and RAW string literals blanked: the one shared scanner
// (test_helpers/cxx_source_view.hpp; it used to be a copy in every guard, and every copy was blind after a raw string with an odd
// number of quotes -- audit F-B-001).
using hy::test_helpers::code_only;

bool is_ident_char(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; }

std::string squeeze(const std::string& s) {
    // Leading/trailing whitespace dropped, every inner run of whitespace one space: the text of an argument,
    // independent of how the call was wrapped.
    std::string out;
    bool pending_space = false;
    for (const char c : s) {
        if (std::isspace(static_cast<unsigned char>(c)) != 0) {
            pending_space = !out.empty();
        } else {
            if (pending_space) out.push_back(' ');
            pending_space = false;
            out.push_back(c);
        }
    }
    return out;
}

// How many times `name` appears as a whole identifier (not as part of a longer one) in `code`.
std::size_t count_identifier(const std::string& code, std::string_view name) {
    std::size_t n = 0;
    for (std::size_t pos = code.find(name); pos != std::string::npos; pos = code.find(name, pos + name.size())) {
        if (pos > 0 && is_ident_char(code[pos - 1])) continue;
        const std::size_t end = pos + name.size();
        if (end < code.size() && is_ident_char(code[end])) continue;
        ++n;
    }
    return n;
}

// How many times `name` is the target of a plain assignment (`name = ...`, not `==`, `<=`, `!=`, `+=` ...).
std::size_t count_assignments(const std::string& code, std::string_view name) {
    std::size_t n = 0;
    for (std::size_t pos = code.find(name); pos != std::string::npos; pos = code.find(name, pos + name.size())) {
        if (pos > 0 && is_ident_char(code[pos - 1])) continue;
        std::size_t i = pos + name.size();
        if (i < code.size() && is_ident_char(code[i])) continue;
        while (i < code.size() && std::isspace(static_cast<unsigned char>(code[i])) != 0) ++i;
        if (i < code.size() && code[i] == '=' && (i + 1 >= code.size() || code[i + 1] != '=')) ++n;
    }
    return n;
}

// The arguments (as squeezed text) of every CALL of `name` in `code`. A definition or declaration -- the name directly
// preceded by a type name -- is not a call; a call is preceded by a statement boundary, `->`, `.`, `::`, an operator,
// or one of the words `return`, `else`, `do`.
std::vector<std::vector<std::string>> call_args(const std::string& code, std::string_view name) {
    std::vector<std::vector<std::string>> calls;
    for (std::size_t pos = code.find(name); pos != std::string::npos; pos = code.find(name, pos + name.size())) {
        if (pos > 0 && is_ident_char(code[pos - 1])) continue;  // part of a longer identifier
        std::size_t open = pos + name.size();
        while (open < code.size() && std::isspace(static_cast<unsigned char>(code[open])) != 0) ++open;
        if (open >= code.size() || code[open] != '(') continue;  // not a call expression

        std::size_t before = pos;
        while (before > 0 && std::isspace(static_cast<unsigned char>(code[before - 1])) != 0) --before;
        if (before > 0 && is_ident_char(code[before - 1])) {
            std::size_t word_start = before;
            while (word_start > 0 && is_ident_char(code[word_start - 1])) --word_start;
            const std::string_view word(code.data() + word_start, before - word_start);
            if (word != "return" && word != "else" && word != "do") continue;  // a definition
        }

        int depth = 0;
        std::vector<std::string> args;
        std::string current;
        for (std::size_t i = open; i < code.size(); ++i) {
            const char c = code[i];
            if (c == '(' || c == '[' || c == '{') {
                if (depth >= 1) current.push_back(c);
                ++depth;
            } else if (c == ')' || c == ']' || c == '}') {
                --depth;
                if (depth == 0) {
                    const std::string last = squeeze(current);
                    if (!last.empty() || !args.empty()) args.push_back(last);
                    break;
                }
                current.push_back(c);
            } else if (depth == 1 && c == ',') {
                args.push_back(squeeze(current));
                current.clear();
            } else if (depth >= 1) {
                current.push_back(c);
            }
        }
        calls.push_back(std::move(args));
    }
    return calls;
}

struct SourceFile {
    std::string rel;   // relative to native/, forward slashes
    std::string code;  // code_only() of the file
};

// Everything the production binaries are built from: include/ and src/.
const std::vector<SourceFile>& production_sources() {
    static const std::vector<SourceFile> files = [] {
        std::vector<SourceFile> v;
        const fs::path root(HY_NATIVE_SOURCE_DIR);
        for (const char* dir : {"include", "src"}) {
            const fs::path base = root / dir;
            if (!fs::exists(base)) continue;
            for (const auto& entry : fs::recursive_directory_iterator(base)) {
                if (!entry.is_regular_file()) continue;
                const std::string ext = entry.path().extension().string();
                if (ext != ".hpp" && ext != ".cpp" && ext != ".h") continue;
                std::ifstream in(entry.path(), std::ios::binary);
                const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                v.push_back({fs::relative(entry.path(), root).generic_string(), code_only(text)});
            }
        }
        return v;
    }();
    return files;
}

constexpr const char* kCodec = "include/hengyuan/durable_frame_codec.hpp";
constexpr const char* kSink = "include/hengyuan/durable_audit_sink.hpp";
constexpr const char* kExport = "include/hengyuan/durable_audit_export.hpp";
constexpr const char* kTrail = "include/hengyuan/audit_trail.hpp";
constexpr const char* kLifecycle = "include/hengyuan/order_lifecycle.hpp";
constexpr const char* kFrame = "include/hengyuan/operator_resolution_frame.hpp";
constexpr const char* kRules = "include/hengyuan/operator_resolution_rules.hpp";
constexpr const char* kEvidence = "include/hengyuan/operator_resolution_evidence.hpp";
constexpr const char* kResponse = "include/hengyuan/operator_resolution_response.hpp";
constexpr const char* kConfirmation = "include/hengyuan/operator_resolution_confirmation.hpp";
constexpr const char* kPorts = "include/hengyuan/operator_resolution_ports.hpp";
constexpr const char* kBundle = "include/hengyuan/operator_resolution_bundle.hpp";
constexpr const char* kFlow = "include/hengyuan/operator_resolution_flow.hpp";
constexpr const char* kTransport = "include/hengyuan/operator_resolution_transport.hpp";
constexpr const char* kClient = "include/hengyuan/binance_private_rest.hpp";
constexpr const char* kEnvironment = "include/hengyuan/binance_environment.hpp";
constexpr const char* kPreflightHarness = "src/live_submit_preflight_harness.cpp";
constexpr const char* kCli = "include/hengyuan/operator_resolution_cli.hpp";
constexpr const char* kTerminal = "include/hengyuan/operator_resolution_terminal.hpp";
constexpr const char* kFreeze = "include/hengyuan/operator_resolution_freeze.hpp";
constexpr const char* kTool = "include/hengyuan/operator_resolution_tool.hpp";
constexpr const char* kRealExchange = "include/hengyuan/operator_resolution_real_exchange.hpp";
constexpr const char* kMain = "src/hy_operator_resolve.cpp";

const SourceFile* find_source(std::string_view rel) {
    for (const SourceFile& f : production_sources()) {
        if (f.rel == rel) return &f;
    }
    return nullptr;
}

// The relative paths of the production files that name `name` as an identifier, in scan order.
std::vector<std::string> files_naming(std::string_view name) {
    std::vector<std::string> out;
    for (const SourceFile& f : production_sources()) {
        if (count_identifier(f.code, name) != 0) out.push_back(f.rel);
    }
    return out;
}

// The text between the braces of the body of the function `name` (its first occurrence followed by a parameter list and a
// brace), braces matched. Empty if there is none.
std::string function_body(const std::string& code, std::string_view name) {
    for (std::size_t pos = code.find(name); pos != std::string::npos; pos = code.find(name, pos + name.size())) {
        if (pos > 0 && is_ident_char(code[pos - 1])) continue;
        std::size_t i = pos + name.size();
        while (i < code.size() && std::isspace(static_cast<unsigned char>(code[i])) != 0) ++i;
        if (i >= code.size() || code[i] != '(') continue;
        int paren = 0;
        for (; i < code.size(); ++i) {  // to the end of the parameter list
            if (code[i] == '(') ++paren;
            if (code[i] == ')' && --paren == 0) break;
        }
        while (i < code.size() && code[i] != '{' && code[i] != ';') ++i;  // qualifiers, then the body or the end of a declaration
        if (i >= code.size() || code[i] != '{') continue;
        const std::size_t begin = i + 1;
        int depth = 1;
        for (++i; i < code.size(); ++i) {
            if (code[i] == '{') ++depth;
            if (code[i] == '}' && --depth == 0) return code.substr(begin, i - begin);
        }
    }
    return {};
}

// The `#include` lines of a file, squeezed, in order.
std::vector<std::string> include_lines(const std::string& code) {
    std::vector<std::string> out;
    std::size_t pos = 0;
    while (pos < code.size()) {
        std::size_t end = code.find('\n', pos);
        if (end == std::string::npos) end = code.size();
        const std::string line = squeeze(code.substr(pos, end - pos));
        if (line.rfind("#include", 0) == 0) out.push_back(line);
        pos = end + 1;
    }
    return out;
}

struct Pin {
    const char* file;
    std::size_t mentions;
    const char* why;
};

// Fails for every file that names `name` and is not in `pins`, for every pin whose count differs, and for a pinned
// file that no longer names it at all.
void expect_named_only_in(std::string_view name, const std::vector<Pin>& pins) {
    std::vector<std::string> problems;
    for (const SourceFile& f : production_sources()) {
        const std::size_t n = count_identifier(f.code, name);
        if (n == 0) continue;
        const Pin* pin = nullptr;
        for (const Pin& p : pins) {
            if (f.rel == p.file) pin = &p;
        }
        if (pin == nullptr) {
            problems.push_back(f.rel + " names " + std::string(name) + " " + std::to_string(n) +
                               " time(s) and is not pinned: a new user of it is a new producer or reader, and "
                               "somebody has to look at it before it is added here with the reason");
        } else if (pin->mentions != n) {
            problems.push_back(f.rel + " names " + std::string(name) + " " + std::to_string(n) + " time(s), pinned " +
                               std::to_string(pin->mentions) + " (" + pin->why + ")");
        }
    }
    for (const Pin& p : pins) {
        bool found = false;
        for (const SourceFile& f : production_sources()) {
            if (f.rel == p.file && count_identifier(f.code, name) != 0) found = true;
        }
        if (!found) problems.push_back(std::string(p.file) + ": pinned for " + std::string(name) + " but no longer names it");
    }
    for (const std::string& s : problems) ADD_FAILURE() << s;
    EXPECT_TRUE(problems.empty());
}

}  // namespace

TEST(OperatorResolutionGuard, TheScanSeesRealSources) {
    // A guard that scans an empty tree passes for the wrong reason.
    std::size_t files = 0;
    bool saw_sink = false;
    bool saw_codec = false;
    for (const SourceFile& f : production_sources()) {
        ++files;
        if (f.rel == kSink) saw_sink = true;
        if (f.rel == kCodec) saw_codec = true;
    }
    EXPECT_GT(files, 50u);
    EXPECT_TRUE(saw_sink);
    EXPECT_TRUE(saw_codec);
}

TEST(OperatorResolutionGuard, TheScannerHelpersHaveKnownAnswers) {
    // The negative controls of the guard itself: the helpers the pins use, on text with known answers.
    EXPECT_EQ(count_identifier(code_only("a(X); b(X);"), "X"), 2u);
    EXPECT_EQ(count_identifier(code_only("a(MyX); b(XY); c(X_1);"), "X"), 0u) << "part of a longer identifier";
    EXPECT_EQ(count_identifier(code_only("// X\n/* X */ const char* s = \"X\"; char c = 'X';"), "X"), 0u)
        << "prose and literals do not count";
    EXPECT_EQ(count_identifier(code_only("E::X == v; E::X"), "X"), 2u) << "a qualified name is the identifier";

    EXPECT_EQ(count_assignments(code_only("w_ = 5; w_ == 5; w_ <= 5; w_ != 5; if (a) w_ = 6;"), "w_"), 2u);
    EXPECT_EQ(count_assignments(code_only("w_(5); xw_ = 5; w_x = 5; // w_ = 7\n"), "w_"), 0u);

    using Args = std::vector<std::string>;
    EXPECT_EQ(call_args(code_only("void f() { enc(a, g(b, c), {1, 2}, w_); }"), "enc").at(0),
              (Args{"a", "g(b, c)", "{1, 2}", "w_"}));
    EXPECT_TRUE(call_args(code_only("inline std::size_t enc(A a, B b) noexcept {}"), "enc").empty())
        << "a definition is not a call";
    EXPECT_TRUE(call_args(code_only("// enc(a, b)\nconst char* s = \"enc(a, b)\";"), "enc").empty());
}

TEST(OperatorResolutionGuard, TheOperatorEventIsNamedOnlyByItsDefinitionAndItsOwners) {
    expect_named_only_in("OrderOperatorResolved",
                         {{kTrail, 2, "the enumerator and its name in audit_event_name()"},
                          {kSink, 2, "the recovery scan recognising the frame, and append_operator_resolution() recognising "
                                     "the one record it may write (R3-0) -- neither constructs one"},
                          {kFlow, 1, "the one frame the tool builds, from a checkpoint and a conclusion (R3a)"}});
}

TEST(OperatorResolutionGuard, OperatorOpenIsNamedByTheSinkHeaderTheToolsFlowAndTheToolsOneOpenAlone) {
    // The trading process must never open a store in the mode that tolerates the capacity bounds. Count only the
    // fact of naming here: the sink header uses it in several places (the enum, the constructor, the three bounds); the
    // tool's flow (R3a) names it to REFUSE any sink that was not opened that way -- it opens nothing itself; the tool
    // (R3b-2, operator_resolution_tool.hpp) is the one place that opens a sink that way, once.
    std::vector<std::string> elsewhere;
    std::size_t in_sink = 0;
    std::size_t in_flow = 0;
    std::size_t in_tool = 0;
    for (const SourceFile& f : production_sources()) {
        const std::size_t n = count_identifier(f.code, "OperatorOpen");
        if (f.rel == kSink) {
            in_sink = n;
        } else if (f.rel == kFlow) {
            in_flow = n;
        } else if (f.rel == kTool) {
            in_tool = n;
        } else if (n != 0) {
            elsewhere.push_back(f.rel);
        }
    }
    for (const std::string& f : elsewhere) {
        ADD_FAILURE() << f << " names OperatorOpen -- only the offline operator tool may, and it is added to this "
                              "guard (with its file) in the slice that introduces it";
    }
    EXPECT_GT(in_sink, 3u) << "the sink header defines the mode and applies it to the three bounds";
    EXPECT_EQ(in_flow, 2u) << "the flow refuses a sink in any other mode, when a session begins and when an order is resolved";
    EXPECT_EQ(in_tool, 1u) << "the tool opens the audit log in this mode in exactly one place";
    // ...and it only compares: the flow builds no sink
    const SourceFile* flow = find_source(kFlow);
    ASSERT_NE(flow, nullptr);
    EXPECT_EQ(call_args(flow->code, "DurableAuditSink").size(), 0u);
    EXPECT_EQ(count_identifier(flow->code, "make_unique"), 0u);
}

TEST(OperatorResolutionGuard, TheOperatorEdgeFunctionIsCalledByTheSharedResolutionRuleAndNothingElse) {
    // R3-0 moved the rule out of the sink: check_resolution() applies it for the reader AND the writer.
    expect_named_only_in("validate_operator_resolution",
                         {{kLifecycle, 1, "the definition"}, {kRules, 1, "check_resolution(): the one place the edge is applied"}});
}

TEST(OperatorResolutionGuard, TheSharedResolutionRuleIsAppliedByTheReaderAndTheWriterAlone) {
    // One rule, two callers, both in the sink: the recovery scan's accepts_operator_resolution() and the writer's
    // append_operator_resolution() -- so a frame the writer lets through is a frame the next start accepts.
    expect_named_only_in("check_resolution", {{kRules, 1, "the definition"},
                                              {kSink, 2, "accepts_operator_resolution() (the reader) and "
                                                         "append_operator_resolution() (the writer's pre-check)"}});
    const SourceFile* sink = find_source(kSink);
    ASSERT_NE(sink, nullptr);
    EXPECT_EQ(count_identifier(function_body(sink->code, "accepts_operator_resolution"), "check_resolution"), 1u);
    EXPECT_EQ(count_identifier(function_body(sink->code, "append_operator_resolution"), "check_resolution"), 1u);
}

TEST(OperatorResolutionGuard, TheOperatorAppendIsCalledByTheToolsFlowAlone) {
    // R3-0 built the writer; R3a is the offline tool that calls it, once, at the end of resolve_order(). Nothing else may.
    expect_named_only_in("append_operator_resolution", {{kSink, 1, "the definition"}, {kFlow, 1, "the one call"}});
    const SourceFile* flow = find_source(kFlow);
    ASSERT_NE(flow, nullptr);
    const std::vector<std::vector<std::string>> calls = call_args(flow->code, "append_operator_resolution");
    ASSERT_EQ(calls.size(), 1u);
    ASSERT_EQ(calls[0].size(), 2u);
    EXPECT_EQ(calls[0][0], "rec");
    EXPECT_EQ(calls[0][1], "append_ref->count()") << "stamped with the exchange time read just before, not a local clock";
    const std::string body = function_body(flow->code, "resolve_order");
    ASSERT_FALSE(body.empty());
    EXPECT_EQ(count_identifier(body, "append_operator_resolution"), 1u);
}

TEST(OperatorResolutionGuard, TheWriteVersionIsAssignedByTheRecoveryScanAndByTheAckedOperatorFrameOnly) {
    std::size_t assignments = 0;
    std::vector<std::string> elsewhere;
    const SourceFile* sink = find_source(kSink);
    ASSERT_NE(sink, nullptr);
    for (const SourceFile& f : production_sources()) {
        const std::size_t any = count_identifier(f.code, "write_version_");
        if (f.rel == kSink) {
            assignments = count_assignments(f.code, "write_version_");
        } else if (any != 0) {
            elsewhere.push_back(f.rel);
        }
    }
    for (const std::string& f : elsewhere) ADD_FAILURE() << f << " names write_version_";
    EXPECT_EQ(assignments, 5u)
        << "the scan selects the recovered version, and each typed writer advances it after durable acknowledgement. "
           "A further assignment is a way to write the first v6 frame of a store without a v6 frame ever having been there "
           "(or to go back to v5 after one)";
    const std::string scan = function_body(sink->code, "run_recovery_scan_impl");
    ASSERT_FALSE(scan.empty());
    EXPECT_EQ(count_assignments(scan, "write_version_"), 1u) << "the first assignment belongs to the recovery scan";
    // Each typed writer advances the version after acknowledgement.
    for (const char* writer : {"append_cancel_prepared", "append_operator_resolution", "append_never_sent", "append_scope_control"}) {
        const std::string append = function_body(sink->code, writer);
        ASSERT_FALSE(append.empty()) << writer;
        EXPECT_EQ(count_assignments(append, "write_version_"), 1u) << "one assignment belongs to " << writer << "()";
        const std::size_t acked_at = append.find("acked()");
        const std::size_t assigned_at = append.find("write_version_ =");
        ASSERT_NE(acked_at, std::string::npos) << writer;
        ASSERT_NE(assigned_at, std::string::npos) << writer;
        EXPECT_LT(acked_at, assigned_at) << writer;
    }
}

TEST(OperatorResolutionGuard, TheOnlyProductionEncoderCallPassesItsOwnVersion) {
    std::size_t total_calls = 0;
    for (const SourceFile& f : production_sources()) {
        const std::vector<std::vector<std::string>> calls = call_args(f.code, "encode_order_event_frame");
        total_calls += calls.size();
        if (calls.empty()) continue;
        EXPECT_EQ(f.rel, kSink) << "a second production caller of encode_order_event_frame(): its version argument "
                                   "decides what ends up in a log";
        for (const std::vector<std::string>& args : calls) {
            ASSERT_EQ(args.size(), 9u) << f.rel << ": (buf, key_id, seq, time_kind, now, record, prev_mac, key, version)";
            EXPECT_EQ(args.back(), "version") << f.rel << ": the version of THIS frame, handed in by append_impl()'s caller";
        }
    }
    EXPECT_EQ(total_calls, 1u);

    // append_impl() is where that version comes from: the store's write version for append_durable() and the proven
    // cancellation restoration, and 6 for the cancel preparation and its resend, operator, and Q23 closure frames.
    const SourceFile* sink = find_source(kSink);
    ASSERT_NE(sink, nullptr);
    const std::vector<std::vector<std::string>> impl_calls = call_args(sink->code, "append_impl");
    ASSERT_EQ(impl_calls.size(), 7u);
    std::size_t with_write_version = 0;
    std::size_t with_v6 = 0;
    for (const std::vector<std::string>& args : impl_calls) {
        ASSERT_EQ(args.size(), 3u) << "(record, now_ms, version)";
        if (args.back() == "write_version_") ++with_write_version;
        if (args.back() == "kFrameFormatVersionV6") ++with_v6;
    }
    EXPECT_EQ(with_write_version, 2u);
    EXPECT_EQ(with_v6, 5u);
    for (const char* writer : {"append_cancel_prepared", "append_operator_resolution", "append_never_sent", "append_scope_control"}) {
        EXPECT_EQ(count_identifier(function_body(sink->code, writer), "kFrameFormatVersionV6"), 2u)
            << writer << ": the append call and the assignment after it";
    }
    // A resend repeats a frame the store already holds: it appends v6 and never advances the store's version.
    const std::string resend = function_body(sink->code, "append_cancel_resend");
    ASSERT_FALSE(resend.empty());
    EXPECT_EQ(count_identifier(resend, "kFrameFormatVersionV6"), 1u);
    EXPECT_EQ(count_identifier(resend, "write_version_"), 0u);
    EXPECT_EQ(count_identifier(function_body(sink->code, "append_durable"), "write_version_"), 1u);
    const std::string not_sent = function_body(sink->code, "append_cancel_not_sent");
    ASSERT_FALSE(not_sent.empty());
    EXPECT_EQ(count_identifier(not_sent, "write_version_"), 1u)
        << "proven pre-write refusal restores the store's current format version";
}

TEST(OperatorResolutionGuard, FormatVersionSixIsNamedOnlyByCodecSinkAndReadOnlyExport) {
    const SourceFile* export_header = find_source(kExport);
    ASSERT_NE(export_header, nullptr) << "the read-only audit export header must be present";
    const std::string verify_body = function_body(export_header->code, "verify_audit_log");
    ASSERT_FALSE(verify_body.empty()) << "the permitted export use must be inside verify_audit_log()";
    EXPECT_EQ(count_identifier(verify_body, "kFrameFormatVersionV6"), 1u)
        << "verify_audit_log() may name v6 once to report the first v6 sequence";
    EXPECT_EQ(count_identifier(export_header->code, "kFrameFormatVersionV6"), 1u)
        << "the export header may not name v6 outside verify_audit_log()";

    std::vector<std::string> problems;
    for (const SourceFile& f : production_sources()) {
        if (count_identifier(f.code, "kFrameFormatVersionV6") == 0) continue;
        if (f.rel != kCodec && f.rel != kSink && f.rel != kExport) problems.push_back(f.rel);
    }
    for (const std::string& f : problems) {
        ADD_FAILURE() << f << " names kFrameFormatVersionV6 -- only the codec, the sink, and the read-only audit export "
                              "verifier may name it";
    }
    // ...and the control-plane records stay at 5: they are written and read strictly against kFrameFormatVersion.
    bool saw_control_plane = false;
    for (const SourceFile& f : production_sources()) {
        if (f.rel != "include/hengyuan/control_plane_frame_codec.hpp") continue;
        saw_control_plane = true;
        EXPECT_GT(count_identifier(f.code, "kFrameFormatVersion"), 0u);
        EXPECT_EQ(count_identifier(f.code, "kFrameFormatVersionV6"), 0u);
    }
    EXPECT_TRUE(saw_control_plane);
}

// --- D5 slice R2: the evidence primitives -----------------------------------------------------------------------------
//
//   6. The two evidence headers are for the offline operator tool (slice R3) and the tests. No production file includes
//      either, except that the response parser includes the decision header it feeds -- so neither can end up in the
//      trading process, and the reconciliation path keeps folding every answer that is not a positive match into
//      QueryOutcome::Inconclusive.
//   7. The decision header allocates nothing and parses nothing: its includes are an exact list, and none of the names that
//      allocate, throw or parse JSON appears in it. (The parser is the other header, and it allocates by design.)
//   8. The frame's machine field is built in one place. The six claim bits are named only by the frame header (which defines
//      them and checks them) and the decision header, and detail::make_absent_detail_code() -- the only builder -- is
//      called by conclude_absent() and nothing else, so no code can write "the fence was satisfied" without conclude_absent()
//      having looked at the evidence.

TEST(OperatorResolutionGuard, TheFunctionBodyHelperHasKnownAnswers) {
    const std::string code = code_only("int f() noexcept { if (x) { y(); } return 1; }\nint g() { z(); }\nint h();\n");
    const std::string f = function_body(code, "f");
    EXPECT_NE(f.find("y()"), std::string::npos);
    EXPECT_NE(f.find("return 1"), std::string::npos);
    EXPECT_EQ(f.find("z()"), std::string::npos) << "the body ends at the matching brace";
    EXPECT_NE(function_body(code, "g").find("z()"), std::string::npos);
    EXPECT_TRUE(function_body(code, "h").empty()) << "a declaration has no body";
    EXPECT_TRUE(function_body(code, "nope").empty());
    EXPECT_EQ(include_lines(code_only("#include <a>\n  #include   <b/c.hpp>\n// #include <d>\nint x;\n")),
              (std::vector<std::string>{"#include <a>", "#include <b/c.hpp>"}));
}

TEST(OperatorResolutionGuard, TheEvidenceHeadersAreIncludedByTheOfflineToolsHeadersAlone) {
    // R2 pinned "nothing includes them but each other"; R3a's tool headers are the offline tool, so they may -- and they are
    // the only ones.
    expect_named_only_in("operator_resolution_evidence",
                         {{kResponse, 1, "the parser produces the verdicts the decision header consumes"},
                          {kPorts, 1, "ExchangeMs, the type of every exchange time the ports speak"},
                          {kBundle, 1, "the verdicts, the fence parameters and the times the evidence file records"},
                          {kFlow, 1, "the fence, the windows and the conclusion"}});
    expect_named_only_in("operator_resolution_response",
                         {{kFlow, 1, "the classifiers of the exchange's answers"},
                          {kTransport, 1, "parse_document() and the unique-member readers the account summary is read with"}});
    ASSERT_NE(find_source(kEvidence), nullptr);
    ASSERT_NE(find_source(kResponse), nullptr);
}

TEST(OperatorResolutionGuard, TheDecisionHeaderAllocatesNothingAndParsesNothing) {
    const SourceFile* f = find_source(kEvidence);
    ASSERT_NE(f, nullptr);
    EXPECT_EQ(include_lines(f->code),
              (std::vector<std::string>{"#include <array>", "#include <cstddef>", "#include <cstdint>", "#include <limits>",
                                        "#include <optional>", "#include <span>", "#include <string_view>",
                                        "#include <hengyuan/operator_resolution_frame.hpp>"}))
        << "an include added here must be argued for: this header is the part of the evidence path that allocates nothing";
    for (const char* word :
         {"simdjson", "vector", "string", "unique_ptr", "shared_ptr", "make_unique", "make_shared", "new", "delete", "malloc",
          "calloc", "realloc", "free", "map", "unordered_map", "set", "list", "deque", "function", "ostream", "istream",
          "iostream", "fstream", "sstream", "printf", "snprintf", "throw", "try", "catch", "exception"}) {
        EXPECT_EQ(count_identifier(f->code, word), 0u) << word;
    }
    // the response header is where the allocating parser lives, and it says so
    const SourceFile* r = find_source(kResponse);
    ASSERT_NE(r, nullptr);
    EXPECT_GT(count_identifier(r->code, "simdjson"), 0u);
}

TEST(OperatorResolutionGuard, TheMachineFieldBuilderIsCalledByTheConclusionAlone) {
    expect_named_only_in("make_absent_detail_code",
                         {{kEvidence, 2, "the definition, and the one call inside conclude_absent()"}});
    const SourceFile* f = find_source(kEvidence);
    ASSERT_NE(f, nullptr);
    const std::string body = function_body(f->code, "conclude_absent");
    ASSERT_FALSE(body.empty());
    EXPECT_EQ(count_identifier(body, "make_absent_detail_code"), 1u) << "the call must be inside conclude_absent()";
    EXPECT_EQ(call_args(f->code, "make_absent_detail_code").size(), 1u);
}

TEST(OperatorResolutionGuard, TheClaimBitsAreNamedOnlyByTheFrameHeaderAndTheDecisionHeader) {
    for (const char* bit : {"kAbsentRequiredBits", "kFenceSatisfied", "kPointQueryUnknownOrder", "kAllOrdersAbsent",
                            "kOpenOrdersAbsent", "kOperatorConfirmed", "kLockHeld", "kWaitedSecondsShift", "kToolVersionShift"}) {
        const std::vector<std::string> files = files_naming(bit);
        for (const std::string& file : files) {
            EXPECT_TRUE(file == kFrame || file == kEvidence)
                << file << " names " << bit << ": a detail_code is built by conclude_absent() and read by "
                           "is_valid_absent_detail_code(), nowhere else";
        }
        EXPECT_FALSE(files.empty()) << bit << " is not named anywhere any more";
    }
}

// --- D5 slice R3a: the offline tool's procedure -------------------------------------------------------------------------------
//
//   9. The tool's headers belong to the tool. Nothing in the trading process includes the flow, the ports or the bundle, and
//      the confirmation header (which holds the grammar the typed phrase is made of) is included only by the tool's headers.
//  10. The shared rule is asked in the right order: the flow asks about the ORDER (check_order_resolvable) before it waits and
//      before it queries; only the writer and the reader ask about a FRAME (check_resolution / check_frame).
//  11. The one frame the tool writes is built from the checkpoint and the conclusion: its machine field is assigned once, from
//      conclude_absent()'s result, and conclude_absent() is asked exactly twice (without the operator's word, then with it).
//  12. The confirmation header is the allocation-free part of the tool: its includes are an exact list.

TEST(OperatorResolutionGuard, TheToolsHeadersAreIncludedByTheToolAlone) {
    expect_named_only_in("operator_resolution_flow", {{kTool, 1, "the tool wraps the flow: one session and one resolve_order() (R3b-2)"}});
    expect_named_only_in("operator_resolution_ports", {{kFlow, 1, "the flow reaches the world through the ports"},
                                                       {kTransport, 1, "the exchange port it implements"},
                                                       {kTerminal, 1, "the console and the evidence directory it implements (R3b-2)"},
                                                       {kFreeze, 1, "the exchange port it puts around the real one"},
                                                       {kTool, 1, "the exchange, the console and the sleep it is handed (R3b-2)"}});
    expect_named_only_in("operator_resolution_bundle", {{kFlow, 1, "the flow builds the evidence file"}});
    expect_named_only_in("operator_resolution_confirmation",
                         {{kPorts, 1, "OperatorLineResult, what the console port returns"},
                          {kBundle, 1, "environment_name() and the digest grammar"},
                          {kFlow, 1, "the phrase and its judge"},
                          {kTransport, 1, "is_ascii_alnum(), for the tokens of the account summary"},
                          {kCli, 1, "the grammars of the order id and the label, and OperatorEnvironment (R3b-2)"},
                          {kTerminal, 1, "OperatorLineReader and is_ascii_alnum() (R3b-2)"}});
    for (const char* f : {kFlow, kPorts, kBundle, kConfirmation}) ASSERT_NE(find_source(f), nullptr) << f;
}

TEST(OperatorResolutionGuard, TheFlowAsksAboutTheOrderAndOnlyTheWriterAndTheReaderAskAboutTheFrame) {
    expect_named_only_in("check_order_resolvable", {{kRules, 2, "the definition and its one call inside check_resolution()"},
                                                    {kFlow, 2, "resolve_order() before it waits, and list_unresolved_orders()"}});
    expect_named_only_in("check_frame", {{kRules, 2, "the definition and its one call inside check_resolution()"}});
    const SourceFile* flow = find_source(kFlow);
    ASSERT_NE(flow, nullptr);
    const std::string body = function_body(flow->code, "resolve_order");
    ASSERT_FALSE(body.empty());
    // the order is judged before the first exchange request of any kind, and before the first sleep
    const std::size_t asked = body.find("check_order_resolvable");
    const std::size_t first_read = body.find("exchange.");
    const std::size_t first_sleep = body.find("sleep_for");
    ASSERT_NE(asked, std::string::npos);
    ASSERT_NE(first_read, std::string::npos);
    ASSERT_NE(first_sleep, std::string::npos);
    EXPECT_LT(asked, first_read);
    EXPECT_LT(asked, first_sleep);
}

// D5 / R3b-3 (blueprint L-50): the control-plane log's answer is "every snapshot agrees", which does not say that this is the log that
// was in use when the order was placed. The tool therefore never takes a symbol name straight from the log: it asks through
// symbol_for_order(), which measures the log's first naming of the id against the order's own send time. The pins below keep that the
// only way in (the listing and the resolution share it, so neither can say "can be resolved" for what the other refuses) and keep the
// send time the one the allOrders interval is built from. The one other reader, bind_recorded_symbol_names() (FI-039), only holds a
// symbol registry to the log's names before its first refresh: it can make a run refuse to start, and names nothing to the exchange.
TEST(OperatorResolutionGuard, TheSymbolOfAnOrderIsAskedOfTheLogOnlyThroughTheJudgeThatMeasuresItAgainstTheOrdersSendTime) {
    constexpr const char* kControlPlaneSink = "include/hengyuan/control_plane_log_sink.hpp";
    expect_named_only_in("recovered_symbol_name", {{kControlPlaneSink, 1, "the definition"},
                                                   {"include/hengyuan/store_control_log.hpp", 1, "bind_recorded_symbol_names()"},
                                                   {kFlow, 1, "symbol_for_order(), the one place the tool asks"}});
    expect_named_only_in("symbol_for_order", {{kFlow, 3, "the definition, resolve_order() and list_unresolved_orders()"}});
    expect_named_only_in("frame_anchor_of", {{kFlow, 3, "the definition, symbol_for_order() and resolve_order()"}});
    expect_named_only_in("earliest_send_anchor", {{kEvidence, 2, "the definition and its one call inside all_orders_range()"},
                                                  {kFlow, 1, "symbol_for_order()"}});

    const SourceFile* flow = find_source(kFlow);
    const SourceFile* evidence = find_source(kEvidence);
    ASSERT_NE(flow, nullptr);
    ASSERT_NE(evidence, nullptr);

    // the judge: the log's answer, the order's earliest anchor made of the CHECKPOINT's own frame time and id, a plausible naming time
    const std::string judge = function_body(flow->code, "symbol_for_order");
    ASSERT_FALSE(judge.empty());
    EXPECT_NE(judge.find("recovered_symbol_name"), std::string::npos);
    EXPECT_NE(judge.find("is_plausible"), std::string::npos);
    EXPECT_NE(judge.find("NotNamedAtOrderTime"), std::string::npos);
    const auto anchor_calls = call_args(judge, "earliest_send_anchor");
    ASSERT_EQ(anchor_calls.size(), 1u);
    const std::vector<std::string> anchor_args{"frame_anchor_of(cp)", "cp.client_order_id.view()"};
    EXPECT_EQ(anchor_calls[0], anchor_args) << "the order's send time is made of what the audit log recorded, nothing the operator typed";

    // the interval allOrders covers starts from the very same anchor
    const std::string range = function_body(evidence->code, "all_orders_range");
    ASSERT_FALSE(range.empty());
    const auto range_calls = call_args(range, "earliest_send_anchor");
    ASSERT_EQ(range_calls.size(), 1u);
    const std::vector<std::string> range_args{"frame_anchor", "client_order_id"};
    EXPECT_EQ(range_calls[0], range_args);

    // both users of the judge go through it before they do anything else with the name; the resolution before any request or wait
    const std::string resolve = function_body(flow->code, "resolve_order");
    const std::string listing = function_body(flow->code, "list_unresolved_orders");
    ASSERT_FALSE(resolve.empty());
    ASSERT_FALSE(listing.empty());
    EXPECT_EQ(call_args(listing, "symbol_for_order").size(), 1u);
    const auto resolve_calls = call_args(resolve, "symbol_for_order");
    ASSERT_EQ(resolve_calls.size(), 1u);
    const std::vector<std::string> judge_args{"names", "cp"};
    EXPECT_EQ(resolve_calls[0], judge_args);
    EXPECT_EQ(call_args(listing, "symbol_for_order")[0], judge_args);
    const std::size_t judged = resolve.find("symbol_for_order");
    const std::size_t first_read = resolve.find("exchange.");
    const std::size_t first_sleep = resolve.find("sleep_for");
    ASSERT_NE(judged, std::string::npos);
    ASSERT_NE(first_read, std::string::npos);
    ASSERT_NE(first_sleep, std::string::npos);
    EXPECT_LT(judged, first_read);
    EXPECT_LT(judged, first_sleep);
}

TEST(OperatorResolutionGuard, TheFrameTheToolWritesIsMadeOfTheCheckpointAndTheConclusionAlone) {
    const SourceFile* flow = find_source(kFlow);
    ASSERT_NE(flow, nullptr);
    const std::string body = function_body(flow->code, "resolve_order");
    ASSERT_FALSE(body.empty());
    const std::string squeezed = squeeze(body);
    EXPECT_EQ(count_identifier(body, "conclude_absent"), 2u) << "once without the operator's word (to know whether to ask), once with";
    EXPECT_EQ(count_assignments(body, "rec.detail_code"), 1u);
    EXPECT_NE(squeezed.find("rec.detail_code = fin.detail_code;"), std::string::npos)
        << "the machine field is the conclusion's, never built by the flow";
    // the identity of the frame is the checkpoint's, field by field
    for (const char* assignment : {"rec.mode = cp.mode;", "rec.symbol_id = cp.symbol_id;", "rec.price_ticks = cp.intended_price_ticks;",
                                   "rec.qty_ticks = cp.intended_qty_ticks;", "rec.side = cp.side;"}) {
        EXPECT_NE(squeezed.find(assignment), std::string::npos) << assignment;
    }
    // the operator's word reaches the conclusion only after the judge said Confirmed
    EXPECT_EQ(count_assignments(body, "in.operator_confirmed"), 2u) << "false before the prompt, true after the judge";
    const std::size_t judged = body.find("ConfirmationVerdict::Confirmed");
    const std::size_t set_true = body.find("in.operator_confirmed = true");
    ASSERT_NE(judged, std::string::npos);
    ASSERT_NE(set_true, std::string::npos);
    EXPECT_LT(judged, set_true);
    // nothing in the flow builds a machine field of its own
    EXPECT_EQ(count_identifier(flow->code, "make_absent_detail_code"), 0u);
    EXPECT_EQ(count_identifier(flow->code, "kAbsentRequiredBits"), 0u);
}

TEST(OperatorResolutionGuard, TheConfirmationHeaderAllocatesNothing) {
    const SourceFile* f = find_source(kConfirmation);
    ASSERT_NE(f, nullptr);
    EXPECT_EQ(include_lines(f->code),
              (std::vector<std::string>{"#include <array>", "#include <chrono>", "#include <cstddef>", "#include <cstdint>",
                                        "#include <string_view>", "#include <hengyuan/account_truth.hpp>",
                                        "#include <hengyuan/operator_confirmation_gate.hpp>",
                                        "#include <hengyuan/operator_input_reader.hpp>", "#include <hengyuan/order_lifecycle.hpp>"}))
        << "an include added here must be argued for: this header is the part of the tool that allocates nothing";
    // `= delete;` declares a function away (OperatorLineReader's copy operations); it is not the expression that frees memory.
    const std::string squeezed = squeeze(f->code);
    std::size_t deleted_functions = 0;
    for (std::size_t at = squeezed.find("= delete;"); at != std::string::npos; at = squeezed.find("= delete;", at + 1)) {
        ++deleted_functions;
    }
    EXPECT_EQ(deleted_functions, 2u);
    for (const char* word : {"vector", "string", "unique_ptr", "shared_ptr", "make_unique", "make_shared", "new", "delete", "malloc",
                             "calloc", "realloc", "free", "map", "unordered_map", "set", "list", "deque", "function", "ostream",
                             "istream", "iostream", "fstream", "sstream", "printf", "snprintf", "throw", "try", "catch", "exception"}) {
        const std::size_t allowed = std::string_view(word) == "delete" ? deleted_functions : 0u;
        EXPECT_EQ(count_identifier(f->code, word), allowed) << word;
    }
}

// --- D5 slice R3b-1: the offline tool's real exchange port ----------------------------------------------------------------------
//
//  13. The transport header belongs to the tool: only the tool's real exchange (R3b-2) includes it, and the command line's entry point.
//  14. The client's raw reads are named by the client (their definitions) and the transport header (their one call each) alone, and
//      the client's one signed-GET helper is named only by the four reads: a fifth raw read, or a trading-path caller of one, is a review item.
//  15. The transport header reaches the exchange through those raw reads and nothing else: no order, no listenKey, no exchangeInfo, no HTTP
//      verb of its own.
//  16. The flow asks the exchange which account the key belongs to once, after the refusals that need no traffic and BEFORE the first wait or
//      evidence request, and refuses unless it is the stated uid; the ports have no free-text account summary left to trust.

TEST(OperatorResolutionGuard, TheTransportHeaderIsIncludedByTheToolsRealExchangeAndItsEntryPointAlone) {
    expect_named_only_in("operator_resolution_transport",
                         {{kRealExchange, 1, "the port it builds over the client, and RealSleeper's header (R3b-2)"},
                          {kMain, 1, "RealSleeper, the real wait (R3b-2)"}});
    ASSERT_NE(find_source(kTransport), nullptr);
}

TEST(OperatorResolutionGuard, TheClientsRawReadsAreNamedByTheClientAndTheTransportHeaderAlone) {
    for (const char* name : {"fetch_order_raw", "fetch_all_orders_raw", "fetch_open_orders_raw", "fetch_account_raw"}) {
        expect_named_only_in(name, {{kClient, 1, "the definition"}, {kTransport, 1, "the port's one call"}});
    }
    expect_named_only_in("read_server_time", {{kClient, 1, "the definition"}, {kTransport, 1, "the port's one clock reading"},
                                              {"src/live_submit_preflight_harness.cpp", 1, "the probe of a passed freeze (L4 7.3.1): unsigned"}});
    expect_named_only_in("signed_get_raw", {{kClient, 5, "the definition and the four reads"}});
}

TEST(OperatorResolutionGuard, TheTransportHeaderReachesTheExchangeOnlyThroughTheRawReads) {
    const SourceFile* f = find_source(kTransport);
    ASSERT_NE(f, nullptr);
    for (const char* name : {"submit_order", "submit_order_adapter", "orchestrate_submit", "SubmitPort", "SubmitFn", "create_listen_key",
                             "keepalive_listen_key", "close_listen_key", "fetch_exchange_info", "sync_clock", "fetch_account",
                             "query_order_adapter", "verb", "http", "fetch_signed_raw_coro", "fetch_signed_body_coro", "co_spawn",
                             "io_context", "PrivateRestEndpoint", "reserve_budget", "no_tracker_permit"}) {
        EXPECT_EQ(count_identifier(f->code, name), 0u) << name << ": the port may only ask the client's raw reads";
    }
    EXPECT_GT(count_identifier(f->code, "BinancePrivateRestClient"), 0u);
}

TEST(OperatorResolutionGuard, TheFlowChecksTheAccountOnceBeforeTheWaitAndBeforeAnyEvidenceRead) {
    const SourceFile* flow = find_source(kFlow);
    ASSERT_NE(flow, nullptr);
    const std::string body = function_body(flow->code, "resolve_order");
    ASSERT_FALSE(body.empty());
    const std::string squeezed = squeeze(body);

    std::size_t asks = 0;
    for (std::size_t at = body.find("exchange.account()"); at != std::string::npos; at = body.find("exchange.account()", at + 1)) ++asks;
    EXPECT_EQ(asks, 1u) << "one request for the account, asked once";
    const std::size_t asked = body.find("exchange.account()");
    ASSERT_NE(asked, std::string::npos);
    for (const char* later : {"exchange.server_time()", "sleep_for", "exchange.query_order(", "exchange.all_orders(", "exchange.open_orders()"}) {
        const std::size_t at = body.find(later);
        ASSERT_NE(at, std::string::npos) << later;
        EXPECT_LT(asked, at) << "the account is asked before " << later;
    }
    // after the order was judged and the range checked: what needs no traffic is refused without any
    EXPECT_LT(body.find("check_order_resolvable"), asked);
    EXPECT_LT(body.find("plan_all_orders_windows"), asked);

    // refused unless the exchange named the uid and it is the stated one -- both refusals before the first wait
    EXPECT_NE(squeezed.find("if (!account.uid) {"), std::string::npos);
    EXPECT_NE(squeezed.find("if (*account.uid != req.account_uid) {"), std::string::npos);
    EXPECT_EQ(count_identifier(body, "AccountUnverified"), 1u);
    EXPECT_EQ(count_identifier(body, "AccountUidMismatch"), 1u);
    EXPECT_LT(body.find("ResolveStatus::AccountUnverified"), body.find("sleep_for"));
    EXPECT_LT(body.find("ResolveStatus::AccountUidMismatch"), body.find("sleep_for"));
    // and what the exchange reported goes into the evidence file, next to what the operator stated
    EXPECT_NE(squeezed.find("header.account_uid_reported = account.uid;"), std::string::npos);
    EXPECT_NE(squeezed.find("header.account_uid_claimed = req.account_uid;"), std::string::npos);
}

TEST(OperatorResolutionGuard, ThePortsHaveNoFreeTextAccountSummaryLeft) {
    const SourceFile* ports = find_source(kPorts);
    ASSERT_NE(ports, nullptr);
    EXPECT_EQ(count_identifier(ports->code, "account_summary"), 0u) << "the account comes back as an AccountView: a uid and a composed line";
    EXPECT_GE(count_identifier(ports->code, "AccountView"), 2u);
}

// --- D5 slice R3b-2: the offline tool's command line ----------------------------------------------------------------------------
//
//  17. The tool's headers and entry point are a closed set: each is included by exactly the files that need it; the three headers that need
//      no Boost have an exact include list (so nothing heavy, and nothing of the trading path, comes in unnoticed); the entry point is a
//      thin main() that connects them to the process.
//  18. The two operator bindings are used by the resolver. The Testnet binding is also used by the reset drill.
//      The factories alone construct the read-only bindings, and the resolver uses only those factories.
//  19. The order of events in the tool: the exchange (credentials) is asked for before the key material is read, the KEK is wiped once the ring
//      holds it, both logs are open -- the audit log in OperatorOpen mode -- before the session begins, --list never begins one, and the
//      procedure runs once.
//  20. The evidence directory is only ever created exclusively and made durable before it says so.

namespace {

const char* const kToolFiles[] = {kCli, kTerminal, kTool, kRealExchange, kMain};

}  // namespace

TEST(OperatorResolutionGuard, TheToolsOwnHeadersAreIncludedByTheCommandLineAlone) {
    expect_named_only_in("operator_resolution_cli", {{kTool, 1, "the options and the grammar the tool runs with"}});
    expect_named_only_in("operator_resolution_terminal",
                         {{kTool, 1, "the evidence directory the tool stores into"}, {kMain, 1, "the real console"}});
    expect_named_only_in("operator_resolution_freeze", {{kTool, 1, "the exchange port the flow gets, which keeps the 429/418 freeze in the log"}});
    expect_named_only_in("operator_resolution_tool",
                         {{kRealExchange, 1, "ExchangeProvider, the interface the real exchange implements"}, {kMain, 1, "run_operator_tool()"}});
    expect_named_only_in("operator_resolution_real_exchange", {{kMain, 1, "the real provider"}});
    for (const char* f : kToolFiles) ASSERT_NE(find_source(f), nullptr) << f;
}

TEST(OperatorResolutionGuard, TheBoostFreeHeadersOfTheToolHaveAnExactIncludeList) {
    const SourceFile* cli = find_source(kCli);
    const SourceFile* terminal = find_source(kTerminal);
    const SourceFile* tool = find_source(kTool);
    ASSERT_NE(cli, nullptr);
    ASSERT_NE(terminal, nullptr);
    ASSERT_NE(tool, nullptr);
    EXPECT_EQ(include_lines(cli->code),
              (std::vector<std::string>{"#include <array>", "#include <cstddef>", "#include <cstdint>", "#include <limits>", "#include <optional>",
                                        "#include <span>", "#include <string>", "#include <string_view>",
                                        "#include <hengyuan/operator_resolution_confirmation.hpp>"}))
        << "an include added here must be argued for: this header parses a command line and does nothing else";
    // The bounded Windows console editor uses a fixed echo buffer, standard algorithms, and Win32 input and screen buffers.
    EXPECT_EQ(include_lines(terminal->code),
              (std::vector<std::string>{"#include <algorithm>", "#include <array>", "#include <chrono>", "#include <cstddef>", "#include <cstdint>",
                                        "#include <cstdio>", "#include <filesystem>", "#include <string>",
                                        "#include <string_view>", "#include <system_error>", "#include <utility>",
                                        "#include <hengyuan/durable_audit_export.hpp>", "#include <hengyuan/operator_input_reader.hpp>",
                                        "#include <hengyuan/operator_resolution_confirmation.hpp>",
                                        "#include <hengyuan/operator_resolution_ports.hpp>", "#include <windows.h>", "#include <fcntl.h>",
                                        "#include <unistd.h>"}))
        << "an include added here must be argued for: this header moves bytes to a terminal and a directory";
    EXPECT_EQ(include_lines(tool->code),
              (std::vector<std::string>{"#include <array>", "#include <chrono>", "#include <cstddef>", "#include <cstdint>",
                                        "#include <filesystem>", "#include <memory>", "#include <span>", "#include <string>",
                                        "#include <string_view>", "#include <system_error>", "#include <vector>",
                                        "#include <hengyuan/control_plane_log_sink.hpp>", "#include <hengyuan/durable_audit_export.hpp>",
                                        "#include <hengyuan/durable_audit_sink.hpp>", "#include <hengyuan/kek_loader.hpp>",
                                        "#include <hengyuan/key_ring.hpp>", "#include <hengyuan/operator_resolution_cli.hpp>",
                                        "#include <hengyuan/operator_resolution_flow.hpp>", "#include <hengyuan/operator_resolution_freeze.hpp>",
                                        "#include <hengyuan/operator_resolution_ports.hpp>",
                                        "#include <hengyuan/operator_resolution_terminal.hpp>", "#include <hengyuan/secure_wipe.hpp>",
                                        "#include <hengyuan/store_binding.hpp>", "#include <hengyuan/store_control_log.hpp>"}))
        << "an include added here must be argued for: this header is the tool without its exchange (and store_binding.hpp is the READ side of "
           "the store's binding: the writer is not on this list, and is pinned absent below)";
    for (const SourceFile* f : {cli, terminal, tool}) {
        for (const char* word : {"boost", "asio", "beast", "ssl", "OpenSSL", "BinancePrivateRestClient", "BinanceExchangeReadPort",
                                 "EnvironmentBinding", "BoundHmacCredentials", "SecureEnvLoader", "RealSleeper"}) {
            EXPECT_EQ(count_identifier(f->code, word), 0u) << f->rel << " names " << word;
        }
    }
}

// Every signed request of the flow goes through this port, and none may leave it without the record of a freeze it was answered with.
TEST(OperatorResolutionGuard, TheFreezeKeepingPortSavesAfterEverySignedRequestAndKnowsNoClient) {
    const SourceFile* f = find_source(kFreeze);
    ASSERT_NE(f, nullptr);
    EXPECT_EQ(include_lines(f->code),
              (std::vector<std::string>{"#include <chrono>", "#include <cstddef>", "#include <cstdint>", "#include <optional>", "#include <string>",
                                        "#include <string_view>", "#include <hengyuan/durable_rate_freeze.hpp>",
                                        "#include <hengyuan/operator_resolution_ports.hpp>"}));
    const std::string code = squeeze(f->code);
    for (const char* read : {"saved(exchange_.query_order(symbol, client_order_id))", "saved(exchange_.all_orders(symbol, start, end, limit))",
                             "saved(exchange_.open_orders())", "saved(exchange_.account())"}) {
        EXPECT_NE(code.find(read), std::string::npos) << read;
    }
    for (const char* name : {"query_order", "all_orders", "open_orders", "account"}) {
        EXPECT_EQ(count_identifier(f->code, name), 2u) << name << ": the override and its one call";
    }
    EXPECT_NE(squeeze(function_body(f->code, "~FreezeKeepingExchange")).find("(void)save();"), std::string::npos);
}

TEST(OperatorResolutionGuard, NothingOfTheToolReachesTheTradingPath) {
    for (const char* f : kToolFiles) {
        const SourceFile* src = find_source(f);
        ASSERT_NE(src, nullptr) << f;
        for (const char* name : {"submit_order", "submit_order_adapter", "orchestrate_submit", "SubmitPort", "SubmitFn", "SubmitAdapterContext",
                                 "make_binance_submit_port", "create_listen_key", "keepalive_listen_key", "close_listen_key",
                                 "fetch_exchange_info", "sync_clock", "fetch_account", "query_order_adapter", "query_order", "place_order",
                                 "fetch_signed_raw_coro", "fetch_signed_body_coro", "fetch_order_raw", "fetch_all_orders_raw",
                                 "fetch_open_orders_raw", "fetch_account_raw", "read_server_time", "PrivateRestEndpoint"}) {
            EXPECT_EQ(count_identifier(src->code, name), 0u) << f << " names " << name << ": the tool reaches the exchange through the port alone";
        }
    }
}

TEST(OperatorResolutionGuard, ReadOnlyBindingsAreLimitedToTheResolverAndResetModes) {
    expect_named_only_in("operator_testnet", {{kEnvironment, 1, "the definition"}, {kRealExchange, 1, "the resolver"},
                                             {kPreflightHarness, 1, "the reset drill"}});
    const SourceFile* harness = find_source(kPreflightHarness);
    ASSERT_NE(harness, nullptr);
    EXPECT_NE(function_body(harness->code, "main").find("reset_drill ? EnvironmentBinding::operator_testnet()"),
              std::string::npos);
    EXPECT_NE(function_body(harness->code, "main").find("production_reset ? EnvironmentBinding::operator_production()"),
              std::string::npos);
    expect_named_only_in("operator_production", {{kEnvironment, 1, "the definition"}, {kRealExchange, 1, "the resolver"},
                                                {kPreflightHarness, 1, "the persistent reset process"}});
    expect_named_only_in("with_credential_env_keys", {{kEnvironment, 4, "the definition, the two operator factories, and the Testnet scope factory"}});
    // ...and nothing of the tool names the TRADING factories: it cannot ask for the key that places orders
    for (const char* f : kToolFiles) {
        const SourceFile* src = find_source(f);
        ASSERT_NE(src, nullptr) << f;
        EXPECT_EQ(count_identifier(src->code, "testnet"), 0u) << f << " names EnvironmentBinding::testnet()";
        EXPECT_EQ(count_identifier(src->code, "production"), 0u) << f << " names EnvironmentBinding::production()";
    }
    const SourceFile* real = find_source(kRealExchange);
    ASSERT_NE(real, nullptr);
    EXPECT_EQ(count_identifier(real->code, "load_and_bind_credentials"), 1u);
    EXPECT_EQ(count_identifier(real->code, "make_unique"), 2u) << "the client and the port, and nothing that builds a second client";
    EXPECT_EQ(count_identifier(real->code, "BinancePrivateRestClient"), 3u) << "the make_unique, the accessor and the member";
    // the order inside open(): the credentials are bound, THEN the loader (which holds the secret in the clear) is wiped; the client is charged
    // on the tracker and takes the configuration it was given, with the environment's own host
    const std::string open_body = function_body(real->code, "open");
    ASSERT_FALSE(open_body.empty());
    const std::size_t bound = open_body.find("load_and_bind_credentials(");
    const std::size_t wiped = open_body.find("loader_.wipe()");
    ASSERT_NE(bound, std::string::npos);
    ASSERT_NE(wiped, std::string::npos);
    EXPECT_LT(bound, wiped) << "the loader is wiped once the credentials hold their own copies";
    EXPECT_NE(squeeze(open_body).find("std::make_unique<BinancePrivateRestClient>(*binding, std::move(credentials), freeze_, &tracker_, "
                                      "EndpointWeightTable{}, client_config_);"),
              std::string::npos)
        << "the client is built from the binding of the chosen environment, obeys the 429/418 freeze of this run, charges the tracker and takes the "
           "configuration it was given";
    EXPECT_EQ(count_identifier(open_body, "TrustStoreCheck"), 1u);
}

TEST(OperatorResolutionGuard, TheToolTakesTheExchangeFirstThenTheKeysThenBothLogsAndOnlyThenBeginsTheSession) {
    const SourceFile* tool = find_source(kTool);
    ASSERT_NE(tool, nullptr);
    const std::string body = function_body(tool->code, "run_parsed");
    ASSERT_FALSE(body.empty());
    const std::string squeezed = squeeze(body);

    std::size_t last = 0;
    const auto next = [&](std::string_view needle) {
        const std::size_t at = body.find(needle, last);
        EXPECT_NE(at, std::string::npos) << needle << " is missing, or comes before the step it must follow";
        if (at != std::string::npos) last = at;
        return at;
    };
    next("env.exchange.open(");   // the credentials first, before any log is touched
    next("kek.load(");            // then the key material
    next("std::make_unique<KeyRing>(");
    next("kek.wipe()");           // the ring holds its own copy: the loader's is gone before another file is read
    next("read_file_bounded(");
    next("load_audit_key_file(");
    next("is_existing_file(options.audit_log)");  // a missing log is never created by opening it
    next("is_existing_file(options.control_log)");
    next("DurableAuditSink audit(");  // the lock
    next("ControlPlaneLogSink names(");
    next("read_store_binding(");  // D5 / R5: the store's binding, read once both logs are open and checked
    next("if (!resolve)");  // --list stops here
    next("FreezeKeepingExchange keeping(*exchange, env.exchange.freeze(), env.exchange.clock(), env.exchange.host(), names, env.sleeper, err);");
    next("if (!keeping.pass_recorded_freeze()) return exit_code_of(ToolExit::Frozen);");  // a recorded 429/418 freeze: before anything signed
    next("OperatorPorts ports{keeping, env.sleeper, out, evidence};");                    // the flow has no other way to the exchange
    next("begin_operator_session(");  // the fence reference: after the lock
    next("resolve_order(");
    next("keeping.save()");  // before the exit code is decided
    EXPECT_NE(squeezed.find("if (resolve && !same_file(options.control_log, store_control_log_path(options.audit_log))) {"), std::string::npos)
        << "the freeze is recorded in the store's own control-plane log and nowhere else";

    EXPECT_NE(squeezed.find("DurableAuditSink audit(options.audit_log, *ring, options.audit_key_id, kMaxIntentOrphans, "
                            "AuditSinkOpenMode::OperatorOpen);"),
              std::string::npos)
        << "the audit log is opened in OperatorOpen mode, with the key id the command line gave";
    EXPECT_NE(squeezed.find("if (resolve) { exchange = env.exchange.open(options, env.sleeper, err);"), std::string::npos)
        << "the credentials are asked for in resolve mode only";
    EXPECT_NE(squeezed.find("if (!resolve) { print_unresolved_orders(audit, names, binding, out); return exit_code_of(ToolExit::Ok); }"),
              std::string::npos)
        << "--list prints (the binding with it) and stops: no session, no exchange";
    // the plaintext HMAC key block the key check looked at is wiped in the same lambda that read it
    const std::size_t looked = body.find("ring->active_key(");
    const std::size_t scrubbed = body.find("secure_wipe(");
    ASSERT_NE(looked, std::string::npos);
    ASSERT_NE(scrubbed, std::string::npos);
    EXPECT_LT(looked, scrubbed);
    EXPECT_EQ(count_identifier(body, "secure_wipe"), 1u);
    EXPECT_EQ(count_identifier(body, "begin_operator_session"), 1u);
    EXPECT_EQ(count_identifier(body, "resolve_order"), 1u) << "one order per run";
    EXPECT_EQ(count_identifier(body, "OperatorOpen"), 1u);
    EXPECT_EQ(count_identifier(body, "KekLoader"), 1u);
    EXPECT_EQ(count_identifier(body, "DurableAuditSink"), 1u);
    EXPECT_EQ(count_identifier(body, "ControlPlaneLogSink"), 1u);
    // the audit log's constructor is the only way the tool takes the lock; nothing else in the tool constructs a sink
    EXPECT_EQ(count_identifier(tool->code, "DurableAuditSink"), 2u) << "the listing's parameter and the one construction";
}

TEST(OperatorResolutionGuard, TheEvidenceDirectoryIsCreatedExclusivelyAndFlushedBeforeItSaysSo) {
    const SourceFile* terminal = find_source(kTerminal);
    ASSERT_NE(terminal, nullptr);
    EXPECT_GE(count_identifier(terminal->code, "ExclusiveOutputFile"), 1u);
    for (const char* word : {"ofstream", "fopen", "freopen", "rename", "CreateFileA", "CreateFileW", "CreateFile", "trunc", "truncate",
                             "create_directories", "copy", "copy_file"}) {
        EXPECT_EQ(count_identifier(terminal->code, word), 0u) << word << ": the evidence file is created exclusively or not at all";
    }
    EXPECT_EQ(count_identifier(terminal->code, "remove"), 1u) << "only the cleanup of a file whose directory entry could not be made durable";
    EXPECT_EQ(count_identifier(terminal->code, "create_directory"), 1u) << "one level";
    EXPECT_EQ(count_identifier(terminal->code, "fsync"), 1u) << "the directory; the file itself is flushed by ExclusiveOutputFile::commit()";
    const std::string body = function_body(terminal->code, "store");
    ASSERT_FALSE(body.empty());
    std::size_t last = 0;
    for (const char* needle : {"path_for(", "ensure_directory()", "file.create(", "file.write(", "file.commit()", "sync_directory()"}) {
        const std::size_t at = body.find(needle, last);
        ASSERT_NE(at, std::string::npos) << needle;
        last = at;
    }
    EXPECT_NE(squeeze(body).find("!= ExclusiveOutputFile::OpenStatus::Ok) return false;"), std::string::npos)
        << "an existing file is a refusal, whatever the reason the create failed";
}

TEST(OperatorResolutionGuard, TheEntryPointIsAThinMainThatNamesNoStoreAndNoKey) {
    const SourceFile* main_cpp = find_source(kMain);
    ASSERT_NE(main_cpp, nullptr);
    EXPECT_EQ(count_identifier(main_cpp->code, "run_operator_tool"), 1u);
    for (const char* name : {"OperatorOpen", "DurableAuditSink", "ControlPlaneLogSink", "KeyRing", "KekLoader", "SecureEnvLoader", "resolve_order",
                             "begin_operator_session", "append_operator_resolution", "BinancePrivateRestClient", "EnvironmentBinding",
                             "BoundHmacCredentials", "TrustStoreCheck", "Skip", "PrivateRestConfig", "getenv", "system", "exit", "abort"}) {
        EXPECT_EQ(count_identifier(main_cpp->code, name), 0u) << name;
    }
    const std::string body = function_body(main_cpp->code, "main");
    ASSERT_FALSE(body.empty());
    EXPECT_LE(std::count(body.begin(), body.end(), '\n'), 20) << "main() only connects the headers to the process";
    EXPECT_NE(squeeze(body).find("std::vector<std::string_view> args; args.reserve(argc > 1 ? static_cast<std::size_t>(argc - 1) : 0u); "
                                 "for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]); StdConsole out(stdout); StdConsole err(stderr); "
                                 "RealSleeper sleeper; RealExchangeProvider exchange; ToolEnvironment env{out, err, sleeper, exchange}; "
                                 "return run_operator_tool(args, env);"),
              std::string::npos)
        << "the arguments without the program name, the dialogue on stdout, the diagnostics on stderr, the real wait, the real exchange with its "
           "default configuration and a trust store that is Required, and the exit code is the tool's";
}

// --- D5 slice R5: the store's binding (store_binding.hpp reads and judges, store_binding_writer.hpp writes) -----------------------------
//
//  21. The tool reads a binding and never makes one. The write side (bind_store(), ensure_store_binding()) is included by exactly one production
//      source: the trading process's wiring, the private-stream pipeline (M5a-2b), whose one call passes the store and the uid the EXCHANGE reported --
//      and none of the offline tool's sources names anything that writes a binding or a tip anchor. The pipeline's method is called by exactly one
//      process so far, the preflight harness (M5b-1), once, with the uid it read from the exchange itself.
//  22. The binding is read once, by the tool, with the audit sink's own identity, and judged once, by the flow, right after the account
//      check and before any wait or evidence read; everything not explicitly allowed is a refusal.
//  23. A store's history is decided in one place: the writer asks the sink how many frames it holds, and refuses to bind a Production store
//      that has any.

namespace {

constexpr const char* kBinding = "include/hengyuan/store_binding.hpp";
constexpr const char* kBindingWriter = "include/hengyuan/store_binding_writer.hpp";
constexpr const char* kPipelineFile = "include/hengyuan/private_stream_pipeline.hpp";
constexpr const char* kPreparedDrill = "src/hy_r6_prepare_drill.cpp";

const char* const kOperatorFiles[] = {kFrame, kRules, kEvidence, kResponse, kConfirmation, kPorts,        kBundle,
                                      kFlow,  kTransport, kCli,  kTerminal,     kFreeze,       kTool,         kRealExchange, kMain};

}  // namespace

TEST(OperatorResolutionGuard, TheToolReadsABindingAndNothingOfItEverWritesOne) {
    // The prepared-drill generator binds only its newly created synthetic Testnet store, using the explicit fixture uid. The production pipeline checks below remain unchanged.
    expect_named_only_in("store_binding_writer", {{kPipelineFile, 1, "the trading process's wiring includes the write side (M5a-2b): the first production includer"},
                                                   {kPreparedDrill, 1, "the offline prepared-drill generator binds its new synthetic Testnet store"}});
    expect_named_only_in("bind_store", {{kBindingWriter, 2, "the definition and its one call inside ensure_store_binding()"},
                                        {kPipelineFile, 1, "the pipeline's own method of that name, which calls ensure_store_binding()"},
                                        {kPreflightHarness, 1, "the preflight harness's one call (M5b-1): the first process that creates the pipeline"}});
    expect_named_only_in("ensure_store_binding", {{kBindingWriter, 3, "the two overloads, and the sink overload's call of the value overload"},
                                                  {kPipelineFile, 1, "the pipeline's one call, with the uid the exchange reported"},
                                                  {kPreparedDrill, 1, "the generator's one call for its synthetic Testnet store"}});
    expect_named_only_in("encode_store_binding", {{kBindingWriter, 2, "the definition and its one call inside bind_store()"}});
    for (const char* f : kOperatorFiles) {
        const SourceFile* src = find_source(f);
        ASSERT_NE(src, nullptr) << f;
        for (const char* name : {"store_binding_writer", "bind_store", "ensure_store_binding", "encode_store_binding", "BindStatus",
                                 "EnsureBindingStatus", "make_binding_store", "write_tip_anchor", "DurableLogStore"}) {
            EXPECT_EQ(count_identifier(src->code, name), 0u) << f << " names " << name << ": the tool reads a store's binding and cannot make one";
        }
    }
    // the pipeline's one call passes the sink, the path and key ring the sink was built with, the environment it was told, the uid it was told, and the clock
    const SourceFile* pipeline = find_source(kPipelineFile);
    ASSERT_NE(pipeline, nullptr);
    const auto binds = call_args(pipeline->code, "ensure_store_binding");
    ASSERT_EQ(binds.size(), 1u);
    EXPECT_EQ(binds[0], (std::vector<std::string>{"parts_.sink", "parts_.log_path", "parts_.key_ring", "environment", "exchange_uid", "now_ms"}))
        << "the uid is the parameter of bind_store(): what the exchange reported for the key in use (rest_account_fetcher.hpp::fetch_exchange_account_uid()), never a "
           "field of a configuration";
    // the preflight harness (M5b-1) is the first process that creates the pipeline: its one bind_store() passes the uid it read from the exchange itself
    // (fetch_exchange_account_uid() on the client that holds the key in use), the selected environment and the wall clock
    const SourceFile* harness = find_source(kPreflightHarness);
    ASSERT_NE(harness, nullptr);
    const auto harness_binds = call_args(harness->code, "bind_store");
    ASSERT_EQ(harness_binds.size(), 1u);
    EXPECT_EQ(harness_binds[0], (std::vector<std::string>{"environment", "exchange_uid", "reconcile_wall_now_ms()"}))
        << "the uid is what the exchange reported for the key in use, never a field of a configuration";
    const auto harness_uid_reads = call_args(harness->code, "fetch_exchange_account_uid");
    ASSERT_EQ(harness_uid_reads.size(), 1u);
    EXPECT_EQ(harness_uid_reads[0], (std::vector<std::string>{"client", "exchange_uid"}));
    EXPECT_EQ(count_identifier(harness->code, "exchange_uid"), 7u)
        << "declared, read from the exchange, counted, compared with the persistent binding, handed to the kill-switch store "
           "(SAFE-04: DurableKillSwitchConfig, which binds the sidecar to the account), handed to the opt-in spot ledger store "
           "(LEDGER-01: DurableSpotLedgerConfig, whose opening snapshot is bound to the account) and handed to bind_store()";
    const SourceFile* prepared_drill = find_source(kPreparedDrill);
    ASSERT_NE(prepared_drill, nullptr);
    const auto prepared_drill_binds = call_args(prepared_drill->code, "ensure_store_binding");
    ASSERT_EQ(prepared_drill_binds.size(), 1u);
    EXPECT_EQ(prepared_drill_binds[0], (std::vector<std::string>{"*audit", "audit_path", "*ring", "hy::StoreEnvironment::Testnet", "uid", "now_ms"}));
    // and the read side has no way to write one either
    const SourceFile* reader = find_source(kBinding);
    ASSERT_NE(reader, nullptr);
    ASSERT_NE(find_source(kBindingWriter), nullptr);
    for (const char* name : {"write_tip_anchor", "encode_store_binding", "bind_store", "ensure_store_binding"}) {
        EXPECT_EQ(count_identifier(reader->code, name), 0u) << kBinding << " names " << name;
    }
}

TEST(OperatorResolutionGuard, TheAccountAssetScopeIsDeclaredByTheTradingSideOnlyAndNeverByTheTool) {
    // A scope narrows what a fetch KEEPS of the account (account_truth.hpp::AccountAssetScope, L4 spec 4.3, the first Testnet joint run): the process that
    // reads balances for its pre-trade check declares the assets it trades, once, before its first account read. That is a decision about risk data, so
    // who makes it is pinned: the preflight harness and the trading program (hy_trader). The operator tool never builds a snapshot at all (fetch_account_raw -> summarize_account:
    // the uid and the order, as the exchange answers them), so it has no use for a scope and must not grow one.
    expect_named_only_in("set_account_scope", {{kClient, 1, "the definition"},
                                               {kPreflightHarness, 1, "the harness's one declaration, before its first account read (the uid read)"},
                                               {"src/hy_trader.cpp", 1, "the trading program's one declaration, before its first account read"}});
    // the trading program keeps the two assets its rule reads, and nothing else
    const SourceFile* trader = find_source("src/hy_trader.cpp");
    ASSERT_NE(trader, nullptr);
    EXPECT_EQ(call_args(trader->code, "set_account_scope"), (std::vector<std::vector<std::string>>{{"scope"}}));
    EXPECT_EQ(call_args(trader->code, "scope.add"), (std::vector<std::vector<std::string>>{{"kBaseAsset"}, {"kQuoteAsset"}}));
    for (const char* f : kOperatorFiles) {
        const SourceFile* src = find_source(f);
        ASSERT_NE(src, nullptr) << f;
        for (const char* name : {"set_account_scope", "AccountAssetScope", "AccountParseReport"}) {
            EXPECT_EQ(count_identifier(src->code, name), 0u) << f << " names " << name << ": the operator tool reads the account raw and never builds a snapshot";
        }
    }
    const SourceFile* harness = find_source(kPreflightHarness);
    ASSERT_NE(harness, nullptr);
    const auto declarations = call_args(harness->code, "set_account_scope");
    ASSERT_EQ(declarations.size(), 1u);
    EXPECT_EQ(declarations[0], (std::vector<std::string>{"account_scope"}));
    // the scope is made of the two assets the order path checks (the probe's base and quote asset) and, only with the spot ledger on, the one fee
    // asset its fills can pay commission in -- nothing else
    const auto adds = call_args(harness->code, "account_scope.add");
    ASSERT_EQ(adds.size(), 3u);
    EXPECT_EQ(adds[0], (std::vector<std::string>{"kProbeBaseAsset"}));
    EXPECT_EQ(adds[1], (std::vector<std::string>{"kProbeQuoteAsset"}));
    EXPECT_EQ(adds[2], (std::vector<std::string>{"kLedgerFeeAsset"}));
    EXPECT_NE(harness->code.find("spot_ledger_requested() && !account_scope.add(kLedgerFeeAsset)"), std::string::npos)
        << "the fee asset is declared only when the spot ledger is on";
    // the probe's environment names the very same two assets: what the order path checks is what the scope kept
    EXPECT_NE(harness->code.find("env.base_asset = kProbeBaseAsset;"), std::string::npos);
    EXPECT_NE(harness->code.find("env.quote_asset = kProbeQuoteAsset;"), std::string::npos);
    // and the declaration comes before the first account read in the text (the uid read is the first one)
    const std::size_t declared_at = harness->code.find("set_account_scope");
    const std::size_t first_read_at = harness->code.find("fetch_exchange_account_uid");
    ASSERT_NE(declared_at, std::string::npos);
    ASSERT_NE(first_read_at, std::string::npos);
    EXPECT_LT(declared_at, first_read_at) << "an account read before the declaration would be an unscoped read";
}

TEST(OperatorResolutionGuard, TheBindingIsReadByTheToolOnceAndJudgedByTheFlowOnceAfterTheAccountCheck) {
    expect_named_only_in("read_store_binding",
                         {{kBinding, 1, "the definition"},
                          {kBindingWriter, 3, "bind_store() reads before and after it writes, ensure_store_binding() once"},
                          {kTool, 1, "the one read, with the audit sink's own identity"},
                          {kSink, 1, "recovered Testnet cancellation reads the held store's binding"}});
    expect_named_only_in("judge_store_binding", {{kBinding, 1, "the definition"},
                                                 {kSink, 2, "scope and account policy installation check the bound store"},
                                                {kBindingWriter, 1, "ensure_store_binding()"},
                                                {kFlow, 1, "resolve_order(): the one judgement of a resolution"},
                                                {"include/hengyuan/binance_private_rest.hpp", 1, "durable cancellation checks the exchange account"},
                                                {kPreflightHarness, 1, "cancellation startup checks the persistent binding"}});

    // the tool reads the audit log's own sidecar with the sink's own identity, and hands the session what it read
    const SourceFile* tool = find_source(kTool);
    ASSERT_NE(tool, nullptr);
    const auto reads = call_args(tool->code, "read_store_binding");
    ASSERT_EQ(reads.size(), 1u);
    EXPECT_EQ(reads[0], (std::vector<std::string>{"options.audit_log", "*ring", "audit.store_uuid_lo()", "audit.store_uuid_hi()"}));
    const auto begins = call_args(tool->code, "begin_operator_session");
    ASSERT_EQ(begins.size(), 1u);
    EXPECT_EQ(begins[0], (std::vector<std::string>{"audit", "names", "ports", "env.fence", "binding"}));

    // the flow judges it once, against the environment the operator stated and the account the EXCHANGE reported for the key
    const SourceFile* flow = find_source(kFlow);
    ASSERT_NE(flow, nullptr);
    const std::string body = function_body(flow->code, "resolve_order");
    ASSERT_FALSE(body.empty());
    const std::string squeezed = squeeze(body);
    const auto judgements = call_args(body, "judge_store_binding");
    ASSERT_EQ(judgements.size(), 1u);
    EXPECT_EQ(judgements[0], (std::vector<std::string>{"session.binding", "store_env", "*account.uid"}));
    EXPECT_NE(squeezed.find("const StoreEnvironment store_env = to_store_environment(req.environment);"), std::string::npos);
    const std::size_t judged = body.find("judge_store_binding(");
    ASSERT_NE(judged, std::string::npos);
    EXPECT_LT(body.find("exchange.account()"), judged);
    EXPECT_LT(body.find("ResolveStatus::AccountUidMismatch"), judged) << "after the account check: the account is what is said when both are wrong";
    for (const char* later : {"exchange.server_time()", "sleep_for", "exchange.query_order(", "exchange.all_orders(", "exchange.open_orders()", "store.store("}) {
        const std::size_t at = body.find(later);
        ASSERT_NE(at, std::string::npos) << later;
        EXPECT_LT(judged, at) << "the binding is judged before " << later;
    }
    // only a Match -- or no binding at all on a Testnet run -- goes on; each of the four refusals is decided before the first wait
    EXPECT_NE(squeezed.find("if (bound != BindingJudgement::Match && !(bound == BindingJudgement::Unbound && store_env == StoreEnvironment::Testnet)) {"),
              std::string::npos);
    for (const char* status : {"StoreNotBound", "StoreBindingUnreadable", "StoreEnvironmentMismatch", "StoreAccountMismatch"}) {
        EXPECT_EQ(count_identifier(body, status), 1u) << status;
        EXPECT_LT(body.find(std::string("ResolveStatus::") + status), body.find("sleep_for")) << status;
    }
    // what the operator and the evidence file are shown is the session's binding, the one that was judged
    EXPECT_NE(squeezed.find("header.store_binding = session.binding;"), std::string::npos);
    EXPECT_EQ(count_identifier(body, "binding_line"), 2u) << "once when a legacy store is gone on with, once on the page the operator confirms from";
    // and the session has it from begin_operator_session()'s parameter alone
    const std::string begin_body = function_body(flow->code, "begin_operator_session");
    ASSERT_FALSE(begin_body.empty());
    EXPECT_NE(squeeze(begin_body).find("s.binding = binding;"), std::string::npos);
}

TEST(OperatorResolutionGuard, AStoresHistoryIsDecidedInOnePlaceFromTheSinksOwnFrameCount) {
    std::vector<std::string> callers;
    std::size_t calls = 0;
    for (const SourceFile& f : production_sources()) {
        const std::size_t n = call_args(f.code, "frame_count").size();
        calls += n;
        if (n != 0) callers.push_back(f.rel);
    }
    EXPECT_EQ(calls, 1u);
    EXPECT_EQ(callers, (std::vector<std::string>{kBindingWriter}));
    const SourceFile* writer = find_source(kBindingWriter);
    ASSERT_NE(writer, nullptr);
    const std::string code = squeeze(writer->code);
    EXPECT_NE(code.find("sink.frame_count() != 0"), std::string::npos);
    EXPECT_NE(code.find("if (store_has_history && environment == StoreEnvironment::Production) return "
                        "EnsureBindingStatus::UnboundProductionStoreWithHistory;"),
              std::string::npos)
        << "no Production store is bound after the fact";
    EXPECT_NE(code.find("if (!sink.is_open() || sink.fenced() || sink.open_mode() != AuditSinkOpenMode::Trading) return "
                        "EnsureBindingStatus::StoreNotUsable;"),
              std::string::npos)
        << "only an open, unfenced, Trading-mode sink: its lock is what makes this the only writer";
}
