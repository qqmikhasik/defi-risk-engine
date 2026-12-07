cmake_minimum_required(VERSION 3.25)

project(defi-risk-engine
    VERSION 0.1.0
    DESCRIPTION "Риск ликвидации кредитной позиции с плечом в DeFi"
    LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Предупреждения для собственного кода; на зависимости не распространяются.
set(DRE_WARNINGS -Wall -Wextra -Wpedantic)
option(DRE_WARNINGS_AS_ERRORS "Останавливать сборку при предупреждениях проекта" OFF)
if(DRE_WARNINGS_AS_ERRORS)
    list(APPEND DRE_WARNINGS -Werror)
endif()

add_library(defi_risk_core STATIC src/morpho_position.cpp src/risk_corridor.cpp src/protocol_uint.cpp
    src/risk_model.cpp src/sqlite_input.cpp src/run_settings.cpp src/event_engine.cpp src/market_history.cpp src/protocol_morpho.cpp src/protocol_oracle.cpp src/run_backtest.cpp src/run_journal.cpp src/checkpoint_journal.cpp src/network_run.cpp src/aave_run.cpp)
# Уже поставляемые в Linux библиотеки, загрузка пакетов при сборке не нужна.
find_library(DRE_SQLITE NAMES sqlite3 libsqlite3.so.0 REQUIRED)
find_library(DRE_CRYPTO NAMES crypto libcrypto.so.3 REQUIRED)
find_library(DRE_ZLIB NAMES z libz.so.1 REQUIRED)
target_link_libraries(defi_risk_core PRIVATE ${DRE_ZLIB} ${DRE_SQLITE} ${DRE_CRYPTO})
target_include_directories(defi_risk_core PUBLIC src)
target_compile_options(defi_risk_core PRIVATE ${DRE_WARNINGS})

# Клиент чтения Ethereum использует системный HTTPS и JSON-функции SQLite.
find_package(CURL 7.85 REQUIRED)
target_sources(defi_risk_core PRIVATE
    src/ethereum_rpc.cpp src/history_period.cpp src/history_prefetch.cpp src/history_store.cpp src/history_archive.cpp src/minimum_sale.cpp
    src/aave_contracts.cpp src/aave_market.cpp src/aave_snapshot.cpp src/aave_store.cpp
    src/aave_input.cpp src/aave_quotes.cpp)
target_link_libraries(defi_risk_core PRIVATE CURL::libcurl)
target_sources(defi_risk_core PRIVATE src/bulk_history.cpp)
target_sources(defi_risk_core PRIVATE src/morpho_stream.cpp src/morpho_recording.cpp
    src/morpho_reader.cpp src/morpho_feed.cpp src/morpho_quotes.cpp src/morpho_history.cpp)

add_executable(defi-risk-engine src/main.cpp)
target_link_libraries(defi-risk-engine PRIVATE defi_risk_core)
target_compile_options(defi-risk-engine PRIVATE ${DRE_WARNINGS})

include(GNUInstallDirs)
install(TARGETS defi-risk-engine RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
set(DRE_DATA_DIR "${CMAKE_INSTALL_DATADIR}/defi-risk-engine")
install(FILES examples/control.conf examples/control-v1.manifest examples/control-v1.sqlite
    examples/morpho-replay.conf examples/morpho-history.conf
    examples/morpho-paper.conf examples/morpho-live.conf DESTINATION "${DRE_DATA_DIR}/examples")
set(DRE_AAVE_EXAMPLE examples/aave-july-2025)
install(FILES ${DRE_AAVE_EXAMPLE}/backtest.conf ${DRE_AAVE_EXAMPLE}/market.manifest
    ${DRE_AAVE_EXAMPLE}/market.manifest.rpc.sqlite ${DRE_AAVE_EXAMPLE}/journal.jsonl.gz
    ${DRE_AAVE_EXAMPLE}/report.txt DESTINATION "${DRE_DATA_DIR}/${DRE_AAVE_EXAMPLE}")
install(FILES data/protocol_morpho/paper-26578486-v1/delivery.jsonl
    DESTINATION "${DRE_DATA_DIR}/data/protocol_morpho/paper-26578486-v1")

include(CTest)
option(DRE_BUILD_BENCHMARKS "Собирать бенчмарки Google Benchmark" ${BUILD_TESTING})
if(BUILD_TESTING)
    add_subdirectory(tests)
endif()
if(DRE_BUILD_BENCHMARKS)
    add_subdirectory(bench)
endif()
