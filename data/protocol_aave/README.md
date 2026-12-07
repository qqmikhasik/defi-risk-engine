# Архив позиции Aave v3 в Ethereum

### Исторический backtest PT-sUSDe-31JUL2025

На блоках 22 470 514 и 22 470 515 программа открывает виртуальную позицию с капиталом 1000 USDC и целевым LTV 0,6. Входом служат заголовки, логи и ответы контрактов из двух архивов Ethereum. Источник отвечает на запросы котировок из SQLite для запрошенного объёма и хеша блока. При отсутствии точного ответа прогон завершается с ошибкой. Параметры архива позволяют воспроизвести указанный размер позиции.

```sh
python3 -B tools/aave_historical_dataset.py build/aave-july.sqlite \
  0x3b3fb9c57858ef816833dc91565efcd85d96f634 22470514 \
  data/protocol_aave/opening-22470514.json.gz data/protocol_aave/followup-22470515.json.gz
cat > build/aave-july.conf <<'EOF'
mode=backtest
market=aave-v3:0x3b3fb9c57858ef816833dc91565efcd85d96f634
dataset=aave-july.sqlite
capital=1000
target=0.6
journal=aave-july.gz
EOF
./build/defi-risk-engine --config build/aave-july.conf
```

SHA-256 потока входных записей версии `aave-rpc-22470514-v1` равен `16aa5cbc2c99b84b46450b4079d35eebb939c8332908e27bfec2fb44f3636556`. Два прогона дали по 15 одинаковых событий и итоговый капитал 993,666978 USDC. Расход газа по receipt составил 4,904376 USDC. Комиссии и проскальзывание виртуальной покупки составили 5,649666 и 0,044962 USDC соответственно. Автотест независимо пересчитывает газ из receipt и фидов, обе статьи по котировкам, итоговый отчёт из журнала и проверяет отказ при изменении записи. [Исходные ответы открытия](opening-22470514.json.gz) · [Следующий блок](followup-22470515.json.gz) · [Проверка через CLI](../../tests/check_aave_historical_cli.py)

Набор `position-26392157-166-v1.jsonl` содержит десять последовательных блоков
26 392 157–26 392 166. Каждая строка хранит нормализованный снимок из Ethereum RPC
Blast и три независимых результата `eth_call` в поле `reference`. Блок задан хешем
с `requireCanonical=true`. Для первого блока эталон получен от dRPC, для остальных
от MEV Blocker. SHA-256 файла в UTF-8 с LF равен
`adbbaed3b25ae29aefac74b9eb67dfd3a3dfbfd57f79464b6e0731ee56465555`.

