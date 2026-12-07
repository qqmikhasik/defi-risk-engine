/// @file
/// @brief FR-MODE-04/08. Проверенный порядок доставок и точка процесса.
#pragma once
#include "morpho_abi.hpp"
#include <deque>
#include <filesystem>
#include <fstream>
struct sqlite3;
namespace defi_risk {
/// Сохраняет только транзакционно подтверждённые ответы.
class MorphoRecording {
public:
    /// Поля одного запроса или ответа источника.
    using Row=morpho::Row;
    /// Проверяет контрольную сумму записи или открывает точку восстановления.
    MorphoRecording(std::filesystem::path path,bool replay,const std::filesystem::path& journal,int lease);
    /// Закрывает файлы и SQLite, удаляя только пустую собственную точку восстановления.
    ~MorphoRecording();
    /// Отказывает при несовместимой идентичности исходного прогона.
    void identify(const Row& request);
    /// Ответ из зафиксированного префикса с проверкой последовательности запросов.
    Row recorded(const Row& request);
    /// Ставит кадр в транзакцию текущего события.
    void stage(const Row& request,const Row& reply);
    /// Фиксирует кадры и ещё не выданные логи блока.
    void accept(const std::deque<Row>& pending);
    /// Закрывает выход контрольной суммой.
    void finish();
    bool replay{};      ///< Режим автономного повтора закрытой записи.
    bool restoring{};   ///< Ещё не исчерпан подтверждённый префикс прерванного сеанса.
    bool checkpoint{};  ///< Курсор использует постоянную точку восстановления SQLite.
    std::string version;  ///< Формат или источник записи, передаваемый в журнал.
    std::string digest;   ///< Проверенная SHA-256 исходной записи для повтора.
    unsigned schema{2};  ///< Версия 2 включает пакетную продажу, версия 1 сохраняет прежний порядок запросов.
    std::deque<Row> saved_queue;  ///< Подготовленные события блока после последнего подтверждения.
private:
    void open_output();
    std::filesystem::path path_;
    sqlite3* db_{};
    int lease_{-1};
    std::filesystem::path checkpoint_path_;
    bool accepted_{};
    std::vector<std::string> prefix_,staged_;
    std::deque<std::string> frames_;
    std::deque<std::size_t> sizes_;
    struct Digest;
    std::unique_ptr<Digest> digest_;
    int output_fd_{-1};
    void append(std::string_view bytes);
};
}
