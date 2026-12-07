/// @file Подача исторических целых значений в FR-POS-01/К1, результат для независимой сверки.
#include "protocol_morpho.hpp"
#include "market_history.hpp"
#include "protocol_oracle.hpp"

#include <iostream>
#include <stdexcept>
#include <string>

int main(int argc, char* argv[]) {
    using defi_risk::UInt256;

    try {
        if (argc == 7 && std::string(argv[1]) == "linear") {
            auto price = defi_risk::linear_discount_price(std::stoull(argv[2]), std::stoull(argv[3]),
                    UInt256(argv[4]), UInt256(argv[5]), UInt256(argv[6]));
            if (!price) return 1;
            std::cout << price->str() << '\n';
            return 0;
        }
        if (argc == 6 && std::string(argv[1]) == "rates") {
            defi_risk::Dataset db(argv[2]);
            defi_risk::RunSettings settings;
            settings.market=db.meta("market");
            settings.has_depeg=true;
            defi_risk::MarketHistory market(db,settings);
            defi_risk::BlockRef ref{std::stoull(argv[4]),argv[3],"",std::stoll(argv[5])};
            for (auto rate:market.rates_at(ref,ref.timestamp-1000)) std::cout << rate.log_implied_rate << '\n';
            return 0;
        }
        if (argc == 11 && std::string(argv[1]) == "oracle") {
            const defi_risk::PendleTwap state{UInt256(argv[2]), UInt256(argv[3]),
                static_cast<std::uint32_t>(std::stoul(argv[4])), std::stoull(argv[5]),
                std::stoull(argv[6]), UInt256(argv[7]), UInt256(argv[8]), std::stoi(argv[9]) != 0};
            std::cout << (defi_risk::pendle_pt_to_asset(state) * UInt256(argv[10])).str() << '\n';
            return 0;
        }
        if (argc == 8 && std::string(argv[1]) == "virtual") {
            const defi_risk::MorphoMarket market{UInt256(argv[2]), UInt256(argv[3]),
                UInt256(argv[4]), std::stoull(argv[5]), std::stoull(argv[6])};
            std::cout << defi_risk::morpho_debt_assets(defi_risk::morpho_borrow_index(market),
                                                       UInt256(argv[7])).str() << '\n';
            return 0;
        }
        if (argc != 10) return 2;
        const defi_risk::MorphoMarket market{UInt256(argv[1]), UInt256(argv[2]), UInt256(argv[3]),
                                            std::stoull(argv[4]), std::stoull(argv[5])};
        const auto position = defi_risk::morpho_balances(market, UInt256(argv[6]), UInt256(argv[7]),
                                                         UInt256(argv[8]), UInt256(argv[9]));
        std::cout << position.debt.str() << ' ' << position.collateral_value.str() << ' '
                  << position.max_borrow.str() << ' ' << position.liquidatable << '\n';
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
