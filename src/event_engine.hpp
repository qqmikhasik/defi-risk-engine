/// @file
/// @brief Событийный цикл и исполнение (FR-MODE-04, FR-MODE-06…07, FR-DATA-07,
/// FR-DEC-01, FR-DEC-04…05, FR-EXEC-01…03, FR-POS-06, FR-POS-11, FR-OUT-03).

#pragma once

#include "protocol_morpho.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace defi_risk {

/// @brief Ссылка на блок одной выбранной при запуске сети.
struct BlockRef {
    std::uint64_t number{};    ///< Высота.
    std::string hash;          ///< Хеш блока.
    std::string parent_hash;   ///< Хеш родительского блока.
    std::int64_t timestamp{};  ///< Время блока в секундах Unix.

    /// @brief Сравнивает все поля заголовка.
    bool operator==(const BlockRef&) const = default;
};

/// @brief Балансы позиции в минимальных единицах соответствующих токенов.
struct Position {
    UInt256 collateral;  ///< PT в залоге.
    UInt256 debt;        ///< Долг в USDC.
    UInt256 cash;        ///< Свободные USDC.
    bool open{true};     ///< Позиция открыта.
    std::optional<UInt256> borrow_shares{};  ///< Долговые доли виртуальной позиции Morpho.

    /// @brief Сравнивает балансы и признак открытой позиции.
    bool operator==(const Position&) const = default;
};

/// @brief Состав расходов в минимальных единицах USDC.
struct Costs {
    UInt256 protocol_fee;  ///< Протокольная комиссия.
    UInt256 gas;           ///< Фактическая стоимость газа.
    UInt256 slippage;      ///< Потери от проскальзывания, уже учтённые в котировке.

    /// @brief Суммирует расходы по составляющим в минимальных единицах USDC.
    Costs operator+(const Costs& other) const;

    /// @brief Сравнивает расходы по каждой составляющей.
    bool operator==(const Costs&) const = default;
};

/// @brief Назначение входной записи.
enum class EventKind {
    log,          ///< Лог контракта, доступный до окончания блока.
    end_block,    ///< Блок завершён, состав логов проверен.
    interrupted,  ///< Данные потеряли актуальность.
    recovered,    ///< На указанном завершённом блоке актуальность подтверждена.
    reorg,        ///< Источник подтвердил смену ветви.
};

/// @brief Причина приостановки или предупреждения о данных.
enum class DataIssue {
    none,               ///< Входные данные пригодны.
    disconnected,       ///< Потеря связи.
    stale_data,         ///< Устарели собственные данные.
    lagging_node,       ///< Узел отстаёт от сети.
    node_disagreement,  ///< Узлы расходятся в ответах.
    reorganization,     ///< Замена канонической ветви.
    stale_oracle_feed,  ///< Протокол использует устаревшее значение фида.
    missing_data,       ///< Нет обязательного входного значения.
};

/// @brief Запись источника в порядке, предусмотренном для данного прогона.
struct Event {
    EventKind kind{EventKind::end_block};  ///< Вид записи.
    std::uint64_t sequence{};             ///< Уникальный последовательный номер доставки.
    BlockRef block;                       ///< Блок записи или последняя известная вершина.
    std::optional<std::uint64_t> log_index;  ///< Индекс лога, если запись содержит лог.
    DataIssue issue{DataIssue::none};        ///< Причина предупреждения или паузы.
    std::string common_ancestor;            ///< Хеш общего блока для reorg.
    UInt256 accrued_debt;                    ///< Прирост долга на событии.
    UInt256 liquidated_debt;                 ///< Долг, погашенный ликвидатором.
    UInt256 seized_collateral;              ///< Залог, изъятый ликвидатором.
    bool fully_liquidated{false};            ///< При ликвидации протокол закрыл позицию.
    bool matured{false};                     ///< Срок PT наступил.
    std::optional<Position> observed_position;  ///< Фактическая позиция live.
    Costs costs;                                ///< Расходы операции на текущем блоке.
    std::optional<MorphoBorrowIndex> morpho_borrow_index{};  ///< Индекс долга на блоке события.
    std::optional<UInt256> morpho_lltv_wad{}; ///< LLTV виртуальной позиции для проверки ликвидации.
    bool oracle_price_unverified{false};  ///< Заголовок принят, цена исторического блока не подтверждена.
    std::optional<UInt256> observed_oracle_price{}; ///< price() Morpho в масштабе 10^36.
    std::optional<UInt256> observed_log_implied_rate_wad{}; ///< ln implied rate, WAD.
    UInt256 accrued_collateral{};  ///< Прирост залога от индекса депозита Aave на событии.
    std::string log_address{};     ///< Контракт, выпустивший лог.
    std::string log_topic{};       ///< Сигнатура события (topic0), если она есть.
};

