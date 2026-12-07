/// @file
/// @brief FR-MODE-01. Границы исторического опыта.
#pragma once
#include <cstdint>
#include <string_view>

namespace defi_risk {
/// Полуоткрытый интервал UTC. Дата без времени обозначает полночь.
struct HistoryPeriod {
    std::int64_t begin; ///< Начало включительно, секунды Unix.
    std::int64_t end;   ///< Конец исключительно, секунды Unix.
    /// Проверяет существование дат по григорианскому календарю и порядок границ.
    static HistoryPeriod from_dates(std::string_view first, std::string_view until);
};
}
