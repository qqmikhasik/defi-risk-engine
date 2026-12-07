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

add_library(defi_risk_core src/morpho_position.cpp src/risk_corridor.cpp src/protocol_uint.cpp
    src/risk_model.cpp src/sqlite_input.cpp src/run_settings.cpp src/event_engine.cpp src/market_history.cpp src/protocol_morpho.cpp src/protocol_oracle.cpp src/run_backtest.cpp src/run_journal.cpp src/checkpoint_journal.cpp src/network_run.cpp src/aave_run.cpp)
target_compile_definitions(defi_risk_core PRIVATE DRE_MARKET_STREAM_PATH="${PROJECT_SOURCE_DIR}/tools/market_stream.py"
    DRE_AAVE_SOURCE_PATH="${PROJECT_SOURCE_DIR}/tools/aave_source.py")
# Уже поставляемые в Linux библиотеки, загрузка пакетов при сборке не нужна.
find_library(DRE_SQLITE NAMES sqlite3 libsqlite3.so.0 REQUIRED)
find_library(DRE_CRYPTO NAMES crypto libcrypto.so.3 REQUIRED)
find_library(DRE_ZLIB NAMES z libz.so.1 REQUIRED)
target_link_libraries(defi_risk_core PRIVATE ${DRE_ZLIB} ${DRE_SQLITE} ${DRE_CRYPTO})
target_include_directories(defi_risk_core PUBLIC src)
target_compile_options(defi_risk_core PRIVATE ${DRE_WARNINGS})

add_executable(defi-risk-engine src/main.cpp)
target_link_libraries(defi-risk-engine PRIVATE defi_risk_core)
target_compile_options(defi-risk-engine PRIVATE ${DRE_WARNINGS})

enable_testing()
add_subdirectory(tests)
add_subdirectory(bench)
