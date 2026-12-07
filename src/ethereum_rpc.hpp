/// @file
/// @brief FR-DATA-01/02/06. Чтение Ethereum JSON-RPC и разбор данных протокола.
#pragma once
#include <cstddef>
#include <functional>
#include <memory>
#include <utility>
#include <vector>
#include <stdexcept>
#include <string>
#include <string_view>

namespace defi_risk {
/// JSON-значение. Пути в синтаксисе SQLite JSON, например $.result и $[0].hash.
class JsonDocument {
public:
    /// Принимает только корректный JSON.
    explicit JsonDocument(std::string_view json);
    /// Возвращает декодированную обязательную строку.
    std::string text(std::string_view path) const;
    /// Возвращает обязательное значение в JSON с сохранением его типа.
    std::string value(std::string_view path) const;
    /// Размер обязательного JSON-массива.
    std::size_t size(std::string_view path) const;
    /// Извлекает по строке из каждого элемента массива за один обход.
    std::vector<std::string> texts(std::string_view array_path, std::string_view relative_path) const;
    /// Извлекает десятичные записи строго целочисленных JSON-полей за один проход по массиву.
    std::vector<std::string> integer_texts(std::string_view array_path, std::string_view relative_path) const;
    /// Отличает отсутствующий путь от присутствующего JSON null.
    bool contains(std::string_view path) const;

private:
    std::vector<std::string> array_fields(std::string_view array_path, std::string_view relative_path,
                                          bool integer) const;
    std::string json_;
};

/// Экранирует строковый аргумент для тела JSON-запроса.
std::string json_string(std::string_view input);

/// Проверяет принадлежность заголовка или квитанции закреплённой высоте или хешу запроса.
void validate_pinned_reply(std::string_view method, std::string_view params, std::string_view raw);

/// SHA-256 переданных байтов, 64 шестнадцатеричных знака.
std::string sha256_hex(std::string_view bytes);

/// Ошибка транспорта или ответ JSON-RPC с ошибкой.
class RpcError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

/// Узел просит выдержать паузу (HTTP 429/503 либо лимит JSON-RPC).
class RpcRateLimited : public RpcError {
public:
    /// Минимальная пауза перед новым обращением к тому же узлу.
    explicit RpcRateLimited(long seconds);
    /// Пауза в секундах из Retry-After или короткая задержка по умолчанию.
    long retry_seconds() const {
        return seconds_;
    }

private:
    long seconds_;
};

/// Обратимый вызов контракта завершился EVM revert на закреплённом состоянии блока.
class ContractRevert : public RpcError {
public:
    using RpcError::RpcError;
};

/// Синхронный клиент запросов чтения. Сохраняет HTTP-соединение между обращениями.
class EthereumRpc {
public:
    /// Адрес HTTP(S) узла Ethereum.
    explicit EthereumRpc(std::string endpoint);
    /// Архивный источник возвращает JSON результата по методу и массиву параметров.
    using Read = std::function<std::string(std::string_view, std::string_view)>;
    /// Пакетное чтение через тот же архив или транспорт, с сохранением порядка.
    using ReadBatch =
        std::function<std::vector<std::string>(const std::vector<std::pair<std::string, std::string>>&)>;
    /// Обслуживает чтения из архива или через кеш, без создания сетевого соединения.
    explicit EthereumRpc(Read read, ReadBatch batch_read = {});
    ~EthereumRpc();
    EthereumRpc(const EthereumRpc&) = delete;
    EthereumRpc& operator=(const EthereumRpc&) = delete;
    /// Возвращает JSON поля result. Параметры передаются JSON-массивом.
    std::string request(std::string_view method, std::string_view params_json);
    /// Пакет независимых запросов с восстановлением порядка по идентификаторам.
    std::vector<std::string> batch(const std::vector<std::pair<std::string, std::string>>& calls);

private:
    struct Connection;
    std::unique_ptr<Connection> connection_;
    Read read_;
    ReadBatch batch_read_;
};
}
