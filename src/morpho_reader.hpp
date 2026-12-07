/// @file
/// @brief FR-MODE-02/03, FR-DATA-04, FR-EXEC-03. Чтения Morpho на каноническом хеше.
#pragma once
#include "event_engine.hpp"
#include "ethereum_rpc.hpp"
#include <map>
#include <string>
#include <vector>

namespace defi_risk {
/// Снимки Morpho и котировки Pendle для сети и фиксированной истории.
class MorphoReader {
public:
    /// Узел должен читать Ethereum mainnet и поддерживать EIP-1898.
    explicit MorphoReader(EthereumRpc& rpc, bool archived_gas=false) : rpc_(rpc), archived_gas_(archived_gas) {}
    /// Возвращает поля EVENT start в формате записи доставки версии 1.
    std::vector<std::string> observe(const BlockRef& block, const std::string& market_id,
                                     const std::string& account, bool paper);
    /// Возвращает ответ QUOTE для указанного объёма, направления и того же хеша.
    std::vector<std::string> quote(const BlockRef& block, const std::vector<std::string>& observation,
                                   const std::string& leg, const std::string& amount);
    /// Котировка поддерживаемого рынка Pendle, включая расходы по запросу.
    std::vector<std::string> quote_market(const BlockRef& block, const std::string& market, const std::string& leg,
                                          const std::string& amount, const UInt256& pt_oracle, bool costs);
    /// Чистая выручка от продажи точных объёмов PT через обе ноги на одном хеше.
    std::vector<std::optional<UInt256>> sale_batch(const BlockRef&, const std::string& market,
                                                   const std::vector<UInt256>& amounts);
    /// Возвращает историю Pendle для окна, заканчивающегося данным блоком.
    std::vector<std::string> history(const BlockRef& block, const std::string& market, int seconds);
    /// Фид, чьи логи влияют на последний прочитанный снимок.
    std::string watched_feed() const { return feed_; }
private:
    // Сохраняем только сделки подтверждённого окна. При смене ветви окно загружается заново.
    std::optional<BlockRef> rate_anchor_;
    std::optional<BlockRef> rate_tip_;
    std::string rate_market_;
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::string> rate_trades_;
    std::string feed_;
    EthereumRpc& rpc_;
    bool archived_gas_{};
    // Ответы привязаны к хешу, поэтому смена ветви не переносит цены между блоками.
    std::string cached_hash_;
    std::map<std::string,std::string> values_;
};
}
