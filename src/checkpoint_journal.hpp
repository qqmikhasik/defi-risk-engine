/// @file
/// @brief Подтверждённый префикс журнала для аварийного восстановления FR-MODE-08.
#pragma once

#include <deque>
#include <filesystem>
#include <memory>
#include <string>

struct sqlite3;

namespace defi_risk {

/// Сохраняет события фиксированного прогона до публикации результата обработки.
class CheckpointJournal {
public:
    /// Проверяет принадлежность точки, восстанавливает gzip и готовит сверку префикса.
    CheckpointJournal(const std::filesystem::path& journal, const std::string& header);
    /// Высвобождает блокировку; незавершённая точка сохраняется.
    ~CheckpointJournal();
    CheckpointJournal(const CheckpointJournal&) = delete;
    CheckpointJournal& operator=(const CheckpointJournal&) = delete;

    /// Есть ли ранее подтверждённые записи, состояния которых ещё восстанавливаются.
    bool restoring() const;
    /// Сверяет следующую старую строку или подтверждает новую транзакцией SQLite.
    void append(const std::string& line);
    /// Убирает точку после штатного завершения.
    void finish();
private:
    std::filesystem::path journal_, checkpoint_;
    int lock_{-1};
    sqlite3* database_{};
    std::deque<std::string> confirmed_;
};

}  // namespace defi_risk
