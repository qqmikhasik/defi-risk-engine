# PT-reUSD-10DEC2026 / USDC и Ojo PT Feed

FR-RISK-13/К1 проверен на 12 блоках Ethereum от 25 400 000 до 26 500 000 с шагом 100 000. Для каждого блока штатный C++ CLI восстановил точную цену оракула и активный фид. На всех 12 блоках меньшую цену дал TWAP. Отдельный сквозной пример с изменённой ставкой дисконта проверяет выбор линейной составляющей и прогноз риска. [Проверка CLI](../../tests/check_hybrid_cli.py)

Проверяемый рынок Morpho имеет id `0x1e9d614631a7df0ec07fb05b2c8cb2491575fd1a63a33bf187a6afb295a4fc64`. Контракт MorphoChainlinkOracleV2 умножает единственный базовый фид на `SCALE_FACTOR`. У этого экземпляра масштаб 10¹⁸. Базовый фид `0x77ee147391eac11c92817e771860ff4aad265d89` делегирует вызовы реализации OjoPTFeed. Она берёт минимум двух ответов и при равенстве выбирает первый фид. Вызов `latestRoundData()` отклоняет фид с ненулевой отметкой времени старше 24 часов. [Контракт рынка](https://app.morpho.org/ethereum/market/0x1e9d614631a7df0ec07fb05b2c8cb2491575fd1a63a33bf187a6afb295a4fc64) · [Проверенный код корневого оракула](https://sourcify.dev/server/v2/contract/1/0x217d6ddcdb95112c51657f6270e8c079cfdb51f0?fields=sources,abi) · [Реализация OjoPTFeed](https://sourcify.dev/server/v2/contract/1/0x5aab95e3c6f9ba0ccfa0a17c2c7235633c7c6585?fields=sources,abi)

Первый фид считает цену PT в базовом активе по двум кумулятивным наблюдениям Pendle за 900 с. Расчёт учитывает индексы SY и PY на рассматриваемом блоке. Второй фид возвращает цену из PendleSparkLinearDiscountOracle и подставляет время текущего блока как время обновления. Ставка дисконта 0,06 в год. В целых единицах WAD цена равна `10**18 - baseDiscountPerYear * max(maturity - timestamp, 0) // 31536000`. Программа читает компоненты на одном каноническом хеше и проверяет версии по хешам развёрнутого кода. [Первый фид](https://sourcify.dev/server/v2/contract/1/0x570ea68f11e63a9108514eb73dc4f88232c9e7f6?fields=sources,abi) · [Адаптер второго фида](https://sourcify.dev/server/v2/contract/1/0x7cfd3ed001d9d65d4022db4e15c6101db2bbc994?fields=sources,abi) · [Линейный дисконт](https://sourcify.dev/server/v2/contract/1/0x8e42d93eac7dfef8d061dd18a2acfc839e724309?fields=sources,abi)

**Источники.** Набор `hybrid-v1` получен 07.12.2026 через Blast. Для чтения параметров рынка использован нулевой публичный адрес, его баланс равен нулю. Независимые вызовы `price()` корневого оракула и `getActiveOracle()` базового фида сделаны через dRPC и MEV Blocker с параметрами EIP-1898 `blockHash` и `requireCanonical=true`. В каждой строке независимой выборки указан узел. [Снимки, SHA-256 bde30dd2…](hybrid-v1.jsonl) · [Независимые чтения, SHA-256 200e233a…](hybrid-reference-v1.jsonl)

**Воспроизведение.** После Release-сборки из корня репозитория выполните команду ниже. Тест сверяет SHA-256 обоих файлов, сравнивает цены и выбранные фиды на одних и тех же блоках, подаёт архивные входы штатному CLI и проверяет его журнал. При подмене итоговой цены на одну минимальную единицу или смене активной составляющей в записи двигатель приостанавливает решение.

```sh
ctest --test-dir build -R 'Network.ArchiveOjoPTFeed|HybridOracle|HybridRisk' --output-on-failure
```

Чтобы повторить чтение сети, задайте `RPC_URL` своего архивного узла. Для полной выборки повторите `--block` для нужных высот.

```sh
python3 tools/protocol_snapshot.py --rpc "$RPC_URL" \
  --market 0x1e9d614631a7df0ec07fb05b2c8cb2491575fd1a63a33bf187a6afb295a4fc64 \
  --account 0x0000000000000000000000000000000000000000 \
  --block 25400000 --block 26500000
```
