/// @file
/// @brief Запуск сетевых режимов и повтор записи (FR-MODE-02…04/07, FR-DATA-01…03/07/08).

#pragma once

namespace defi_risk {

struct RunSettings;

/// @brief Читает поток Ethereum и передаёт события общему циклу.
int run_network(const RunSettings& settings);

/// @brief Воспроизводит проверенную запись paper-trading без обращения к сети.
int replay_recording(const RunSettings& settings);

}  // namespace defi_risk
