/// @file
/// @brief FR-DATA-07. Давность раунда по конфигурации действующего агрегатора Chainlink OCR2.
#pragma once
#include "event_engine.hpp"
#include "ethereum_rpc.hpp"
namespace defi_risk {
/// Сопоставляет возраст раунда с DeltaC из подтверждённого события ConfigSet на блоке конфигурации.
bool chainlink_stale_round(EthereumRpc& rpc,const BlockRef& block,const std::string& feed,
                         std::optional<std::uint64_t> updated={},std::string aggregator={});
}
