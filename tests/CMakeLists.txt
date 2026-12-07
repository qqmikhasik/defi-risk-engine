include(FetchContent)

# GoogleTest: архив релиза, CMake сверяет контрольную сумму и отвергает подменённый файл.
FetchContent_Declare(googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.18.0.tar.gz
    URL_HASH SHA256=6e3191c1455468b3fc35a417fb565c1c5071aee1b7e7f85e30cf48a98d37d8b5
    SYSTEM)
set(BUILD_GMOCK OFF)
set(INSTALL_GTEST OFF)
FetchContent_MakeAvailable(googletest)

add_executable(morpho_position_test morpho_position_test.cpp bulk_history_test.cpp risk_corridor_test.cpp
    protocol_uint_test.cpp risk_model_test.cpp dataset_test.cpp event_engine_test.cpp risk_execution_acceptance_test.cpp protocol_morpho_test.cpp protocol_oracle_test.cpp backtest_test.cpp run_journal_test.cpp)
target_sources(morpho_position_test PRIVATE history_store_test.cpp minimum_sale_test.cpp morpho_rate_window_test.cpp)
target_compile_definitions(morpho_position_test PRIVATE DRE_EXAMPLE_DIR="${PROJECT_SOURCE_DIR}/examples")
target_link_libraries(morpho_position_test PRIVATE defi_risk_core GTest::gtest_main)
target_compile_options(morpho_position_test PRIVATE ${DRE_WARNINGS})

include(GoogleTest)
gtest_discover_tests(morpho_position_test)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
# Только проверки решений на заранее заданных событиях используют тестовый источник.
add_executable(morpho_fixture_cli ../src/main.cpp morpho_fixture_stream.cpp)
target_compile_definitions(morpho_fixture_cli PRIVATE DRE_FIXTURE_PYTHON="${Python3_EXECUTABLE}")
target_link_libraries(morpho_fixture_cli PRIVATE defi_risk_core)
target_compile_options(morpho_fixture_cli PRIVATE ${DRE_WARNINGS})
add_test(NAME Delivery.RelocatedInstall COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/delivery_install.py ${CMAKE_COMMAND} ${PROJECT_BINARY_DIR}
    ${CMAKE_INSTALL_BINDIR} ${CMAKE_INSTALL_DATADIR})
add_test(NAME Backtest.VirtualLiquidation COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/check_history_liquidation.py $<TARGET_FILE:defi-risk-engine>)
add_test(NAME Backtest.HistoricalMorphoCommandLine COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/check_historical_cli.py $<TARGET_FILE:defi-risk-engine> ${PROJECT_SOURCE_DIR})
add_test(NAME ProtocolMorpho.TwapFromPublishedSwaps COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/protocol_replay_rates.py
    ${PROJECT_SOURCE_DIR}/bench/risk_model_pt_susde_31jul2025.csv
    ${PROJECT_SOURCE_DIR}/data/protocol_morpho/oracle-v1.jsonl
    ${PROJECT_SOURCE_DIR}/data/protocol_morpho/pendle-23030000-v1.json $<TARGET_FILE:protocol_probe>)
