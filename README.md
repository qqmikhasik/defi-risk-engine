# DeFi Risk Engine

Консольная программа для оценки риска ликвидации позиции с залогом Pendle PT и долгом в USDC на Morpho и Aave v3. На каждом блоке движок считает долг и стоимость залога, оценивает риск, принимает решение и записывает его причины. Виртуальный приказ, выставленный на блоке N, может исполниться на N + 1. Подключение к Ethereum используется только для чтения. [Требования](docs/requirements/functional.md) · [Архитектура](docs/adr/architecture.md) · [Матрица критериев](docs/acceptance-matrix.md)

Первый пример воспроизводит без сети два блока Aave. Чтобы исследовать свой период, начните с получасового примера Morpho в разделе «История за свой период». В обоих случаях программа выводит капитал и записывает каждое решение в журнал.

## Первый запуск в Docker

Команды выполняются в терминале Linux. Для примера подойдёт Ubuntu 24.04 x86-64, в том числе в WSL 2. Для загрузки проекта и сборки образа нужен интернет. Сам тест использует архив Ethereum, включённый в образ.

### 1. Подготовьте Git и Docker

На чистой Ubuntu установите Git и Docker из репозитория Ubuntu и запустите службу. Когда apt предложит продолжить установку `[Y/n]`, нажмите Enter. Если Git и Docker уже работают, перейдите к шагу 2.

```bash
sudo apt update
sudo apt install ca-certificates git docker.io docker-buildx
sudo systemctl start docker
sudo docker version
```

В выводе `docker version` должны быть разделы `Client` и `Server`. В примере доступ к системной службе Docker даёт `sudo`. Если у вашего пользователя уже есть доступ к Docker, можно выполнять команды `docker` без `sudo`.

### 2. Создайте рабочую папку и скачайте проект

```bash
mkdir -p ~/projects
cd ~/projects
git clone --branch main https://github.com/qqmikhasik/defi-risk-engine.git
cd defi-risk-engine
ls Dockerfile
git rev-parse --short HEAD
```

Git создаст папку `~/projects/defi-risk-engine`. Если вы скачали ZIP с GitHub, распакуйте его и перейдите в каталог, в котором `ls Dockerfile` выводит `Dockerfile`. Следующие команды выполняйте из этого каталога.

### 3. Соберите образ

```bash
sudo docker build --platform linux/amd64 -t defi-risk-engine:local .
```

Точка в конце команды указывает каталог с исходниками. Docker соберёт программу по `Dockerfile` и сохранит образ под именем `defi-risk-engine:local`.

### 4. Запустите программу без конфига

Из терминала Linux запустите собранный образ. По умолчанию он вызывает `defi-risk-engine --help`. Программа напечатает справку по-русски и завершится с кодом 0. Для справки не нужны интернет, кошелёк и файлы данных.

```bash
sudo docker run --rm --network none defi-risk-engine:local
```

В начале справки найдите свой режим. Для `backtest` нужны начальный капитал и исторические данные, для `paper-trading` нужны капитал и адрес узла Ethereum, для `live` нужны публичный адрес счёта и адрес узла. Далее программа объясняет поля `run.conf`, единицы и значения по умолчанию. Например, `target=0.60` задаёт целевое отношение долга к стоимости залога 60 %, а `depeg=0.05` задаёт сценарное падение цены базового актива на 5 %.

После установки через CMake ту же справку выводит `"$HOME/.local/bin/defi-risk-engine" --help`. При запуске бинарника без аргументов текст справки выводится в stderr с кодом 2.

Самопроверка обязательных полей: передайте пустой файл настроек. Ожидается сообщение `Ошибка: mode: обязательный параметр`, а `echo $?` должно вывести `1`.

```bash
sudo docker run --rm --network none defi-risk-engine:local --config /dev/null
echo $?
```

