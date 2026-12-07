/// @file
/// @brief FR-MODE-01/05/06, FR-POS-01, FR-RISK-15, FR-OUT-02…04. Общий запуск backtest.
#include "run_backtest.hpp"
#include "market_history.hpp"
#include "run_journal.hpp"
#include <cerrno>
#include <csignal>
#include <iostream>
#include <stdexcept>
#include <unistd.h>

namespace defi_risk {
namespace {
volatile std::sig_atomic_t stopping{};
void request_stop(int) { stopping = 1; }
bool allow_step() {
    char input{};
    while (!stop_requested()) {
        auto count = ::read(STDIN_FILENO,&input,1);
        if (count == 1 && input == '\n') return true;
        if (count == 0) return false;
        if (count < 0 && errno != EINTR) throw std::runtime_error("Ошибка пошагового ввода");
    }
    return false;
}
}
void install_stop_signals() {
    stopping = 0;
    struct sigaction action{};
    action.sa_handler = request_stop;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT,&action,nullptr) || sigaction(SIGTERM,&action,nullptr))
        throw std::runtime_error("Не удалось установить обработчик сигнала");
}
bool stop_requested() { return stopping != 0; }

int run_backtest(const RunSettings& settings, bool step) {
    Dataset data(settings.dataset, settings.journal);
    MarketHistory source(data,settings);
    const auto start=source.start();
    auto observation=source.observation(start);
    if (!observation) throw std::invalid_argument("Неполные данные или расхождение цены оракула на стартовом блоке "
                                                  + std::to_string(start.number));
    Costs opening_costs;
    auto p=open_position(source,start,*observation,settings,&opening_costs);
    if (const auto index = source.borrow_index(start)) {
        p.borrow_shares = morpho_borrow_shares_up(p.debt, index->total_assets, index->total_shares);
        p.debt = morpho_debt_assets(*index, *p.borrow_shares);
    }
    const auto available = source.available_borrow(start);
    if (available && p.debt > *available)
        throw std::invalid_argument("Запрошенный долг превышает доступную ликвидность рынка Morpho на блоке " +
                                    std::to_string(start.number));
    JournalContext context;
    context.network=data.meta("network"); context.dataset_version=data.version;
    context.provenance=data.meta("provenance");
    context.initial_morpho_liquidity = available;
    context.morpho_opening_gas_sample = data.query(
        "SELECT 1 FROM metadata WHERE key='opening_gas_sample' AND value='morpho-gas-22516665-v1'").size() == 1;
    if (source.uses_twap()) context.calibration_days=std::stoll(data.meta("calibration_days"));
    context.dataset_sha256=data.digest; context.start_block=start;
    context.opening_costs=opening_costs; context.initial_position=p;
    context.initial_oracle_value_of_collateral=collateral_value(p.collateral,observation->oracle);
    RunJournal journal(settings,context,true);
    ConsoleOutput console(std::cout,settings);
    console.legend();
    if (context.provenance == "historical_simulated_execution")
        std::cout << "Блоки Ethereum. Открытие, расходы и недостающие котировки синтетические.\n";
    console.morpho_risk_factor(source.uses_twap());
    if (!source.uses_twap()) {
        console.depeg_table(std::stod(observation->lltv_wad.str()) / 1e18,
                            observation->stress_rate, observation->switch_seconds);
    }
    SimulatedExecution execution;
    EventEngine engine(source,execution,[&](const Position& pos,const Event& event,const std::optional<ExitQuote>& q){
        return linear_risk(source,settings,pos,event,q);
    },p);
    bool input_ended = false;
    auto sink=[&](const EventResult& row){
        std::optional<UInt256> value;
        if (row.event.kind!=EventKind::log)
            if (auto o=source.observation(row.event.block))
                value=collateral_value(row.position.collateral,o->oracle);
        const bool restored = journal.restoring();
        journal.append(row,value);
        if (restored) {
            if (step && !journal.restoring()) {
                std::cout << "Состояние восстановлено после события " << row.event.sequence << '\n' << std::flush;
                input_ended = !allow_step();
            }
            return;
        }
        console.append(row);
        if (step) {
            std::cout << "Событие " << row.event.sequence << " записано\n" << std::flush;
            input_ended = !allow_step();
        }
    };
    if (step) std::cout << "Enter: обработать одно событие\n" << std::flush;
    if (step && !journal.restoring()) input_ended = !allow_step();
    engine.run(sink,[&]{ return stop_requested() || input_ended; });
    auto report=journal.finish();
    console.finish(report,engine.position());
    write_report(std::cout,report);
    return 0;
}
}
