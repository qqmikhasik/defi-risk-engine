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