Чтобы запустить выбранный режим со своими данными, перейдите к разделу [Как выбрать режим и параметры](#как-выбрать-режим-и-параметры). При запуске прогона движок отдельно печатает легенду выходных метрик, в том числе LTV и health factor. [Требование к настройкам](docs/requirements/functional.md#fr-mode-05-настройки) · [Требование к легенде](docs/requirements/functional.md#fr-out-01-легенда-метрик)

### 5. Запустите пример и проверьте результат

Команда создаёт виртуальную позицию Aave v3 и обрабатывает два исторических блока. Папка `runs/aave` принимает файлы из контейнера. После его завершения отчёт и журнал останутся в этой папке.

```bash
mkdir -p runs/aave
sudo docker run --rm --network none --read-only --user "$(id -u):$(id -g)" \
  --mount "type=bind,source=$PWD/runs/aave,target=/work" \
  defi-risk-engine:local --config /usr/local/share/defi-risk-engine/examples/aave-july-2025/backtest.conf \
  > runs/aave/report.txt
tail -n 1 runs/aave/report.txt
cmp runs/aave/run.jsonl.gz examples/aave-july-2025/journal.jsonl.gz &&
  cmp runs/aave/report.txt examples/aave-july-2025/report.txt &&
  echo 'Проверка пройдена: журнал и отчёт совпали с эталоном.'
```

На двух блоках 22 824 251–22 824 252 от 1 июля 2025 года начальные 1 000 USDC дали **988,952096 USDC** при целевом LTV 60 %. В выводе `covered_blocks=2`, `rebalances=0`, `liquidations=0`. Успешный `cmp` завершается без вывода. Денежные поля отчёта с окончанием `_usdc` хранят миллионные доли USDC. Полный текст рекомендаций и итоговый JSON находятся в `runs/aave/report.txt`, параметры и события в `runs/aave/run.jsonl.gz`. [Настройки и эталонный результат](examples/aave-july-2025)

Для проверки исполнения виртуального приказа есть отдельный синтетический пример.

```sh
mkdir -p runs/control
sudo docker run --rm --network none --read-only --user "$(id -u):$(id -g)" \
  --mount "type=bind,source=$PWD/runs/control,target=/work" \
  defi-risk-engine:local --config /usr/local/share/defi-risk-engine/examples/control.conf \
  > runs/control/report.txt
tail -n 1 runs/control/report.txt
gzip -cd runs/control/decisions.jsonl.gz | head -n 2
```

На десяти синтетических блоках программа начинает с 1 000 USDC и заканчивает с 1 000 USDC. В последней строке отчёта должны быть `"rebalances":1`, `"liquidations":0` и `"final_equity_usdc":"1000000000"`. В gzip-журнале первая строка описывает условия прогона, следующие содержат события, решения и виртуальные операции.

Для офлайн-повтора более длинного наблюдения Morpho используйте запись paper-trading. В записи зафиксированы рынок PT-sUSDe-25FEB2027, капитал 100 USDC, целевой LTV 0,50 и ответы на запросы именно для этой позиции. После открытия прошли 78 блоков, в журнале есть также два события связи. [Происхождение записи](data/protocol_morpho/paper-26578486-v1/README.md)

```sh
mkdir -p runs/replay
sudo docker run --rm --network none --read-only --user "$(id -u):$(id -g)" \
  --mount "type=bind,source=$PWD/runs/replay,target=/work" \
  defi-risk-engine:local --config /usr/local/share/defi-risk-engine/examples/morpho-replay.conf \
  > runs/replay/report.txt
```

## Установка через CMake

Для Ubuntu 24.04 нужны CMake 3.25+, g++ 13+, make и заголовки системных SQLite, OpenSSL, zlib и libcurl 7.85+. Этой сборке достаточно пакетов Ubuntu. После установки запускать программу можно из любой рабочей папки. Каталог `$prefix/share/defi-risk-engine` содержит входные данные примеров.

```sh
sudo apt-get update
sudo apt-get install --no-install-recommends ca-certificates cmake g++ make \
  libcurl4-openssl-dev libsqlite3-dev libssl-dev zlib1g-dev
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=OFF -DDRE_BUILD_BENCHMARKS=OFF -DDRE_WARNINGS_AS_ERRORS=ON
cmake --build build-release --parallel 2
prefix="$HOME/.local"
cmake --install build-release --prefix "$prefix"
mkdir -p runs/native
(cd runs/native && "$prefix/bin/defi-risk-engine" \
  --config "$prefix/share/defi-risk-engine/examples/aave-july-2025/backtest.conf" > report.txt)
"$prefix/bin/defi-risk-engine" --help
```

Для разработки конфигурация по умолчанию включает GoogleTest, Google Benchmark и проверки на Python 3.11+. CMake проверяет SHA-256 загружаемых архивов. Оба способа запускают один и тот же C++-движок.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DDRE_WARNINGS_AS_ERRORS=ON
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure
./build/bench/morpho_position_bench
```

Калькулятор без конфига сохранён для ручной сверки Morpho. Команда `defi-risk-engine 1000 0.95 760 0.915` выводит LTV 0,8 и health factor 1,14375.

## Как выбрать режим и параметры

Создайте файл `run.conf` из строк `имя=значение`. Задайте один рынок. Для Morpho `market` содержит 32-байтный идентификатор рынка с префиксом `0x`, для Aave v3 используется `aave-v3:0x<адрес PT>`.

| `mode` | Что делает программа | Что указать в конфиге |
|---|---|---|
| `backtest` | Прогоняет виртуальную позицию по истории | `capital` в USDC и `dataset` (манифест), либо совместимый `recording` |
| `paper-trading` | Открывает виртуальную позицию, читает новые блоки и моделирует исполнение | `capital` в USDC и HTTPS-адрес `rpc` |
| `live` | Читает баланс и долг публичного счёта, выводит рекомендации | Адрес счёта `account` и `rpc` |

Для собственного прогона создайте рабочую папку и перейдите в неё.

```bash
mkdir -p ~/dre-run
cd ~/dre-run
```

Создайте в этой папке `run.conf` с полями выбранного режима из таблицы выше. Для backtest поместите сюда также манифест и указанный в нём архив или файл записи. В конфиге используйте пути, доступные внутри контейнера. Команда подключает вашу папку как `/work`, где программа прочитает настройки и запишет журнал.

```bash
sudo docker run --rm --read-only --user "$(id -u):$(id -g)" \
  --mount "type=bind,source=$PWD,target=/work" \
  defi-risk-engine:local --config /work/run.conf
```

При установке через CMake из той же папки выполните `"$HOME/.local/bin/defi-risk-engine" --config run.conf`.

Например, для paper-trading на Morpho с капиталом 100 USDC и целевым LTV 50 % сохраните в `runs/paper/run.conf` следующий текст. Укажите узел Ethereum mainnet с доступом к требуемой истории. Старт позиции зависит от срока погашения, доступного займа, котировок на размер сделки и данных оракула.

```ini
mode=paper-trading
market=0x00f01e6f516adca8e48311fcbb9e86417ea8b8067d2c584dabb9d10edb220c5d
rpc=https://ethereum-rpc.publicnode.com
capital=100
target=0.50
depeg=0.05
journal=paper.jsonl.gz
recording=paper.jsonl
```

В поставке есть две готовые конфигурации для Ethereum. Скопируйте нужную в отдельный каталог, чтобы туда же записать поток и журнал. Пример live указывает публичный счёт, на котором 7 декабря 2026 года наблюдалась позиция PT-sUSDe-25FEB2027 / USDC. При выборе другого счёта проверьте, что его позиция на указанном рынке открыта. [Конфигурация paper](examples/morpho-paper.conf) · [Конфигурация live](examples/morpho-live.conf)

```sh
prefix="$HOME/.local"
mkdir -p runs/my-live
cp "$prefix/share/defi-risk-engine/examples/morpho-live.conf" runs/my-live/run.conf
(cd runs/my-live && "$prefix/bin/defi-risk-engine" --config run.conf)
```

В конфигурациях `morpho-live.conf` и `morpho-paper.conf` указаны два публичных узла. Программа сверяет каноническую вершину и при отказе чтения обращается к доступному узлу. Для paper используйте `morpho-paper.conf` и новый каталог. Ctrl+C завершает сеанс и сохраняет запись. Для live укажите `mode=live`, `account` с полным публичным адресом позиции и отдельный журнал. Для обоих режимов запуск с этого каталога записывает журнал рядом с конфигом. Ctrl+C завершает наблюдение с итоговым отчётом.

```sh
(cd runs/paper && "$HOME/.local/bin/defi-risk-engine" --config run.conf)
# Та же конфигурация в Docker
sudo docker run --rm -it --user "$(id -u):$(id -g)" \
  --mount "type=bind,source=$PWD/runs/paper,target=/work" \
  defi-risk-engine:local --config /work/run.conf
```

`target` задаётся в долях единицы. `target=0.70` означает 70 %. Входной `dataset` или `recording` программа ищет относительно файла настроек. Относительный `journal` относится к каталогу запуска. По умолчанию журнал называется `decisions.jsonl.gz`. Для каждого опыта используйте свою папку. Шаг `--config run.conf --step` доступен для SQLite-backtest Morpho.

## История за свой период

В `examples/morpho-history.conf` задан получасовой backtest для PT-sUSDe-31JUL2025 на Morpho. С 00:00 до 00:30 UTC 20 мая 2025 года движок обработал **все 150 блоков** (22 520 427–22 520 576) и принял **150 решений**. При начальном капитале 10 000 USDC и целевом LTV 60 % конечный капитал составил **9 910,255780 USDC**, результат за период −89,744220 USDC (−0,8974422 %). Ребалансировок и ликвидаций не было. Этот пример загружает историю из сети. Для быстрого автономного запуска используйте готовый архив Aave из начала README.

При сборе с пустым кешем на бесплатных узлах подготовка этого архива заняла **5 мин 51 с** (351,266 с, 7 548 новых чтений). SQD дважды ответил HTTP 529, и программа прочитала недостающие данные через архивный RPC. Автономный расчёт занял **1,921 с**. В двух независимо подготовленных архивах совпали все 155 событий журнала, включая 150 решений. [Проверка исторического прогона](docs/acceptance.md)

### Запуск через CMake

Если программа установлена в `$HOME/.local`, скопируйте конфиг в новую рабочую папку. Так исходный пример останется доступен и для следующего опыта.

```sh
mkdir -p runs/morpho-history
cp "$HOME/.local/share/defi-risk-engine/examples/morpho-history.conf" runs/morpho-history/run.conf
# Для своего периода отредактируйте start_date и end_date в runs/morpho-history/run.conf перед следующим шагом (UTC).
(
  set -e
  cd runs/morpho-history
  engine="$HOME/.local/bin/defi-risk-engine"
  "$engine" --check-history run.conf
  "$engine" --prepare-history run.conf
  "$engine" --config run.conf > report.txt
  tail -n 1 report.txt
)
```

### Запуск через Docker

Из корня распакованного проекта, где уже собран образ `defi-risk-engine:local`, выполните команды для того же опыта. Если архив уже подготовлен через CMake, сразу переходите к команде с `--config`.

```sh
mkdir -p runs/morpho-history
cp examples/morpho-history.conf runs/morpho-history/run.conf
# Для своего периода отредактируйте start_date и end_date в runs/morpho-history/run.conf перед следующим шагом (UTC).
(
  set -e
  cd runs/morpho-history
  for action in --check-history --prepare-history; do
    sudo docker run --rm --user "$(id -u):$(id -g)" --mount "type=bind,source=$PWD,target=/work" \
      defi-risk-engine:local "$action" /work/run.conf
  done
  sudo docker run --rm --network none --user "$(id -u):$(id -g)" --mount "type=bind,source=$PWD,target=/work" \
    defi-risk-engine:local --config /work/run.conf > report.txt
  tail -n 1 report.txt
)
```

`--check-history` находит финализированные блоки начала и конца периода и проверяет состояние рынка на его границах. `--prepare-history` загружает данные, проверяет непрерывность цепочки и воспроизводит расчёт автономно. Для этих двух команд нужен архивный Ethereum RPC с доступом к логам, `eth_getCode` и `eth_call` по историческому хешу (EIP-1898). При прерывании повторите подготовку с тем же конфигом. Программа использует сохранённые в SQLite ответы и пересчитывает позицию с начала интервала.

В папке `runs/morpho-history` появятся манифест `half-hour.manifest` и база `half-hour.manifest.rpc.sqlite`. Для переноса архива сохраните оба файла вместе. `--config` работает без сети, записывает журнал решений в `half-hour-decisions.jsonl.gz` и выводит отчёт в stdout. В командах выше он попадает в `report.txt`. Для проверенного получаса последняя строка содержит `"covered_blocks":150`, `"decisions":150` и `"final_equity_usdc":"9910255780"` в миллионных долях USDC.

### Изменить период, рынок или капитал

Скопируйте конфиг в отдельную папку, измените `start_date` и `end_date` и повторите три команды. Форматы дат — `YYYY-MM-DD` (полночь UTC) и `YYYY-MM-DDTHH:MM:SSZ`. Начало интервала включается, конец исключается. В `market` можно задать другой рынок, в `capital` начальные USDC, в `target` целевой LTV. Для другого размера позиции могут понадобиться новые котировки. Команда `defi-risk-engine --prepare-history новый.conf --reuse первый.manifest` проверит SHA-256 исходного архива того же рынка, возьмёт подходящие чтения и запросит остальные у узла. Для определения границ ей потребуется сеть.

Для этого же рынка проверены границы с `start_date=2025-05-20` до `end_date=2025-07-20`. В интервале 61 день и 436 258 блоков (22 520 427–22 956 684). Полный backtest и финансовый результат за 61 день пока не проверены.

В конфиге перечислены три бесплатных HTTPS-узла Ethereum. Скорость зависит от их нагрузки, доступных методов и ограничений на запросы. Опция `history_bulk=sqd` при подготовке запрашивает цены газа для групп до 64 блоков у публичного SQD Portal. Программа сверяет хеши и порядок транзакций каждого блока с Ethereum, а цены первого блока группы проверяет по архивному узлу. При отказе портала или расхождении данные берутся из `rpc`. Состояние контрактов и котировки читает архивный Ethereum RPC. Измерения приведены в `bench/sqd_history_evidence.md`.

## Исторические прогоны Morpho и Aave

Четыре коротких backtest открывают виртуальную позицию с конца первого блока и оценивают её на следующих блоках. В таблице указаны даты блоков Ethereum. В названии PT стоит дата его погашения. Итоговый капитал посчитан по оракулу с учётом остатка USDC и долга.

| Площадка и PT | Дата блоков (UTC) | Блоки | Целевой LTV | Капитал в начале, USDC | Капитал в конце, USDC |
|---|---|---|---:|---:|---:|
| Aave, PT-sUSDe-31JUL2025 | 12.05.2025 | 22 470 514–515 | 0,6 | 1 000 | 993,666978 |
| Morpho, PT-sUSDe-31JUL2025 | 19.05.2025 | 22 516 665–667 | 0,6 | 10 000 | 9 908,930845 |
| Morpho, PT-sUSDe-5FEB2026 | 09.01.2026 | 24 200 000–002 | 0,001 | 100 | 99,348428 |
| Aave, PT-sUSDe-5FEB2026 | 14.01.2026 | 24 235 596–597 | 0,6 | 1 000 | 818,020540 |

В январском прогоне Morpho на открытии доступно только 0,193173 USDC займа. На Aave в том же месяце крупнейшей статьёй расходов оказалось влияние объёма виртуальной покупки на цену (176,366300 USDC). Для sUSDe/USDC сравниваются четыре известных пула. Протоколы, суммы и происхождение котировок описаны в [архиве Morpho](data/protocol_morpho/README.md) и [архиве Aave](data/protocol_aave/README.md).

Обе проверки запускают штатный CLI, повторяют каждый backtest и сверяют итоговый отчёт с журналом. Из корня собранного проекта выполните

```sh
ctest --test-dir build -R '^(Aave|Morpho)\.HistoricalBacktest$' -V
```

### Проверка Morpho на десяти блоках

Десять последовательных блоков 22 720 446–22 720 455 содержат архивные цены оракула, состояние Morpho и историю ставок PT-sUSDe для калибровки. Долг виртуальной позиции пересчитывается из долей займа целочисленно. Для известных размеров продажи сохранены обе котировки выхода. В отдельном тесте штатный live CLI читает архивные снимки публичного счёта. На каждом из десяти блоков HF, LTV и обе котировки в журнале совпали с независимой сверкой. Начальная покупка, расходы и цены для отсутствующих объёмов смоделированы. Результат описывает поведение виртуальной позиции на этих входах. [Происхождение архивных данных](data/protocol_morpho/README.md) · [Генератор набора](tools/historical_dataset.py)

```sh
mkdir -p build/history
python3 -B tools/historical_dataset.py build/history
cp examples/historical-morpho.conf build/history/
./build/defi-risk-engine --config build/history/historical-morpho.conf > build/history.out
python3 tools/check_report.py historical-decisions.jsonl.gz build/history.out
```

Генератор предназначен для пустого каталога. Для повторного прогона готового набора достаточно последних двух команд.

## Сетевые режимы и пределы проверки

Конфигурация задаёт один рынок. Для Morpho нужен идентификатор рынка, для Aave v3 формат `aave-v3:0x<адрес PT>`. В `mode=live` программа читает состояние публичного счёта из `account` через `rpc`. В `mode=paper-trading` она ведёт виртуальную позицию с начальным `capital`. В paper-trading `recording` задаёт выходной файл для повтора. Для Morpho выберите новое имя с расширением `.jsonl`, для Aave новое имя с расширением `.sqlite`. После штатного окончания запуска задайте `mode=backtest`, сохраните `market`, `capital`, `target` и путь `recording`, а для результата укажите отдельный `journal`. Так программа воспроизводит сохранённый поток офлайн. Настройки RPC и счёта для своих запусков храните локально.

Внешний Morpho paper на PT-sUSDe-25FEB2027/USDC открыл виртуальную позицию от 100 USDC. На 78 следующих блоках позиция оставалась открыта. Второй узел независимо подтвердил цену, долг и стоимость выхода на десяти блоках. В записи сохранены обрыв RPC и догрузка. [Запись, контрольные суммы и повтор](data/protocol_morpho/paper-26578486-v1/README.md)

Для рынков с TWAP в том же файле можно задать `twap_horizon_seconds` (горизонт прогноза в секундах), `twap_paths` (число траекторий), `twap_seed` (начальное состояние генератора) и `epsilon` (допустимая вероятность). По умолчанию это 10 800 с, 200 000, 0 и 0,0001. Программа сохраняет фактические значения в заголовке журнала. Замеры времени и точности ниже относятся к опубликованному профилю.

## Что показала модель риска

На трёх синтетических наборах по 300 повторов все 900 оценок уложились в допуск до обоих концов независимого 97,5%-го интервала. На истории из 9 226 сделок после выбора 14-дневного окна получены **15 превышений из 631** для квантиля 0,99 и **5 из 631** для квантиля 0,999. Ожидаемые числа равны 6,31 и 0,631. На другом выпуске PT проверены 208 неперекрывающихся трёхчасовых прогнозов. Фактический максимум превысил квантиль 0,999 в 2 случаях из 208 при ожидаемых 0,208. В двусторонней точной биномиальной проверке p = 0,03757. Исторический критерий FR-RISK-07/К3 не пройден. [Методика и исходные данные](bench/risk_model_evidence.md) · [Исторический результат](bench/risk_model_history_results.txt)

В профиле Ubuntu 24.04 три раза получены 300 попаданий из 300 при 200 000 траекторий. Самый долгий расчёт занял 0,145213 с. В 83 полных пересчётах максимальное время составило 0,229693 с. В десяти событиях архивные позиции и котировки выхода; расходы в этом профиле моделируются. [Методика](bench/risk_model_evidence.md) · [Профиль Ubuntu](https://github.com/qqmikhasik/defi-risk-engine/actions/runs/47822395934)

Проект курса «Технологии в финансах», мехмат МГУ. Автор проекта Михаил Швайков.

### Восстановление Morpho после SIGKILL

При повторном запуске той же команды с тем же путём журнала программа читает
`<журнал>.checkpoint.sqlite`. Для backtest с набором или записью доставки она проверяет
версию, настройки и идентификатор входных данных, восстанавливает состояние расчётом
подтверждённого префикса и продолжает вывод с первого необработанного события.
Время восстановления зависит от длины префикса. Исходный неполный или повреждённый
gzip сохраняется рядом с журналом под именем `*.recover-*.damaged`. Успешное окончание
прогона удаляет контрольную точку. Для воспроизведения проверки служит CTest
`Backtest.ResumesAfterSigkill`.

В режимах live и paper-trading для Morpho файл `<журнал>.source.sqlite` хранит
подтверждённые события и ответы RPC, канонические заголовки, очередь логов текущего
блока и котировки. При перезапуске транспорт воспроизводит принятые запросы локально,
затем сверяет общий блок по хешу и продолжает чтение сети. Если был задан `recording`,
он восстанавливает и эту запись. Оба файла SQLite нужны до завершения. CTest
`Network.ResumesAfterSigkill` убивает PID основной программы на HTTP-фикстуре
до и после исполнения ожидающего приказа. Этот тест использует синтетические
экономические данные и сравнивает результат с непрерывным прогоном.
