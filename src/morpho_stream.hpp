/// @file
/// @brief FR-MODE-02/03/04/08. Сетевой курсор и подтверждённые кадры доставки.
#pragma once
#include "ethereum_rpc.hpp"
#include <filesystem>
#include <vector>
namespace defi_risk {
/// Остановка чтения по SIGINT/SIGTERM до подтверждения текущего события.
struct MorphoStopped {};
/// Диапазон канонической истории, включающий обе границы.
struct MorphoRange {
    EthereumRpc* rpc{};  ///< Источник исходных чтений архивного узла или локального набора.
    std::uint64_t first{};  ///< Первый блок, по состоянию конца которого открывается позиция.
    std::uint64_t last{};   ///< Последний блок проверки включительно.
    std::string version;  ///< Идентификатор формата исходного архива.
    std::string digest;   ///< Контрольная сумма набора для журнала.
};
/// Обслуживает одинаковый контракт запросов для текущей сети, истории и записи.
class MorphoStream {
public:
    /// Путь записи/чтения JSONL и журнал, защищённый вызывающим SourceLease.
    MorphoStream(const std::filesystem::path& recording,bool replay,const std::filesystem::path& journal,
                 int lease,const MorphoRange* range=nullptr);
    /// Освобождает курсор и принадлежащие ему соединения.
    ~MorphoStream();
    /// Один логический запрос ядра или ACCEPT после завершения события.
    std::vector<std::string> request(const std::vector<std::string>& words,bool stoppable=true);
    /// Записывает SHA-256 подтверждённого префикса после штатного завершения.
    void finish();
    /// Завершает запись при остановке пользователем.
    void stop(){finish();}
private:
    struct State;
    std::unique_ptr<State> state_;
};
}