/// @brief Направление обмена в выбранном рынке, включая выкуп PT.
enum class ExchangeLeg {
    pt_to_base,    ///< Продажа PT за базовый токен.
    base_to_usdc,  ///< Продажа базового токена за USDC.
    usdc_to_base,  ///< Покупка базового токена за USDC.
    base_to_pt,    ///< Покупка PT за базовый токен.
    redeem_pt,     ///< Выкуп PT, номинал пересчитан в базовый токен.
};

/// @brief Запрос количества выходного токена в минимальных единицах.
struct QuoteRequest {
    BlockRef block;       ///< Блок с зафиксированным состоянием пула или выкупа.
    ExchangeLeg leg;      ///< Пара и направление операции в выбранном рынке.
    UInt256 amount_in;    ///< Полный требуемый объём входного токена.
};

/// @brief Ответ для указанного блока и объёма.
struct QuoteResponse {
    std::optional<UInt256> amount_out;         ///< Результат крупнейшего пула или выкупа.
    std::optional<UInt256> oracle_amount_out;  ///< Оценка выхода по оракулу на том же блоке.
    bool pool_missing{false};                 ///< Пул отсутствует, допустим поиск скидки.
    Costs included_costs{};                   ///< Расходы этой ноги, уже вычтенные из amount_out.
};

/// @brief Последняя пригодная котировка принятой ветви строго до запрошенного блока.
struct HistoricalQuote {
    BlockRef block;             ///< Блок сравнения.
    UInt256 pool_amount_out;    ///< Выход по крупнейшему пулу.
    UInt256 oracle_amount_out;  ///< Выход по оракулу для того же объёма.
};

/// @brief Источник событий и данных для обоих обменов FR-EXEC-03.
class EventSource {
public:
    /// @brief Освобождает ресурсы конкретного источника.
    virtual ~EventSource() = default;

    /// @brief Следующее входное событие, либо конец потока.
    virtual std::optional<Event> next() = 0;

    /// @brief Котировка или выкуп для запрошенных блока, направления и объёма.
    virtual QuoteResponse quote(const QuoteRequest& request) = 0;
    /// Источник возвращает точные выручки обеих ног в одном пакете, включая издержки обмена в цене.
    virtual bool supports_sale_batch() const { return false; }
    /// Котировки в порядке входных объёмов PT на одном каноническом блоке.
    virtual std::vector<std::optional<UInt256>> sale_proceeds_batch(
        const BlockRef&, const std::vector<UInt256>&) { return {}; }

    /// @brief Последняя котировка принятой ветви для запрошенного направления и объёма.
    virtual std::optional<HistoricalQuote> previous_quote(const QuoteRequest& request) = 0;
};

/// @brief Исходные величины скидки, использованной вместо отсутствующего пула.
struct QuoteFallback {
    ExchangeLeg leg;         ///< Пара, для которой отсутствовал пул.
    UInt256 amount_in;       ///< Объём входного токена.
    HistoricalQuote prior;   ///< Блок сравнения и оба исторических количества.
    UInt256 oracle_now;      ///< Текущий выход по оракулу.
    UInt256 amount_out;      ///< Окончательное количество с учётом скидки.
};

/// @brief Результат двух последовательных обменов.
struct ExitQuote {
    UInt256 base_amount;                   ///< Базовый токен после продажи или выкупа PT.
    UInt256 usdc_amount;                   ///< USDC после второго обмена.
    std::vector<QuoteFallback> fallbacks;  ///< Применённые допущения о скидке.
    std::optional<UInt256> pt_amount{};  ///< Выход в PT для покупки, usdc_amount содержит вход в USDC.
    Costs included_costs{};              ///< Расходы обеих ног, уже учтённые в объёме выхода.
};

