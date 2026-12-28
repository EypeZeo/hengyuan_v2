// SPDX-License-Identifier: proprietary
// hy_freeze_clear -- the offline tool that ends a permanent HTTP 418 freeze of an order store on the Owner's signature: a thin main() around
// owner_freeze_clear.hpp, which says what is checked and what is not. A tool of its own, not a mode of the harness, so that the program that can end a
// freeze has no network code in it: it links neither Boost nor the TLS library.
//
// Exit codes: 0 done; 1 refused, no clear was written; 2 wrong arguments; 3 the log did not acknowledge the clear.
#include <hengyuan/owner_freeze_clear.hpp>
#include <hengyuan/spot_cancel_control.hpp>
#include <hengyuan/trade_scope_request_files.hpp>

#include <chrono>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace clear = hy::freeze_clear;
namespace files = hy::spot_owner_key_store;

int usage() {
    std::fputs("Usage (run it only while no other process uses the store; it sends nothing and needs no exchange credentials)\n"
               "  hy_freeze_clear enroll  <TESTNET|PRODUCTION> <audit-log> <audit-key-id> <kek> <wrapped-keys> <owner-key-id> <public-key.der>\n"
               "  hy_freeze_clear request <TESTNET|PRODUCTION> <audit-log> <audit-key-id> <kek> <wrapped-keys> <new-request-file>\n"
               "  hy_freeze_clear clear   <TESTNET|PRODUCTION> <audit-log> <audit-key-id> <kek> <wrapped-keys> <request-file> <signature.der>\n"
               "\n"
               "request describes the permanent freeze of the store in a text file. The Owner signs that file (P-256, SHA-256) with the key enrolled\n"
               "for this purpose, and clear then records that the freeze is over. Clearing does not lift a ban and cannot tell whether there still is\n"
               "one: check with the exchange first. A request is good for one hour and for the store exactly as it was.\n", stderr);
    return 2;
}

std::int64_t local_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

int refused(clear::Status status, const clear::FreezeClearStore& store) {
    std::fprintf(stderr, "Refused: %s", clear::status_text(status));
    if (status == clear::Status::ControlLogNotOpened) std::fprintf(stderr, " (%s)", hy::control_log_open_status_text(store.control.status));
    std::fputs(". No clear was written.\n", stderr);
    return 1;
}

int make_request(const clear::FreezeClearStore& store, const std::string& path) {
    clear::Request request;
    if (const auto status = clear::make_request(store, local_now_ms(), request); status != clear::Status::Done) return refused(status, store);
    const std::string text = clear::request_text(request);
    if (const auto written = hy::scope_files::publish_text(path, text); written != hy::ExportStatus::Ok) {
        std::fprintf(stderr, "Could not write the request file (%s). It must not exist yet.\n", hy::export_status_name(written));
        return 1;
    }
    std::printf("%s\nWritten to %s. The freeze is still in force.\n"
                "Before signing, confirm with the exchange that the ban on this account and address is over: this tool cannot know.\n"
                "Sign exactly this file with owner key %" PRIu64 ", then run: hy_freeze_clear clear\n",
                text.c_str(), path.c_str(), request.owner_key_id);
    return 0;
}

int apply(clear::FreezeClearStore& store, const std::string& request_path, const std::string& signature_path) {
    std::vector<std::byte> request, signature;
    if (!files::is_regular_file(request_path) || hy::read_file_bounded(request_path, request, clear::kMaxRequestBytes) != hy::ReadFileStatus::Ok ||
        !files::is_regular_file(signature_path) ||
        hy::read_file_bounded(signature_path, signature, hy::owner_signature::kMaxSignatureBytes) != hy::ReadFileStatus::Ok) {
        std::fputs("Refused: the request or the signature file is missing, unreadable or too long. No clear was written.\n", stderr);
        return 1;
    }
    const auto epoch = store.control.sink->active_freeze().folded.freeze_epoch;
    std::uint64_t record = 0;
    const auto status = clear::apply_request(store, request, signature, local_now_ms(), record);
    if (status == clear::Status::OutcomeUnknown) {
        std::fputs("NOT CONFIRMED: the control-plane log did not acknowledge the clear, so it may or may not be there. Find out why the log cannot be\n"
                   "written, then run hy_freeze_clear request: \"no freeze to clear\" means that the clear is in the log.\n", stderr);
        return 3;
    }
    if (status != clear::Status::Done) return refused(status, store);
    std::printf("Cleared: freeze %u, record %" PRIu64 " of the control-plane log. The next process over this store may send signed requests.\n"
                "This says nothing about the exchange. If the ban is not over, that process is answered HTTP 418 and freezes again.\n"
                "Keep the request and the signature file: the log does not hold the signature.\n", static_cast<unsigned>(epoch), record);
    return 0;
}

int run(int argc, char** argv) {
    const std::string_view command = argc > 1 ? argv[1] : "";
    const bool enroll = command == "enroll" && argc == 9;
    const bool request = command == "request" && argc == 8;
    const bool apply_clear = command == "clear" && argc == 9;
    if (!enroll && !request && !apply_clear) return usage();
    const auto environment = hy::spot_cancel_control::parse_environment(argv[2]);
    files::StoreFiles store_files{argv[3], 0, argv[5], argv[6]};
    if (!environment || !hy::scope_files::parse_number(argv[4], store_files.audit_key_id)) return usage();

    if (enroll) {
        std::uint64_t owner_key_id = 0;
        if (!hy::scope_files::parse_number(argv[7], owner_key_id)) return usage();
        const auto status = clear::enroll(store_files, *environment, owner_key_id, argv[8]);
        if (status != hy::ExportStatus::Ok) {
            std::fprintf(stderr, "Not enrolled (%s). The store must exist, be bound to this environment and be free; an enrolled key is never replaced.\n",
                         hy::export_status_name(status));
            return 1;
        }
        std::printf("Enrolled owner key %" PRIu64 " for clearing a permanent freeze: %s\n", owner_key_id, clear::enrollment_path(store_files.log).c_str());
        return 0;
    }

    clear::FreezeClearStore store;
    if (const auto status = clear::open(store_files, *environment, store); status != clear::Status::Done) return refused(status, store);
    if (const auto ignored = store.control.sink->recovered_refused_clears(); ignored != 0) {
        std::fprintf(stderr, "WARNING: the control-plane log holds %" PRIu64 " clear record(s) that are not legal and were ignored. No tool here writes such a record.\n",
                     ignored);
    }
    return request ? make_request(store, argv[7]) : apply(store, argv[7], argv[8]);
}

}  // namespace

int main(int argc, char** argv) {
    try {
        return run(argc, argv);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "ERROR: %s\n", e.what());
        return 1;
    }
}
