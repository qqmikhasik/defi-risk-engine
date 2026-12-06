/// @file Подача исторических целых значений в FR-POS-01/К1, результат для независимой сверки.
#include "protocol_morpho.hpp"

#include <iostream>
#include <stdexcept>
#include <string>

int main(int argc, char* argv[]) {
    using defi_risk::UInt256;
    if (argc != 10) return 2;
    try {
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