/// @brief Чистый остаток в минимальных единицах USDC. Дефицит имеет отрицательный знак.
class NetUsdc {
public:
    /// @brief Вычитает весь долг и расходы из доступных средств.
    NetUsdc(const UInt256& assets, const UInt256& due);
    /// @brief Сравнивает остатки с учётом знака.
    std::strong_ordering operator<=>(const NetUsdc& other) const;
    /// @brief Возвращает точное десятичное представление для журнала.
    std::string str() const;
private:
    bool deficit_;
    UInt256 magnitude_;
};

/// @brief Данные для проверки условий решения.
struct RiskAssessment {
    double ltv{};                       ///< Фактический LTV по оракулу.
    double lower{};                     ///< Нижняя граница коридора.
    double upper{};                     ///< Верхняя граница коридора.
    double target{};                    ///< Целевой LTV из настроек.
    double liquidation_probability{};  ///< Оценка вероятности ликвидации.
    std::optional<NetUsdc> hold_usdc;   ///< Оценка остатка в USDC в погашение.
    std::optional<UInt256> reduce_debt;        ///< Объём погашаемого долга.
    std::optional<UInt256> reduce_collateral;  ///< Объём реализуемого PT.
    std::optional<UInt256> increase_debt;       ///< Объём дополнительного займа.
    std::optional<double> health_factor{};  ///< Допустимый долг, делённый на текущий.
    std::optional<double> price_drop_to_liquidation{};  ///< Относительное снижение стоимости залога до порога.
    std::optional<double> debt_growth_to_liquidation{};  ///< Относительное увеличение долга до порога.
    std::optional<double> reserve_ltv{};  ///< LTV по резервному оракулу во время расхождения.
    std::optional<std::int64_t> switch_seconds_left{};  ///< Оставшееся время таймера.
    bool probability_available{true};  ///< Количественная вероятностная модель применима.
    std::optional<unsigned> increase_limit_bps{};  ///< Предел LTV, при превышении которого заём недоступен.
    bool reduction_infeasible{};  ///< Котировки исключают любой объём продажи, достигающий цели.
};

/// @brief Расчёт риска для актуальной позиции и данных, доступных на данном событии.
using RiskEvaluator =
    std::function<std::optional<RiskAssessment>(const Position&, const Event&,
                                                const std::optional<ExitQuote>&)>;

/// @brief Возможные решения по открытой позиции.
enum class Action {
    hold,             ///< Держать.
    reduce_leverage,  ///< Сократить плечо.
    increase_leverage,  ///< Нарастить плечо.
    close,              ///< Закрыть досрочно.
};

/// @brief Проверяемое объяснение выбранного решения.
struct Decision {
    Action action{Action::hold};        ///< Выбранное действие.
    std::string reason;                 ///< Условие FR-DEC-01 или основания удержания.
    RiskAssessment risk;                ///< Значения проверенных показателей.
    double effective_target{};         ///< Меньшее из целевого LTV и верхней границы.
    std::optional<NetUsdc> exit_usdc;   ///< Остаток при досрочном выходе.
    UInt256 debt_amount;                ///< Объём изменения долга в USDC.
    UInt256 collateral_amount;          ///< Объём реализации залога в PT.
    Costs costs;                        ///< Расходы, известные на блоке решения.
};

/// @brief Числа последнего решения и блок, на котором их можно было вычислить.
struct DecisionBasis {
    BlockRef block;                       ///< Достоверный источник оценки.
    std::optional<std::uint64_t> log_index; ///< Индекс, если решение принято на логе.
    Action action;                        ///< Действие, для которого оценены расходы.
    double ltv;                           ///< LTV позиции на момент решения.
    double lower;                         ///< Нижняя граница LTV для увеличения долга.
    double upper;                         ///< Верхняя граница LTV для сокращения долга.
    std::optional<double> probability;    ///< Вероятность, если применима модель.
    Costs costs;                          ///< Расходы выбранного действия на этом блоке.

    /// @brief Сохраняет оценку без исходных данных последующих блоков.
    DecisionBasis(const Event& event, const Decision& decision);
};

/// @brief Неизменяемое намерение на следующий блок.
struct Order {
    std::uint64_t origin_sequence{};    ///< Номер записи с исходным решением.
    BlockRef decision_block;            ///< Блок N.
    Action action;                      ///< Действие из исходного решения.
    UInt256 debt_amount;                ///< Исходный объём долга, если применим.
    UInt256 collateral_amount;          ///< Исходный объём PT, если применим.
};

