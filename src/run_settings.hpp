/// @file
/// @brief FR-MODE-05. Проверка настроек прогона.
#pragma once
#include "protocol_uint.hpp"
#include <filesystem>
#include <map>
#include <string>

namespace defi_risk {
/// Пары имя=значение из одного файла; неизвестные и повторные поля проверяет вызывающий код.
std::map<std::string, std::string> read_fields(const std::filesystem::path& path);

/// Отклоняет совпадающие пути входных и выходных файлов, включая жёсткие ссылки.
void require_distinct_paths(const std::filesystem::path& input, const std::filesystem::path& output);

/// Настройки после проверки обязательных полей и диапазонов.
struct RunSettings {
    std::string mode, market, account, rpc;
    std::filesystem::path dataset, journal, recording;
    UInt256 capital;  ///< Минимальные единицы USDC (6 знаков).
    double target{.8}, epsilon{.0001}, depeg{};
    bool has_depeg{};
    unsigned interval_minutes{10};
};

/// Читает конфигурацию и разрешает пути входных файлов относительно неё.
RunSettings read_settings(const std::filesystem::path& path);

/// Число без пробелов и посторонних символов в конце.
double finite_number(const std::string& value, const std::string& parameter);
}
