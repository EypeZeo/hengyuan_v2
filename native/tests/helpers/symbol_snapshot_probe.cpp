// Subprocess helper for test_store_control_log_harness.cmake: appends to the control-plane log of a store that hy_r6_prepare_drill made
// one snapshot naming `symbol` as symbol_id 0, with a registry that was not held to what the log records. No network, no credentials.
//
// symbol_snapshot_probe <store directory> <symbol>
#include <hengyuan/spot_owner_key_store.hpp>
#include <hengyuan/store_control_log.hpp>

#include <cstdio>
#include <exception>
#include <filesystem>
#include <string_view>

int main(int argc, char* argv[]) {
    using namespace hy;
    if (argc != 3) return 2;
    try {
        const std::filesystem::path directory = argv[1];
        const std::string_view symbol = argv[2];
        if (symbol.empty() || symbol.size() >= kSymbolNameLen) return 2;

        const spot_owner_key_store::StoreFiles files{(directory / "audit.log").string(), 1, (directory / "operator.kek").string(),
                                                     (directory / "audit.keys").string()};
        const spot_owner_key_store::OpenStore store = spot_owner_key_store::open_existing_store(files, StoreEnvironment::Testnet);
        if (!store.sink) return 1;
        const StoreControlLog log = open_store_control_log(files.log, *store.keys, files.audit_key_id);
        if (!log.sink) return 1;

        ParsedExchangeInfo parsed{};
        parsed.server_time_ms = 1'790'000'000'000;
        symbol.copy(parsed.symbols[0].symbol, symbol.size());
        parsed.symbol_count = 1;
        SymbolRegistry registry;
        if (!registry.refresh_from_exchange_info(*log.sink, parsed)) return 1;
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "symbol_snapshot_probe: %s\n", e.what());
        return 1;
    }
}