/// @brief Итог перехода позиции или приказа.
enum class OperationKind {
    executed,         ///< Приказ исполнен.
    cancelled,        ///< Приказ отменён.
    unfilled,         ///< Набор завершён на блоке решения.
    liquidation,      ///< Позиция ликвидирована полностью или частично.
    redemption,       ///< Позиция закрыта выкупом PT.
    orphaned_order,   ///< Приказ сформирован на отброшенной ветви.
};

/// @brief Исход, пригодный для отражения в журнале и агрегации.
struct Operation {
    OperationKind kind;              ///< Вид операции или исхода.
    std::optional<Order> order;      ///< Исходный приказ, если операция его исполняет.
    Position before;                 ///< Балансы до операции.
    Position after;                  ///< Балансы после операции.
    Costs costs;                     ///< Расходы данной операции.
    std::optional<ExitQuote> quote;   ///< Котировки, использованные в операции.
    std::string reason;               ///< Причина отмены или описание операции.
};

/// @brief Способ передачи решения к исполнению.
struct ExecutionDecision {
    std::optional<Order> order;   ///< Приказ для имитатора.
    std::string recommendation;   ///< Текст для live.
};

/// @brief Общая граница имитации и рекомендаций.
class Execution {
public:
    /// @brief Освобождает ресурсы конкретного исполнителя.
    virtual ~Execution() = default;

    /// @brief Режим модели может использовать наблюдавшуюся скидку к оракулу.
    virtual bool allows_quote_fallback() const = 0;

    /// @brief Принимает решение и при необходимости формирует приказ или рекомендацию.
    virtual ExecutionDecision on_decision(const Event& event, const Decision& decision) const = 0;

    /// @brief Проверяет и моделирует исход приказа на блоке исполнения.
    virtual Operation execute(EventSource& source, const Event& event, const Position& position,
                              const Order& order) const = 0;

    /// @brief Моделирует закрытие выкупом PT, если исполнитель ведёт виртуальную позицию.
    virtual std::optional<Operation> redeem(EventSource& source, const Event& event,
                                            const Position& position) const = 0;
};

/// @brief Исполняет виртуальные приказы и моделирует погашение PT.
class SimulatedExecution final : public Execution {
public:
    /// @brief Разрешает скидку к оракулу по FR-EXEC-03.
    bool allows_quote_fallback() const override;
    /// @brief Формирует приказ по последнему решению завершённого блока.
    ExecutionDecision on_decision(const Event& event, const Decision& decision) const override;
    /// @brief Проверяет объём и учитывает необходимые обмены и расходы.
    Operation execute(EventSource& source, const Event& event, const Position& position,
                      const Order& order) const override;
    /// @brief Закрывает позицию номинальным выкупом PT и обменом в USDC.
    std::optional<Operation> redeem(EventSource& source, const Event& event,
                                    const Position& position) const override;
};

/// @brief Формирует рекомендации для фактической позиции пользователя.
class RecommendationExecution final : public Execution {
public:
    /// @brief Названия площадки и токена для вывода рекомендаций.
    explicit RecommendationExecution(std::string venue, std::string token = "USDC");
    /// @brief Использует только подтверждённые котировки пулов.
    bool allows_quote_fallback() const override;
    /// @brief Выводит рекомендацию с действием и объёмом при изменении позиции.
    ExecutionDecision on_decision(const Event& event, const Decision& decision) const override;
    /// @brief Сообщает об ошибке при попытке исполнить приказ в режиме рекомендаций.
    Operation execute(EventSource& source, const Event& event, const Position& position,
                      const Order& order) const override;
    /// @brief Погашение фактической позиции отслеживается по источнику.
    std::optional<Operation> redeem(EventSource& source, const Event& event,
                                    const Position& position) const override;

private:
    std::string venue_;
    std::string token_;
};

/// @brief Статус обработки записи источника.
enum class EventStatus {
    applied,          ///< Событие обработано.
    duplicate,        ///< Блок или лог уже обработан.
    paused,           ///< Решение приостановлено из-за качества данных.
    deferred,         ///< Для решения ожидается конец блока.
    rolled_back,      ///< Отменена отброшенная ветвь.
    reduction_infeasible,  ///< Полные данные доказывают, что выручки недостаточно для снижения LTV к цели.
    stream_ended,     ///< Вход закончился с ожидающим приказом.
};

