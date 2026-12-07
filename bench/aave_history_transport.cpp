/// @file
/// @brief FR-DATA-01/06. Измерение состава сетевых пакетов при пустом кеше на наблюдённых блоках Aave.
#include "aave_run.hpp"
#include "history_store.hpp"
#include "run_settings.hpp"
#include <fstream>
#include <iostream>

int main(int argc, char** argv) {
    using namespace defi_risk;
    if (argc != 5) {
        std::cerr << "aave_history_transport вход.conf исходный.sqlite новый.sqlite запросы.jsonl\n";
        return 2;
    }
    try {
        auto settings = read_settings(argv[1]);
        require_distinct_paths(argv[3], argv[4]);
        for (const auto& output : {argv[3], argv[4]}) {
            require_distinct_paths(output, settings.journal);
            if (std::filesystem::exists(output))
                throw std::invalid_argument("Измерение начинается с пустого кеша и новой трассы");
        }
        require_distinct_paths(argv[1], settings.journal);
        require_distinct_paths(argv[2], settings.journal);
        HistoryStore source(argv[2], false);
        auto reference = source.reader(nullptr);
        std::ofstream trace(argv[4]);
        trace.exceptions(std::ios::badbit | std::ios::failbit);
        using Calls = std::vector<std::pair<std::string, std::string>>;
        auto record = [&](const Calls& calls) {
            trace << '[';
            for (std::size_t i = 0; i < calls.size(); ++i) {
                if (i)
                    trace << ',';
                trace << '[' << json_string(calls[i].first) << ',' << calls[i].second << ']';
            }
            trace << "]\n";
        };
        EthereumRpc transport(
            [&](std::string_view method, std::string_view params) {
                record({{std::string(method), std::string(params)}});
                return reference.request(method, params);
            },
            [&](const Calls& calls) {
                record(calls);
                return reference.batch(calls);
            });
        HistoryStore fresh(argv[3], true);
        auto monitored = fresh.reader(&transport);
        auto first = std::stoull(source.meta("first")), last = std::stoull(source.meta("last"));
        int status = run_aave_history(settings, monitored, first, last, "transport-probe", "-");
        source.check_offline_reads();
        fresh.flush();
        return status;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