Позиция выбрана из публичного списка держателей aToken PT-USDe-27NOV2025.
Для сверки берутся баланс aToken залога, баланс variableDebt USDC и шесть полей
`getUserAccountData`. Порог ликвидации и health factor относятся к фактической
позиции со своей категорией E-mode. На блоке 26 392 162 пул сменил ревизию 11 на 12.
Срок обращения PT к началу этого диапазона уже закончился.
[Список держателей в Blockscout](https://eth.blockscout.com/api/v2/tokens/0x38c503a438185cde29b5cf4dc1442fd6f074f1cc/holders).
[Адресная книга Aave](https://github.com/aave-dao/aave-address-book/blob/403bd13a1dff79bfe197e41ef10896620cf78359/src/AaveV3Ethereum.sol).

Повтор штатного CLI в Linux и сверка с закреплёнными независимыми ответами

```sh
python3 -B tests/aave_upgrade_history_test.py --binary build/defi-risk-engine
```

Для FR-DATA-02/К1 файл `events-26392157-166-v1.jsonl` содержит журнальные индексы, контракты и сигнатуры событий тех же десяти блоков. На блоке 26392162 получены четыре события, на 26392164 восемнадцать. Остальные восемь блоков не содержат подходящих логов. Blast и MEV Blocker дали одинаковые записи по хешам всех десяти блоков. Автотест сопоставляет весь поток из 32 строк штатного CLI с последовательностью логов и завершений блоков. Команда `python3 -B tests/aave_upgrade_history_test.py --event-rpc URL --binary build/defi-risk-engine` повторяет чтение.

В фильтр входят Pool и PoolConfigurator для PT и USDC, контракт залогового aToken, variableDebtUSDC, провайдер адресов, оракул и оба ценовых источника. Для сделки Pendle источник связывает перевод выбранного PT и событие Swap, проверяет PT из readTokens() и регистрацию пула в фабрике. Отдельный контрольный тест включает такую сделку, обновление резерва и изменение параметров оракула в одном блоке. [Ethereum-развёртывания Pendle](https://github.com/pendle-finance/pendle-core-v2-public/blob/main/deployments/1-core.json) · [Реестр фабрики](https://docs.pendle.finance/pendle-v2-dev/Contracts/PendleMarket/MarketFactory)

Параметр `--position-rpc URL` повторяет три вызова на каждом из десяти блоков через
указанный архивный узел. Параметр `--rpc URL` проверяет транзакцию обновления и
реализацию до и после неё. При недоступном архивном состоянии команда завершается
с ошибкой.

В сценариях открытия `tests/aave_cli_test.py` использует отдельный контрольный набор
`synthetic-aave-k3` с будущим сроком погашения. Для каждого блока `execution` задаёт
индексы залога и долга, ставки, расходы в минимальных единицах USDC, номинал выкупа
и котировки обеих ног. `exact` действует для записанного входного объёма. Линейный
курс для произвольного объёма разрешён только при явно указанном происхождении
`synthetic_aave`. С данными рынка и без расходов или котировки на объём покупки
CLI отклоняет открытие.

Таблица SQLite `aave_blocks(number,snapshot)` задаёт прямую историческую цепочку.
Для записи доставки используется `aave_events(sequence,record)` с непрерывными
номерами от 1. Запись блока содержит те же поля. При обрыве, подтверждении вершины
или смене ветви запись содержит `event` (`interrupted`, `recovered` или `reorg`),
номер и хеш последнего принятого блока либо общего предка. Для обоих форматов
дайджест в `aave_meta.sha256` считается от строк JSON записей в порядке чтения
с LF после каждой строки.

## Архивное открытие по сетевому пути Aave

На блоке Ethereum 22 470 514 штатный `mode=paper-trading` открывает виртуальную
позицию PT-sUSDe-31JUL2025/USDC при капитале 1 000 USDC и цели 0,6. Снимок содержит
2 527,293510045871588986 PT, 1 492,643435 USDC долга и LTV 0,60034477. Пул возвращает
для пары eMode 8, допустимый LTV 0,884 и порог ликвидации 0,904. Цель 0,95
штатный CLI отклоняет.

| Статья открытия | Расход, USDC | Источник |
|---|---:|---|
| Газ | 4,904376 | 2 234 197 gas × 879 153 324 wei, Chainlink ETH/USD и USDC/USD |
| Комиссии | 5,649666 | Комиссия Balancer и netSyFee из котировки Pendle |
| Проскальзывание | 0,044962 | Отклонение от котировки малого объёма на том же блоке |

Транзакция образца открыла новую позицию на Aave. В родительском блоке долг и залог
счёта равны нулю. Лог 325 фиксирует обмен на нужном рынке Pendle, логи 335 и 341
фиксируют передачу PT в залог и заём USDC, лог 347 относится к flash loan USDC с
нулевой комиссией. ACLManager подтверждает право инициатора на освобождение от этой
комиссии. Газ представляет измерение одной транзакции этого маршрута. На других
блоках модель умножает те же единицы газа на медианную нижнюю цену газа транзакций
блока. Для оценки затрат ребалансировки используется расход газа того же маршрута.
Комиссии и проскальзывание вычисляются для фактических объёмов моделируемого
обмена. Они уже учтены в количестве полученных токенов.
[Транзакция](https://etherscan.io/tx/0x892efc8cc7912d8b1c9a578a7b5df8524251e1ccf51eb6959486f57b2aaa5806) ·
[Параметры листинга](https://governance.aave.com/t/arfc-onboard-susde-july-expiry-pt-tokens-on-aave-v3-core-instance/21878).

CTest `Aave.ArchivedPaperOpening` подаёт публичные ответы архивного RPC через
локальный HTTP-узел и отдельно пересчитывает три статьи по исходным ABI-словам.
HTTP-узел закрепляет `latest` за архивным блоком. В файле
[opening-22470514.json.gz](opening-22470514.json.gz) сохранены ответы, включая
использованные поля receipt и заголовков. Первая команда выполняет офлайн-проверку,
вторая повторяет чтения и обновляет этот файл. В архиве 71 ответ, включая цепочку оракула, фильтры логов и событие ConfigSet агрегатора Chainlink. SHA-256 gzip-файла 042885882baee8d7af37cb217d5a62d1daa4cd1a721c325ed04f39fc15312e45.

```sh
ctest --test-dir build -R Aave.ArchivedPaperOpening --output-on-failure
python3 -B tests/check_aave_paper_archive.py ./build/defi-risk-engine --capture https://rpc.mevblocker.io
```

Для FR-MODE-08/К1 испытание `Aave.ResumesAfterSigkill` прерывает CLI после конца блока 22 470 514, пока источник ожидает следующий блок. Узел затем отдаёт блок 22 470 515. В непрерывном и восстановленном прогонах совпали все 15 событий, начальная позиция, расходы и итоговый отчёт. Отдельно проверяется восстановление внутри блока на фиксированных входах во всех трёх режимах. Ответы для второго блока получены от MEV Blocker. SHA-256 файла [followup-22470515.json.gz](followup-22470515.json.gz) равен `90455cedc96860b196dbfb0617d189f7c0c236f7199cba2ee4afc4fb3275e755`.

```sh
ctest --test-dir build -R Aave.ResumesAfterSigkill --output-on-failure
python3 -B tests/check_aave_resume.py ./build/defi-risk-engine --capture https://rpc.mevblocker.io
```

На том же блоке режим `live` читает публичный счёт из события Supply образцовой транзакции. Залог составляет 214 555,462091712792949877 PT, долг 185 856,989973 USDC и LTV 0,88052089. Для цели 0,8 программа рекомендует держать. При цели 0,883 она рекомендует увеличить долг на 4 472,481433 USDC. Цель 0,9 превышает предел заимствования eMode (0,884), поэтому увеличение долга недоступно. Во всех трёх запусках балансы сохраняются. Ответы включают оба balanceOf, getUserAccountData и котировки для фактического залога. Девять дополнительных вызовов получены от MEV Blocker. SHA-256 [live-22470514.json.gz](live-22470514.json.gz) равен `508f6a3e4eac69995e2f60b52167da1d8c9938f11326342775ee1697e7fa7513`.

```sh
ctest --test-dir build -R Aave.ArchivedLiveRecommendation --output-on-failure
python3 -B tests/check_aave_live_archive.py ./build/defi-risk-engine --capture https://rpc.mevblocker.io
```

Для FR-EXEC-03/К2 `Aave.DiscountedQuotes` подменяет состояние пула во втором блоке контрольного сценария. Поочерёдно исключаются рынок PT и все четыре площадки sUSDe/USDC. На текущем и предыдущем блоках оракул Aave оценивает PT, sUSDe и USDC. Для каждого обмена тест сверяет выход по пулу и по оракулу на предыдущем каноническом блоке, входной объём и новую сумму после скидки. Дополнительные варианты проверяют повреждённый ответ о наличии пула, несовпадение объёма, данные будущего блока и нулевую скидку.

```sh
ctest --test-dir build -R Aave.DiscountedQuotes --output-on-failure
```

## Возможность внешнего paper-trading

На блоке Ethereum 26 578 430 проверены `getReservesList()` пула, `symbol()` каждого
из 68 резервов и `expiry()` всех 16 токенов с символом PT-. У всех 16 срок уже
наступил. Максимальный срок 1 792 627 200 (22 октября 2026 года, UTC), время
блока 1 796 647 607. Для актуальной проверки можно передать `--block latest`.
[Блок проверки](https://etherscan.io/block/26578430).

```sh
python3 -B tests/aave_upgrade_history_test.py --paper-markets-rpc https://eth-mainnet.public.blastapi.io --block 0x1958dfe
```

## Цепочка оракула PT-sUSDe-31JUL2025

Для FR-RISK-01/02/04 взяты 100 блоков Ethereum от 22 900 000 до 23 098 000 с шагом 2 000. На 68 блоках PT ещё не погашен, на 32 погашен. Адреса получены по ссылкам контрактов в каждом блоке. Независимый разбор использует проверенный исходный код и ABI компонентов.

| Компонент | Контракт и способ чтения |
|---|---|
| Aave PoolAddressesProvider | `0x2f39d218133afab8f2b819b1066c7e434ad94e9e`. Метод `getPriceOracle()` возвращает AaveOracle. |
| AaveOracle | `0x54586be62e3c3580375ae3723c145253060ca0c2`. Метод `getSourceOfAsset(PT)` возвращает адаптер резерва. |
| PendlePriceCapAdapter | `0x759b9b72700a129cd7ad8e53f9c99cb48fd57105`. Методы `PENDLE_PRINCIPAL_TOKEN()` и `ASSET_TO_USD_AGGREGATOR()` определяют PT и источник цены. [Проверенный контракт](https://sourcify.dev/server/v2/contract/1/0x759b9b72700a129cd7ad8e53f9c99cb48fd57105?fields=sources,abi) |
| PriceCapAdapterStable | `0xc26d4a1c46d884cff6de9800b6ae7a8cf48b4ff8`. Метод `ASSET_TO_USD_AGGREGATOR()` возвращает прокси фида USDT/USD. [Проверенный контракт](https://sourcify.dev/server/v2/contract/1/0xc26d4a1c46d884cff6de9800b6ae7a8cf48b4ff8?fields=sources,abi) |
| Chainlink proxy | `0x3e7d1eab13ad0104d2750b8863b489d65364e32d`. Метод `aggregator()` возвращает обслуживающий контракт. [Прокси USDT/USD](https://etherscan.io/address/0x3e7d1eab13ad0104d2750b8863b489d65364e32d#readContract) |
| AccessControlledOCR2Aggregator 1.0.0 | `0x0d5f4aadf3fde31bbb55db5f42c080f18ad54df5`. Имя и версию возвращает `typeAndVersion()`. [Контракт агрегатора](https://etherscan.io/address/0x0d5f4aadf3fde31bbb55db5f42c080f18ad54df5#readContract) |

Программа берёт цену базового актива из `PriceCapAdapterStable.latestAnswer()` и применяет дисконт PendlePriceCapAdapter. Ставка на выборке составляет 7,5124% годовых. Сначала контракт округляет вниз произведение ставки WAD и времени до погашения в секундах, делённое на 31 536 000. Затем умножает базовую цену на оставшуюся после дисконта долю и снова округляет вниз. После погашения дисконт равен нулю. На всех 100 блоках результат до минимальной единицы 10⁻⁸ USD совпал с `PendlePriceCapAdapter.latestAnswer()` и `AaveOracle.getAssetPrice(PT)`. Для основной выборки использован Blast. Итоговую цену на тех же канонических хешах отдельно вернули MEV Blocker (81 блок) и dRPC (19). SHA-256 выборки `7603de09826daa3dd86c8740f4a6d9b9040eb13b0aaa87546917e79a198b451b`. [Входы и сверки](pt-susde-july-oracle-v1.jsonl) · [Формула в исходном контракте](https://github.com/aave-dao/aave-price-feeds/blob/main/src/contracts/PendlePriceCapAdapter.sol)

На блоке 22 900 000 рабочий источник Aave прочитал полный путь от реестра до агрегатора и цену по формуле. Ответы MEV Blocker сохранены отдельно, с исходными параметрами eth_call. При подмене цены на одну единицу либо адреса адаптера проверка прекращается. Адрес для чтения балансов имеет нулевые залог и долг. Позиция с положительными балансами проверена отдельной выборкой выше. [Архив ответов](oracle-source-22900000.json) · [Автотест](../../tests/aave_oracle_history_test.py)

```sh
ctest --test-dir build -R 'Aave.OracleHistory' --output-on-failure
python3 -B tools/aave_oracle_history.py --rpc https://eth-mainnet.public.blastapi.io \
  --reference-rpc https://rpc.mevblocker.io --block 22900000
python3 -B tools/aave_oracle_history.py --rpc https://rpc.mevblocker.io \
  --capture-source 22900000 > build/aave-raw-22900000.json
```

Без `--block` команда с двумя RPC проходит все 100 высот. Бесплатный узел может ограничить частоту чтения. Повтор отдельного блока использует тот же хеш и параметры.
