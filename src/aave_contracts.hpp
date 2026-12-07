/// @file
/// @brief FR-POS-04/05/12, FR-DATA-01. Чтения Aave на закреплённом блоке Ethereum.
#pragma once
#include "aave_run.hpp"
#include "ethereum_rpc.hpp"
#include <array>

namespace defi_risk {
namespace aave {
/// Целое без знака для расчётов над значениями EVM.
using U = UInt256;
/// Последовательность 32-байтовых слов ABI.
using Words = std::vector<U>;
/// Единица фиксированной точности 10^18.
inline const U kWad("1000000000000000000");
/// Масштаб относительной цены, используемый маршрутизатором.
inline const U kScale("1000000000000000000000000000000000000");
/// Прокси Ethereum Aave v3 Pool.
inline const std::string kPool = "0x87870bca3f3fd6335c3f4ce8392d69350b4fa4e2";
/// PoolAddressesProvider Ethereum Aave v3.
inline const std::string kProvider = "0x2f39d218133afab8f2b819b1066c7e434ad94e9e";
/// Контракт расчётного актива USDC.
inline const std::string kUsdc = "0xa0b86991c6218b36c1d19d4a2e9eb0ce3606eb48";
/// Базовый актив sUSDe для обмена PT.
inline const std::string kBase = "0x9d39a5de30e57443bff2a8307a4256c8797a3497";
/// Pendle RouterStatic для котировок и выкупа.
inline const std::string kRouter = "0x263833d47ea3fa4a30f269323aba6a107f9eb14c";
/// Закреплённая идентичность проверенного рынка и образца газа открытия.
struct Route {
    std::string pt;                  ///< Principal Token.
    std::string market;              ///< Рынок Pendle.
    std::string sy;                  ///< Токен Standardized Yield данного рынка.
    std::string yt;                  ///< Yield Token данного рынка.
    std::string adapter;             ///< Источник цены PT в AaveOracle.
    std::string code_sha;            ///< SHA-256 байткода проверенного адаптера.
    std::string tx;                  ///< Хеш транзакции образца открытия позиции.
    std::string block;               ///< Хеш канонического блока с образцом открытия.
    unsigned category;               ///< Категория eMode для пары PT/USDC.
    std::array<unsigned, 4> indices; ///< Индексы swap, supply, borrow и flash loan в образце.
};
/// Выбирает маршрут для поддерживаемого PT.
const Route& route(const std::string& pt);
/// Проверяет и нормализует hex заданной длины.
std::string hex(std::string value, std::size_t bytes);
/// Декодирует целое EVM.
U uint_hex(std::string_view s);
/// Сужает значение с проверкой переполнения.
std::uint64_t u64(const U& n);
/// ABI-кодирование числа.
std::string word(const U& n);
/// Извлекает адрес из ABI.
std::string address(const U& n);
/// Время, номер и хеши заголовка Ethereum.
BlockRef header(const JsonDocument& j);
/// JSON EIP-1898 для чтения контрактов.
std::string pin(const std::string& hash);
/// Последовательность слов ABI с проверкой длины.
Words words(const std::string& encoded, std::size_t count);
/// Подготовленный вызов view-функции и число слов её результата.
struct ViewCall {
    std::string target;           ///< Адрес контракта.
    std::string selector;         ///< Четыре байта селектора в hex без префикса.
    Words arguments = {};         ///< Аргументы ABI в порядке объявления.
    std::size_t result_words = 1; ///< Ожидаемая длина ответа в словах ABI.
};
/// Метод JSON-RPC и его неизменённые параметры для архива.
using RpcCall = std::pair<std::string, std::string>;
/// Формирует архивный ключ одного вызова на закреплённом хеше.
RpcCall view_request(const std::string& hash, const ViewCall& call);
/// Пакет независимых вызовов на одном хеше, позиции результатов совпадают с порядком вызовов.
std::vector<Words> call_batch(EthereumRpc& read, const std::string& hash, const std::vector<ViewCall>& calls);
/// Читает публичную view-функцию в указанном блоке.
Words call(EthereumRpc& read, const std::string& hash, const std::string& to, std::string_view selector,
           const Words& args = {}, std::size_t count = 1);
/// Разбирает массив JSON.
std::vector<JsonDocument> items(const JsonDocument& doc, std::string_view path = "$");
/// Читает строку результата запроса.
std::string scalar(EthereumRpc& read, std::string_view method, const std::string& params);
/// Восстанавливает границы дисконта и производные входы риск-модели.
void finish_point(AavePoint& p);
/// Нормализует журнал старых снимков SQLite, сохраняя полный диапазон uint256.
AavePoint snapshot(const JsonDocument& row, bool live, bool synthetic);
/// Восстанавливает позицию по первичным контрактным данным.
AavePoint observe(EthereumRpc& read, const BlockRef& block, const std::string& pt,
                  const std::string& account);
/// Проверяет адреса, topics и порядок событий Aave и Pendle.
std::vector<AaveLog> market_logs(EthereumRpc&, const BlockRef&, const std::string&,
                                 const std::array<std::string, 4>&);
/// Ставки, индексы, газ и выкуп по подтверждённому маршруту.
AaveTrading trading(EthereumRpc&, const Route&, const BlockRef&, const U& borrow_rate, std::int64_t maturity);
/// Определяет устаревание по ConfigSet агрегатора на том же блоке.
bool stale_round(EthereumRpc&, const BlockRef&, const std::string& proxy);
} // namespace aave
} // namespace defi_risk
