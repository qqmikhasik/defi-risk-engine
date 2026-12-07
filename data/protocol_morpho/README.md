# Публичная позиция Morpho на десяти блоках Ethereum

Набор v1 для FR-POS-01/К1 содержит состояние на конец блоков 22720446–22720455. На первом блоке в логе 166 опубликовано событие `Borrow`. Адрес заёмщика взят из поля `onBehalf` этого события. Все десять блоков предшествуют погашению PT. [Транзакция займа](https://etherscan.io/tx/0xacdde22ae67b380918737815ea1d4f37bb8b4debf587578a3fb17cf9c82fa782) · [Рынок PT-sUSDe/USDC](https://app.morpho.org/ethereum/variable/0xbc552f0b14dd6f8e60b760a534ac1d8613d3539153b4d9675d697e048f2edc7e)

В `snapshots.jsonl` одна JSON-запись на блок. Суммы даны целыми в минимальных единицах, ставка и LLTV имеют масштаб 10¹⁸, цена оракула выражена в минимальных единицах займа за минимальную единицу PT с масштабом 10³⁶. SHA-256 файла UTF-8/LF равен `450b87c35bdf9b09e53b071f324e43e03946cd4703caa5bf9aea6031e419d83d`.

Количества взяты из `position` и `market`. Ставку вернул `borrowRateView` AdaptiveCurveIRM с параметрами и состоянием этого рынка. Цена взята из `price()` и сверена с произведением показания фида на `SCALE_FACTOR`. По проверенному коду это MorphoChainlinkOracleV2 с единственным PendleChainlinkOracle в режиме PT_TO_ASSET, окно 900 секунд. [Оракул Morpho](https://eth.blockscout.com/address/0x1376913337cec523b4ddead8a60edb1fa43ff1e3?tab=contract) · [Базовый фид Pendle](https://eth.blockscout.com/address/0x559d4ab011541a3cc0ca893bfcfa1df40c6531d7?tab=contract) · [Формула начисления процентов](https://github.com/morpho-org/morpho-blue/blob/main/src/libraries/periphery/MorphoBalancesLib.sol)

Повторное чтение того же набора требует Python 3 и архивного Ethereum RPC с поддержкой EIP-1898. Команда для Bash, запуск из корня репозитория:

```sh
blocks=()
for block in {22720446..22720455}; do blocks+=(--block "$block"); done
python3 tools/protocol_snapshot.py \
  --rpc https://eth-mainnet.public.blastapi.io \
  --market 0xbc552f0b14dd6f8e60b760a534ac1d8613d3539153b4d9675d697e048f2edc7e \
  --account 0x302892a9a3fe7094e4ba96fe5a20a28e05f408ea \
  "${blocks[@]}" > /tmp/morpho-v1.jsonl
sha256sum /tmp/morpho-v1.jsonl
```

Офлайн-тест проверяет SHA-256, цепочку хешей блока и результат C++ независимым вычислением в целых Python по формуле Morpho. Он сравнивает долг, стоимость залога, максимальный долг по LLTV и признак ликвидации на каждом блоке.

## Котировки продажи всей позиции

`quotes-v1.jsonl` содержит два последовательных вызова на каждом хеше из `snapshots.jsonl`. Pendle RouterStatic возвращает sUSDe за весь залог PT. Это разрешённый токен вывода SY. Затем BalancerQueries выдаёт USDC за полученный объём sUSDe. Учётным активом оракула PT остаётся USDe. На блоке 22720446 продажа 887079,847144828810612220 PT даёт 746045,562587516848813841 sUSDe, второй обмен даёт 195365,297736 USDC. [Pendle RouterStatic](https://docs.pendle.finance/pendle-v2-dev/Backend/RouterStatic) · [Адреса Balancer V2](https://docs-v2.balancer.fi/reference/contracts/deployment-addresses/mainnet.html)

Сравниваются четыре известных прямых пула Ethereum для этой пары. Для Balancer V2 берутся резервы пула из Vault, для Curve и Uniswap V2 запрашиваются собственные резервы, для Uniswap V3 оба баланса токенов. На десяти проверенных блоках Balancer имеет больше каждого из токенов, чем любой из трёх остальных пулов. Поиск всех иных площадок в эту проверку не входит. Когда среди этих четырёх пулов нет единственного лидера по обоим запасам, адаптер возвращает ошибку.

Два архивных узла независимо вернули одинаковые значения для всех десяти обменов. SHA-256 набора котировок v1 равен `d6d5acbc19f15ea199b8fb7c69600e084bb552e685106be8ed213c2a83025b55`. Команда воспроизведения:

```sh
python3 tools/protocol_quotes.py --rpc https://eth-mainnet.public.blastapi.io \
  data/protocol_morpho/snapshots.jsonl > /tmp/quotes-v1.jsonl
sha256sum /tmp/quotes-v1.jsonl
```

## Проверка цены оракула на 100 блоках

`oracle-v1.jsonl` хранит результаты `observe([900,0])`, текущий индекс SY, сохранённый индекс PY и признак его кеширования, срок погашения PT, масштаб оракула и независимый ответ `price()`. Для проверки выбраны десять блоков примера и 90 блоков от 22300000 до 23190000 с шагом 10000. Набор включает блоки до и после погашения. SHA-256 v1 равен `bbbdece3f36723e265551882a286072104b4f484c6fab24e7edf0122a409cde0`.

Расчёт C++ интегрирует среднее значение ln implied rate по разности двух накопленных наблюдений, вычисляет exp с целочисленными округлениями LogExpMath, берёт обратный курс, учитывает индексы SY и PY и масштаб Morpho. Эталонное поле `price` участвует только в сравнении. Первичные наблюдения получены прямыми вызовами `market.observe`; восстановление самих накопленных наблюдений из исторического потока событий проверяется отдельно. [Формула PendlePYOracleLib](https://github.com/pendle-finance/pendle-core-v2-public/blob/82e69f0b2279c85f250a87cb0fe16a2b432ebb72/contracts/oracles/PtYtLpOracle/PendlePYOracleLib.sol)

```sh
blocks=()
while read -r block; do blocks+=(--block "$block"); done < <(
  { seq 22720446 22720455; seq 22300000 10000 23190000; } | sort -n
)
python3 tools/protocol_oracle_history.py --rpc https://eth-mainnet.public.blastapi.io \
  "${blocks[@]}" > /tmp/oracle-v1.jsonl
sha256sum /tmp/oracle-v1.jsonl
```

## Дополнение истории до блока 23 030 000

В [наборе v1](pendle-23030000-v1.json) сохранены 71 Swap с предшествующим UpdateImpliedRate, хеши блоков и транзакций. История продолжает исходные 9226 сделок, использованные в К3. Для цены блока 23 030 000 интеграл по сделкам в окне 900 с даёт 192604263965735514876 WAD·с. Контракт и реализация на C++ вернули 999559214570248913000000. SHA-256 файла `0cee379a78b34866cdebb9d3453ab9f4075140897b97f2d4975ff1b4939e4123`.

Два RPC независимо вернули одинаковую историю логов и хеши. Для второго набора логов цену по каноническому хешу предоставил отдельный архив состояния. Команды из корня репозитория в Linux:

```sh
python3 -B tools/check_pendle_23030000.py --repo . --probe build/tests/protocol_probe \
  --rpc https://rpc.mevblocker.io --chunk 2000 \
  --rpc https://eth.blockrazor.xyz --second-chunk 25 \
  --second-price-rpc https://eth-mainnet.public.blastapi.io > build/pendle-23030000.json
cmp build/pendle-23030000.json data/protocol_morpho/pendle-23030000-v1.json
ctest --test-dir build -R ProtocolMorpho.TwapFromPublishedSwaps --output-on-failure
```

## PT-sUSDe-25FEB2027 и линейный MetaOracle

Набор [linear-meta-v1.jsonl](linear-meta-v1.jsonl) содержит 100 заранее выбранных высот от 26 573 000 до 26 577 950 с шагом 50. На каждом каноническом хеше Blast прочитал текущую ветвь, годовой дисконт, дату погашения и ответы фидов. MEV Blocker отдельно вернул цену корневого контракта. На всех ста блоках действовала основная ветвь. SHA-256 файла `147e889e8e260e5febb19361a8a42ca348abf1edd7c3bf3a5e97ef20b938ee90`.

Верхний контракт MetaOracleDeviationTimelock выбирает между двумя MorphoChainlinkOracleV2. Основной использует PendleSparkLinearDiscountOracle. Резервный дополнительно умножает на отношение цен двух фидов. Если код или состав известной цепочки меняется, источник требует новой проверки. В формуле линейного фида `updatedAt` равен 0 по контракту. [Корневой контракт](https://etherscan.io/address/0x7281b7d67725a4fa37819915b2accb6438b7c3cc#code) · [Линейный фид](https://etherscan.io/address/0x9f1b325d13bb04ecb9fa53dfc48363ec69186bd7#code)

```sh
python3 -B tools/check_linear_meta.py --rpc https://eth-mainnet.public.blastapi.io --rpc https://rpc.mevblocker.io > build/linear-meta.jsonl
cmp build/linear-meta.jsonl data/protocol_morpho/linear-meta-v1.jsonl
ctest --test-dir build -R ProtocolMorpho.LinearMetaPrice --output-on-failure
```

Для виртуального открытия оценка газа равна произведению 990 824 единиц исторического открытия на верхнюю медиану фактических цен газа блока. Перевод в USDC использует ETH/USD и USDC/USD на том же хеше. На проверенном маршруте Pendle сообщает сбор в SY. Для сравнения объёмов опорная котировка составляет 10⁻⁶ токена. Сбор Uniswap V2 составляет 0,3%, ценовое воздействие вычисляется по резервам до обмена. Обе составляющие уже входят в количество полученного токена. В сценарии закрытия и ребалансировки используется тот же бюджет единиц газа. [Историческое открытие](opening-22516665.md) · [Историческая ребалансировка](increase-22494433.md)

## Оценка по оракулу для скидки FR-EXEC-03/К2

Для продажи PT за sUSDe нужны цена одного PT по оракулу Morpho и цена одного sUSDe в USDC. Для второй ноги достаточно цены sUSDe в USDC. Источник получает цены sUSDe и USDC в одной валюте из Ethereum Core Aave Oracle, адрес которого возвращает PoolAddressesProvider на том же блоке. Оба токена учитываются в минимальных единицах. При 18 знаках sUSDe и 6 знаках USDC цена одной минимальной единицы sUSDe равна отношению двух показаний, делённому на 10¹². [Ответы архивного MEV Blocker на блоках 22 720 446 и 24 200 000](quote-oracle-susde-v1.json)

Для первой ноги проверяется рынок Pendle заданного PT. Для второй учебный реестр охватывает Curve, Balancer, Uniswap V2 и Uniswap V3. При успешном ответе `eth_getCode = 0x` для каждого адреса соответствующей ноги на одном каноническом хеше источник сообщает об отсутствии пула в реестре. При частично развёрнутом реестре сравниваются резервы существующих пулов. Ошибка чтения, нулевой резерв, неожиданный ABI или спорное лидерство оставляют котировку недоступной.

В paper-trading при отсутствии пула проверяются принятые блоки до текущего в обратном порядке. Если котировка на нужную сумму отсутствует в кеше, источник повторяет запрос на сохранённом каноническом хеше. Скидка и блок сравнения попадают в журнал и в отчёт об исполнении. В сетевом тесте отдельно исключён каждый из двух пулов, проверены суммы и совпадение журнала при повторном backtest. [Сквозной тест](../../tests/check_network_discount.py)

Для раннего PT-sUSDe-5FEB2026 на блоке 24 200 000 два архива, MEV Blocker и SolidRPC, вернули за 1 PT ровно 819686027708548875 минимальных единиц sUSDe. За этот объём Uniswap V2 вернул 991264 минимальные единицы USDC. Хеш блока `0x2c3d224d18f16ded622cb7ccaa929552c2a05f570ef0c1df8c92f19095ee7534`. Проверка подтверждает обе котировки. Для расчёта расходов виртуального открытия на этом рынке ещё нужны его данные по газу и разложение потерь на комиссию и проскальзывание. Котировки sUSDe/USDC также применимы к июльскому рынку. Гибридный PT-reUSD имеет другой базовый актив.