add_test(NAME Backtest.OfflineSocketsDisabled COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/check_offline_cli.py $<TARGET_FILE:defi-risk-engine> ${PROJECT_SOURCE_DIR}/examples)
add_test(NAME Network.SettingsAndRecommendations COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/check_modes_cli.py $<TARGET_FILE:defi-risk-engine> ${PROJECT_SOURCE_DIR}/examples)
add_test(NAME Network.ArchivePublicAccount COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/check_archive_account_cli.py $<TARGET_FILE:defi-risk-engine>)
add_test(NAME Network.ArchiveOjoPTFeed COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/check_hybrid_cli.py $<TARGET_FILE:defi-risk-engine>)
add_test(NAME Network.DiscountedReport COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/check_network_discount.py $<TARGET_FILE:defi-risk-engine>)
add_test(NAME Backtest.DiscountedReport COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/check_discount_report_cli.py $<TARGET_FILE:defi-risk-engine>)
add_test(NAME Network.PaperRecordingRoundTrip COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/check_paper_cli.py $<TARGET_FILE:defi-risk-engine> ${PROJECT_SOURCE_DIR})
add_test(NAME Morpho.NativePaperResumesAfterSigkill COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/check_morpho_native_resume.py $<TARGET_FILE:defi-risk-engine>)
add_test(NAME Morpho.ArchivedTwapPaperOpening COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/check_morpho_twap_paper.py $<TARGET_FILE:defi-risk-engine>)
add_test(NAME Morpho.ArchivedOjoSwapQuotes COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/check_ojo_route.py)
add_test(NAME Aave.ArchivedPaperOpening COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/check_aave_paper_archive.py $<TARGET_FILE:defi-risk-engine>)
add_test(NAME Dataset.HistoricalContentVersions COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/check_historical_versions.py $<TARGET_FILE:defi-risk-engine>)
add_test(NAME Morpho.HistoricalBacktest COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/check_morpho_historical_cli.py $<TARGET_FILE:defi-risk-engine>)
add_test(NAME Aave.HistoricalBacktest COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/check_aave_historical_cli.py $<TARGET_FILE:defi-risk-engine>)
add_test(NAME Aave.FebruaryPaperOpening COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/check_aave_february.py $<TARGET_FILE:defi-risk-engine>)
add_test(NAME Aave.FebruaryLive COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/aave_february_live_test.py $<TARGET_FILE:defi-risk-engine>)
add_test(NAME Aave.ArchivedLiveRecommendation COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/check_aave_live_archive.py $<TARGET_FILE:defi-risk-engine>)
add_test(NAME Aave.DiscountedQuotes COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/check_aave_discount.py $<TARGET_FILE:defi-risk-engine>)
add_test(NAME Aave.ResumesAfterSigkill COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/check_aave_resume.py $<TARGET_FILE:defi-risk-engine>)
add_test(NAME Network.ResumesAfterSigkill COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/check_network_resume.py $<TARGET_FILE:defi-risk-engine> ${PROJECT_SOURCE_DIR})
add_test(NAME Aave.UpgradeHistory COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/aave_upgrade_history_test.py)
add_test(NAME Backtest.ResumesAfterSigkill COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/check_resume_cli.py $<TARGET_FILE:defi-risk-engine> ${PROJECT_SOURCE_DIR}/examples)
add_test(NAME Aave.OracleHistory COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/aave_oracle_history_test.py)
add_test(NAME ProtocolMorpho.EarlyMetaOracle COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/check_early_meta.py $<TARGET_FILE:defi-risk-engine> $<TARGET_FILE:protocol_probe>)
add_test(NAME Protocol.MarketInputs COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/market_input_reference_test.py)
add_test(NAME ConsoleOutput.CommandLineContract COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/console_contract_test.py $<TARGET_FILE:defi-risk-engine> ${PROJECT_SOURCE_DIR}/examples)
add_test(NAME Aave.RecordsNewPaperAndReplaysOffline COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/aave_recording_test.py $<TARGET_FILE:defi-risk-engine>)
add_test(NAME Aave.DownloadedPeriodEvidence COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/aave_downloaded_period_test.py
    ${PROJECT_SOURCE_DIR}/examples/aave-july-2025/market.manifest
    ${PROJECT_SOURCE_DIR}/examples/aave-july-2025/journal.jsonl.gz
    ${PROJECT_SOURCE_DIR}/examples/aave-july-2025/report.txt)
add_test(NAME Aave.Source COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/aave_source_test.py)
add_test(NAME Aave.CommandLine COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/aave_cli_test.py $<TARGET_FILE:defi-risk-engine>)
add_test(NAME Network.CommandLineReplay COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/check_network_cli.py $<TARGET_FILE:defi-risk-engine>)
add_test(NAME Network.StreamRecovery COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/network_stream_test.py)
set_tests_properties(Network.StreamRecovery PROPERTIES WORKING_DIRECTORY ${PROJECT_SOURCE_DIR})
add_executable(protocol_probe protocol_probe.cpp)
target_link_libraries(protocol_probe PRIVATE defi_risk_core)
target_compile_options(protocol_probe PRIVATE ${DRE_WARNINGS})
add_test(NAME Backtest.ExcludesTradesFromOrphanBranch COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/check_rate_branch.py $<TARGET_FILE:protocol_probe> ${PROJECT_SOURCE_DIR}/examples)
add_test(NAME ProtocolMorpho.ArchivePositions COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_CURRENT_SOURCE_DIR}/protocol_history_test.py $<TARGET_FILE:protocol_probe>)

add_test(NAME Backtest.CommandLineAcceptance
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/check_cli.py
            $<TARGET_FILE:defi-risk-engine> ${PROJECT_SOURCE_DIR}/examples)

add_test(NAME Archive.OpeningCostsAt22516665 COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/check_archived_opening.py $<TARGET_FILE:defi-risk-engine>)
add_test(NAME Archive.ExecutionCostsAt22494433 COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/check_archived_execution.py $<TARGET_FILE:defi-risk-engine>)
add_test(NAME ProtocolMorpho.LinearMetaPrice COMMAND ${Python3_EXECUTABLE} -B
    ${PROJECT_SOURCE_DIR}/tools/check_linear_meta.py --data
    ${PROJECT_SOURCE_DIR}/data/protocol_morpho/linear-meta-v1.jsonl --probe $<TARGET_FILE:protocol_probe>)
set(PAPER_V1 ${PROJECT_SOURCE_DIR}/data/protocol_morpho/paper-26578486-v1)
add_test(NAME Network.MainnetPaperArchive COMMAND ${Python3_EXECUTABLE} -B
    ${PROJECT_SOURCE_DIR}/tools/check_mainnet_paper.py ${PAPER_V1}/delivery.jsonl
    --reference ${PAPER_V1}/reference.jsonl --paper ${PAPER_V1}/journal.jsonl.gz --binary $<TARGET_FILE:defi-risk-engine>
    --fixture-binary $<TARGET_FILE:morpho_fixture_cli>)
add_test(NAME Network.DataQualityRecovery COMMAND ${Python3_EXECUTABLE} -B
    ${CMAKE_CURRENT_SOURCE_DIR}/check_data_quality_cli.py $<TARGET_FILE:defi-risk-engine>)
