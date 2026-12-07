/// @file
/// @brief FR-MODE-01, FR-DATA-06. Подготовка и автономное чтение архива Ethereum.
#pragma once
#include "run_settings.hpp"
namespace defi_risk {
/// Собирает входы по историческим запросам движка и публикует проверяемый манифест.
int prepare_history(const std::filesystem::path& config, const std::filesystem::path& reuse = {},
                    bool partial = false);
/// Воспроизводит период по зафиксированным ответам без подключения к сети.
int run_history(const RunSettings& settings);
}
