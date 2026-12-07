/// @file
/// @brief Запуск сетевых режимов и повтор записи (FR-MODE-02…04/07, FR-DATA-01…03/07/08).

#pragma once
#include <cstdint>
#include <string>

namespace defi_risk {

struct RunSettings;
class EthereumRpc;
/// Воспроизводит указанный диапазон блоков с котировками на их канонических хешах.
int run_morpho_history(const RunSettings&, EthereumRpc&, std::uint64_t first, std::uint64_t last,
                       const std::string& version,const std::string& digest);

/// @brief Читает поток Ethereum и передаёт события общему циклу.
int run_network(const RunSettings& settings);

/// @brief Воспроизводит проверенную запись paper-trading без обращения к сети.
int replay_recording(const RunSettings& settings);

}  // namespace defi_risk