/// @brief Рыночные показатели, доступные отдельно от решения по позиции.
struct ObservedRisk {
    double ltv{};                                   ///< Долг относительно стоимости залога по оракулу.
    double health_factor{};                         ///< Допустимый долг относительно фактического.
    std::optional<double> upper_ltv{};                ///< Верхняя граница по подтверждённому прогнозу.
    std::optional<double> liquidation_probability{};  ///< Вероятность по тому же прогнозу.
    std::string warning;                             ///< Ограничения статистической калибровки.
    std::string oracle_component{};                  ///< Действующая составляющая Ojo PT Feed.
};

/// @brief Единая запись для журнала, консоли и отчёта.
struct EventResult {
    Event event;                             ///< Входное событие.
    EventStatus status{EventStatus::applied};  ///< Статус обработки.
    Position position;                       ///< Итоговые балансы.
    Costs cumulative_costs;                  ///< Расходы принятой ветви.
    std::optional<ObservedRisk> observed_risk{};  ///< Риск по доступным входам, даже когда решение отложено.
    std::optional<DecisionBasis> last_decision_basis{}; ///< Последняя достоверная оценка на принятой ветви.
    std::optional<Decision> decision;        ///< Решение, если принято.
    std::optional<Order> created_order;      ///< Новый приказ, если сформирован.
    std::optional<Order> pending_order;      ///< Приказ, ожидающий следующего блока.
    std::vector<Operation> operations;        ///< Итоги приказов и учтённые операции.
    std::vector<std::uint64_t> invalidated;   ///< Номера записей отброшенной ветви.
    std::optional<ExitQuote> exit_quote;      ///< Котировка двух обменов на блоке решения.
    std::optional<ExchangeLeg> unavailable_leg;  ///< Направление неподтверждённого обмена.
    std::string recommendation;                 ///< Рекомендация live.
    std::string reason;                         ///< Основание паузы или предупреждения.
};

/// @brief Получатель единой записи результата.
using ResultSink = std::function<void(const EventResult&)>;

/// @brief Проверка сигнала остановки до чтения очередной записи.
using StopRequested = std::function<bool()>;

/// @brief Владелец состояния позиции, ожидающего приказа и канонической истории.
class EventEngine {
public:
    /// @brief Создаёт цикл на заданном исходном состоянии и, если известен, блоке снимка.
    /// В финализированной истории хранит последнюю контрольную точку и отвергает реорганизации.
    EventEngine(EventSource& source, Execution& execution, RiskEvaluator evaluate,
                Position initial, std::optional<BlockRef> initial_block = std::nullopt,
                bool finalized_history = false);

    /// @brief Обрабатывает одну запись и возвращает её результат.
    EventResult process(const Event& event);

    /// @brief Обрабатывает поток до конца или до запроса остановки.
    void run(const ResultSink& sink, const StopRequested& stop_requested = {});

    /// @brief Фиксирует ожидающий приказ при естественном окончании набора.
    std::optional<EventResult> finish();

    /// @brief Последнее состояние принятой ветви.
    const Position& position() const;

private:
    struct State {
        Position position;
        Costs costs;
        std::optional<Order> pending;
        DataIssue issue{DataIssue::none};
        bool maturing{false};
        std::optional<DecisionBasis> last_basis{};
    };

    struct BlockProgress {
        BlockRef block;
        std::set<std::uint64_t> log_indices;
        std::vector<std::uint64_t> sequences;
    };

    struct Checkpoint {
        BlockProgress progress;
        State state;
        std::optional<Order> created;
    };

    void apply_market(const Event& event, State& state, EventResult& result) const;
    void settle(const Event& event, State& state, EventResult& result) const;
    void decide(const Event& event, State& state, EventResult& result) const;
    void roll_back(const Event& event, EventResult& result);
    void populate(const State& state, EventResult& result) const;

    EventSource& source_;
    Execution& execution_;
    RiskEvaluator evaluate_;
    State state_;
    std::optional<BlockProgress> active_;
    std::vector<Checkpoint> checkpoints_;
    bool finalized_history_;  ///< Источник уже проверил финальность и последовательность блоков.
    bool continuity_known_{true};
    bool finished_{false};
};

}  // namespace defi_risk
