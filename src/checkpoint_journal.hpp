/// @file
/// @brief Подтверждённый префикс журнала для аварийного восстановления FR-MODE-08.
#pragma once

#include <deque>
#include <filesystem>
#include <memory>
#include <string>

struct sqlite3;

namespace defi_risk {

/// Удерживает исключительную блокировку источника в родителе и процессе RPC (FR-MODE-08).
class SourceLease {
public:
    /// Пустой путь используется при чтении ранее записанных данных.
    explicit SourceLease(std::filesystem::path path);
    /// Сохраняет непустую точку при нештатном выходе.
    ~SourceLease();
    SourceLease(const SourceLease&) = delete;
    SourceLease& operator=(const SourceLease&) = delete;
    /// Дескриптор, передаваемый дочернему источнику.
    int fd() const { return fd_; }
    /// Убирает запись источника после штатной фиксации журнала.
    void finish();
private:
    bool owns_name() const;
    std::filesystem::path path_;
    int fd_{-1};
};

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
