/// @file
/// @brief FR-MODE-01/06. Запуск и завершение по сигналу.
#pragma once
#include "run_settings.hpp"
namespace defi_risk {
/// Запускает фиксированный набор; пошаговый ввод позволяет воспроизвести остановку после k событий.
int run_backtest(const RunSettings&, bool step);
/// Устанавливает обработчики SIGINT и SIGTERM.
void install_stop_signals();
/// Проверяет, запрошено ли завершение текущего прогона.
bool stop_requested();
}
