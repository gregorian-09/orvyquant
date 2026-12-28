#include "orvyquant/domain/headers/accounting/flat_per_order_fee_model.hpp"
#include "orvyquant/domain/headers/execution/fresh_standing_quote.hpp"
#include "orvyquant/domain/headers/results/results.hpp"
#include "orvyquant/domain/tests/test_support.hpp"
#include "orvyquant/engine/headers/engine.hpp"
#include "orvyquant/engine/headers/lifecycle_models/built_in_instrument_lifecycle_model.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <iostream>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string_view>
#include <string>
#include <utility>
#include <vector>

namespace {

    using namespace orvyquant;
    using namespace std::chrono_literals;
    using test_support::must_have_value;

    constexpr auto run_start = MarketTimestamp{10s};
    constexpr auto quote_at = run_start + 1ns;
    constexpr auto transfer_at = run_start + 3ns;
    constexpr auto run_end = run_start + 10ns;
    constexpr InstrumentId instrument{42};
    constexpr CurrencyId usd{1};
    constexpr CurrencyId jpy{2};
    constexpr FeeCategoryId commission{1};
    constexpr auto one_share = must_have_value(Quantity::from_scaled_units(1));
    constexpr auto request =
            must_have_value(OrderRequest::market(instrument, OrderSide::Buy, one_share));
    constexpr auto opening_usd = must_have_value(Money::from_scaled_units(usd, 10'000, 2));
    constexpr auto opening_jpy = must_have_value(Money::from_scaled_units(jpy, 0, 2));
    constexpr auto unit_price = must_have_value(Price::from_scaled_units(1'000));
    constexpr OrderSubmissionId submission{.sequence = 1, .submitter = OrderSubmitterId{1}};

    constexpr ReplayEvent quote_event() {
        const auto book = TopOfBook{
                .bid = QuoteSide{.price = must_have_value(Price::from_scaled_units(999)),
                                 .displayed_size = std::nullopt},
                .ask = QuoteSide{.price = unit_price, .displayed_size = std::nullopt},
        };
        return must_have_value(ReplayEvent::from_payload(
                ReplayPayload{QuoteEvent{.top_of_book = book,
                                         .timestamp = quote_at,
                                         .instrument_id = instrument}},
                quote_at));
    }

    constexpr ReplayEvent cash_transfer_at(const MarketTimestamp effective_at,
                                           const CurrencyId currency,
                                           const std::int64_t units) {
        return must_have_value(ReplayEvent::from_payload(
                ReplayPayload{CashPosting{
                        .amount = must_have_value(Money::from_scaled_units(currency, units, 2)),
                        .source = CashTransferId{77},
                        .posting_time = effective_at}},
                effective_at));
    }

    constexpr ReplayEvent cash_transfer(const CurrencyId currency, const std::int64_t units) {
        return cash_transfer_at(transfer_at, currency, units);
    }

    ReplayEvent split_event(InstrumentLifecycleEventStore &event_store) {
        InstrumentLifecycleEvent split{
                .envelope = LifecycleEventEnvelope{
                        .key = LifecycleEventKey{.source_namespace = "capture-test",
                                                 .source = "split",
                                                 .event_id = "split-2-for-1",
                                                 .revision = 1},
                        .terms_instrument_id = instrument,
                        .action = LifecycleRevisionAction::Original,
                        .affected_instruments = {instrument},
                        .known_at = run_start + 6ns,
                        .effective_at = run_start + 6ns,
                        .supersedes = std::nullopt},
                .payload = StockSplitEvent{.new_units_numerator = 2,
                                           .old_units_denominator = 1,
                                           .cash_in_lieu_price_per_whole_unit = std::nullopt,
                                           .cash_in_lieu_rounding = RoundingMode::HalfEven}};
        const auto receipt = must_have_value(event_store.insert(std::move(split)));
        const auto effective = must_have_value(event_store.effective(receipt.handle));
        return must_have_value(ReplayEvent::from_payload(
                ReplayPayload{effective}, effective.available_at));
    }

    struct EquityProvider {
        const PortfolioLedger *ledger{};

        [[nodiscard]] EquityObservation observe(const MarketTimestamp effective_at) const {
            EquityObservation observation{.effective_at = effective_at,
                                          .status = EquityObservationStatus::Incomplete,
                                          .reporting_equity = std::nullopt,
                                          .components = {}};
            static_cast<void>(ledger->visit_cash_balances(
                    [&](const CurrencyId &currency, const Money amount) {
                        const bool convertible = currency == usd;
                        observation.components.push_back(EquityObservationComponent{
                                .kind = EquityComponentKind::Cash,
                                .instrument_id = std::nullopt,
                                .source_currency = currency,
                                .source_value = amount,
                                .reporting_value = convertible ? std::optional{amount}
                                                               : std::nullopt,
                                .mark = std::nullopt,
                                .conversion = std::nullopt,
                                .diagnostic = convertible ? std::string{}
                                                          : std::string{"FX conversion unavailable"}});
                    }));
            static_cast<void>(ledger->visit_positions(
                    [&](const InstrumentId &id, const Position &) {
                        observation.components.push_back(EquityObservationComponent{
                                .kind = EquityComponentKind::Position,
                                .instrument_id = id,
                                .source_currency = usd,
                                .source_value = std::nullopt,
                                .reporting_value = std::nullopt,
                                .mark = std::nullopt,
                                .conversion = std::nullopt,
                                .diagnostic = "position mark unavailable"});
                    }));
            return observation;
        }
    };

    struct CaptureStrategy {
        bool throw_on_transfer{};
        bool submitted{};
        std::size_t transfer_callbacks{};

        void operator()(const ReplayEvent &event, const ExecutionReplayContext &context) {
            if (std::holds_alternative<QuoteEvent>(event.payload())) {
                const auto accepted = context.submit(submission, request);
                submitted = accepted && accepted.value().order_id.has_value();
            }
            if (std::holds_alternative<CashPosting>(event.payload())) {
                ++transfer_callbacks;
                if (throw_on_transfer) {
                    throw std::runtime_error("strategy callback failure");
                }
            }
        }

        static void on_finish([[maybe_unused]] const StrategyLifecycleContext &context) {
            throw std::runtime_error("finish hook failure");
        }
    };

    struct RecordingSink {
        std::size_t *observations{};
        std::size_t *orders{};

        [[nodiscard]] Result<void, RunResultSinkFailure> write(
                const RunResult<> &result) const {
            *observations = result.observations.size();
            *orders = result.committed_facts.orders.size();
            return Result<void, RunResultSinkFailure>::failure(
                    RunResultSinkFailure::Rejected);
        }
    };

    struct ThrowingSink {
        [[nodiscard]] static Result<void, RunResultSinkFailure> write(
                [[maybe_unused]] const RunResult<> &result) {
            throw std::runtime_error("sink failure");
        }
    };

    bool initialize_ledger(PortfolioLedger &ledger) {
        return ledger.open_cash_balance(opening_usd) && ledger.open_cash_balance(opening_jpy);
    }

    bool initialize_terms(InstrumentTermsCatalog &terms) {
        CommonInstrumentTerms common{
                .instrument_id = instrument,
                .asset_class = AssetClass::Stock,
                .pricing_currency_id = usd,
                .price_scale = must_have_value(PriceScale::from_decimal_places(2)),
                .quantity_unit_id = QuantityUnitId{1},
                .quantity_decimal_places = 0,
                .calendars = {},
                .trading_rules = {},
        };
        return terms.insert(InstrumentTermsRevision{
                                    .terms = std::move(common),
                                    .family_terms = StockInstrumentTerms{
                                            .shares = must_have_value(
                                                    StockTerms::from_share_decimal_places(usd, 0)),
                                            .listing_id = ListingId{1},
                                            .venue_id = VenueId{1}},
                                    .version = 1,
                                    .known_at = run_start,
                                    .effective_at = run_start,
                                    .effective_until = std::nullopt})
                .has_value();
    }

    RunMetadata metadata_for(const IntervalObservationSchedule &schedule) {
        return RunMetadata{
                .schema_version = 1,
                .run_id = "accounting-result-capture",
                .engine_version = "test",
                .simulation_start = run_start,
                .simulation_end = run_end,
                .reporting_currency = usd,
                .strategy = {.name = "capture-test", .version = "1", .configuration = ""},
                .observation_schedule = schedule.descriptor(),
                .policies = {},
                .inputs = {},
        };
    }

    /** Captures cash, positions, fills, fees, multi-currency transfers, and hook outcomes. */
    bool captures_account_history_and_keeps_sink_failure_separate() {
        PortfolioLedger ledger;
        if (!initialize_ledger(ledger)) {
            return false;
        }
        OrderSubmissions orders;
        InstrumentTermsCatalog terms;
        if (!initialize_terms(terms)) {
            return false;
        }
        InstrumentLifecycleEventStore event_store;
        BuiltInInstrumentLifecycleModel lifecycle_model;
        const auto execution = must_have_value(FreshStandingQuotePolicy::create(
                0ns, UnknownQuoteSizeRule::AssumeFullRemainder));
        auto policy = execution;
        const auto schedule = must_have_value(
                IntervalObservationSchedule::from_interval(5ns, run_start));
        const auto fee = must_have_value(Money::from_scaled_units(usd, 100, 2));
        FlatPerOrderFeeModel fee_model{fee, commission};
        const auto cash_model = [](const Fill &fill, const WorkingOrder &,
                                   const WorkingOrder &) {
            return CashPosting{
                    .amount = must_have_value(Money::from_scaled_units(usd, -1'000, 2)),
                    .source = fill.execution_id(),
                    .posting_time = fill.executed_at()};
        };
        const std::array feed{quote_event(), cash_transfer(usd, 500), cash_transfer(jpy, 700),
                              split_event(event_store)};
        CaptureStrategy strategy;
        std::size_t sink_observations = 0;
        std::size_t sink_orders = 0;
        const auto observer = [](const InstrumentLifecycleEvent &) {};
        auto captured = replay_with_accounting_and_instrument_lifecycle_capture(
                feed, policy, cash_model, fee_model, lifecycle_model, event_store, terms, ledger,
                orders, observer, strategy, metadata_for(schedule), schedule,
                EquityProvider{.ledger = &ledger}, 0, {}, {}, {}, {}, {}, {}, {},
                RecordingSink{.observations = &sink_observations, .orders = &sink_orders});
        if (!captured) {
            return false;
        }
        const auto &result = captured.value().result;
        const auto final_usd = result.final_account
                                       ? std::ranges::find(result.final_account->cash, usd,
                                                           &RunCashBalance::currency_id)
                                       : std::vector<RunCashBalance>::const_iterator{};
        const auto final_jpy = result.final_account
                                       ? std::ranges::find(result.final_account->cash, jpy,
                                                           &RunCashBalance::currency_id)
                                       : std::vector<RunCashBalance>::const_iterator{};
        const auto final_position = result.final_account
                                            ? std::ranges::find(result.final_account->positions,
                                                                instrument,
                                                                &RunPositionBalance::instrument_id)
                                            : std::vector<RunPositionBalance>::const_iterator{};
        const std::array checks{
                std::pair{"completed status", result.completion == SimulationCompletion::Completed},
                std::pair{"completion invariant", result.has_consistent_completion()},
                std::pair{"finish hook issue", result.finish_hook == FinishHookOutcome::Failed &&
                                                       result.finish_hook_issue == FinishHookIssue::StandardException},
                std::pair{"account capture status", result.accounting_capture == RunAccountingCaptureStatus::Complete},
                std::pair{"initial and final account", result.initial_account.has_value() &&
                                                               result.final_account.has_value()},
                std::pair{"strategy submitted", strategy.submitted},
                std::pair{"observation count", result.observations.size() == 3},
                std::pair{"opening checkpoint", result.observations.at(0).effective_at == run_start},
                std::pair{"interval checkpoint", result.observations.at(1).effective_at == run_start + 5ns},
                std::pair{"missing conversion retained", result.observations.at(1).status == EquityObservationStatus::Incomplete &&
                                                                 !result.observations.at(1).reporting_equity},
                std::pair{"order fact", result.committed_facts.orders.size() == 1},
                std::pair{"order unit scales", result.committed_facts.orders.size() == 1 &&
                                                       result.committed_facts.orders.at(0).price_scale ==
                                                               PriceScale::from_decimal_places(2) &&
                                                       result.committed_facts.orders.at(0).quantity_decimal_places == 0},
                std::pair{"execution fact", result.committed_facts.executions.size() == 1},
                std::pair{"execution unit scales", result.committed_facts.executions.size() == 1 &&
                                                           result.committed_facts.executions.at(0).price_scale ==
                                                                   PriceScale::from_decimal_places(2) &&
                                                           result.committed_facts.executions.at(0).quantity_decimal_places == 0},
                std::pair{"fee fact", result.committed_facts.executions.size() == 1 &&
                                              result.committed_facts.executions.at(0).fees.size() == 1},
                std::pair{"lifecycle fact", result.committed_facts.lifecycle_events.size() == 1 &&
                                                    result.committed_facts.lifecycle_events.at(0).plan.positions.size() == 1},
                std::pair{"position transition ordering", result.committed_facts.position_transitions.size() == 2 &&
                                                                  result.committed_facts.executions.at(0).accounting_sequence == 1 &&
                                                                  result.committed_facts.lifecycle_events.at(0).accounting_sequence == 2 &&
                                                                  result.committed_facts.position_transitions.at(0).accounting_sequence == 1 &&
                                                                  result.committed_facts.position_transitions.at(1).accounting_sequence == 2},
                std::pair{"position transition snapshots", result.committed_facts.position_transitions.size() == 2 &&
                                                                   result.committed_facts.position_transitions.at(0).before.side() == PositionSide::Flat &&
                                                                   result.committed_facts.position_transitions.at(0).after.quantity().scaled_units() == 1 &&
                                                                   result.committed_facts.position_transitions.at(1).before.quantity().scaled_units() == 1 &&
                                                                   result.committed_facts.position_transitions.at(1).after.quantity().scaled_units() == 2 &&
                                                                   result.committed_facts.position_transitions.at(0).quantity_decimal_places == 0 &&
                                                                   result.committed_facts.position_transitions.at(0).is_consistent() &&
                                                                   result.committed_facts.position_transitions.at(1).is_consistent()},
                std::pair{"cash transfer facts", result.committed_facts.cash_transfers.size() == 2},
                std::pair{"shared transfer identity", result.committed_facts.cash_transfers.size() == 2 &&
                                                              std::get<CashTransferId>(result.committed_facts.cash_transfers.at(0).source) ==
                                                                      std::get<CashTransferId>(result.committed_facts.cash_transfers.at(1).source)},
                std::pair{"final USD", result.final_account && final_usd != result.final_account->cash.end() &&
                                               final_usd->amount.scaled_units() == 9'400},
                std::pair{"final JPY", result.final_account && final_jpy != result.final_account->cash.end() &&
                                               final_jpy->amount.scaled_units() == 700},
                std::pair{"final position", result.final_account &&
                                                    final_position != result.final_account->positions.end() &&
                                                    final_position->position.quantity().scaled_units() == 2 &&
                                                    final_position->quantity_decimal_places == 0},
                std::pair{"sink saw result", sink_observations == result.observations.size() && sink_orders == 1},
                std::pair{"capture complete", result.capture_status == RunCaptureStatus::Complete},
                std::pair{"sink rejection retained", result.sink_delivery == RunSinkDeliveryStatus::Failed &&
                                                             result.sink_issue == RunSinkIssue::Rejected},
        };
        bool valid = true;
        for (const auto &[name, passed] : checks) {
            if (!passed) {
                std::cerr << "failed check: " << name << '\n';
                valid = false;
            }
        }
        return valid;
    }

    /** A callback failure returns an aborted result with the committed account prefix. */
    bool preserves_committed_prefix_when_strategy_callback_throws() {
        PortfolioLedger ledger;
        if (!initialize_ledger(ledger)) {
            return false;
        }
        OrderSubmissions orders;
        InstrumentTermsCatalog terms;
        if (!initialize_terms(terms)) {
            return false;
        }
        InstrumentLifecycleEventStore event_store;
        BuiltInInstrumentLifecycleModel lifecycle_model;
        auto policy = must_have_value(FreshStandingQuotePolicy::create(
                0ns, UnknownQuoteSizeRule::AssumeFullRemainder));
        const auto schedule = must_have_value(
                IntervalObservationSchedule::from_interval(5ns, run_start));
        FlatPerOrderFeeModel fee_model{must_have_value(Money::from_scaled_units(usd, 100, 2)),
                                       commission};
        const auto cash_model = [](const Fill &, const WorkingOrder &,
                                   const WorkingOrder &) {
            return CashPosting{
                    .amount = must_have_value(Money::from_scaled_units(usd, -1'000, 2)),
                    .source = ExecutionId{1},
                    .posting_time = quote_at};
        };
        const std::array feed{quote_event(), cash_transfer(usd, 500), cash_transfer(jpy, 700),
                              split_event(event_store)};
        CaptureStrategy strategy{.throw_on_transfer = true};
        const auto observer = [](const InstrumentLifecycleEvent &) {};
        const auto captured = replay_with_accounting_and_instrument_lifecycle_capture(
                feed, policy, cash_model, fee_model, lifecycle_model, event_store, terms, ledger,
                orders, observer, strategy, metadata_for(schedule), schedule,
                EquityProvider{.ledger = &ledger});
        if (!captured) {
            return false;
        }
        const auto &result = captured.value().result;
        const bool valid = result.completion == SimulationCompletion::Aborted &&
                           result.has_consistent_completion() && result.failure &&
                           result.failure->callback == "strategy event callback" &&
                           result.failure->effective_at == transfer_at &&
                           result.finish_hook == FinishHookOutcome::NotRun && result.final_account &&
                           result.final_account->cash.size() == 2 &&
                           result.final_account->positions.size() == 1 &&
                           result.final_account->positions.at(0).position.quantity().scaled_units() == 1 &&
                           result.observations.size() == 1 &&
                           result.committed_facts.orders.size() == 1 &&
                           result.committed_facts.lifecycle_events.empty() &&
                           result.committed_facts.cash_transfers.size() == 1 &&
                           result.capture_status == RunCaptureStatus::Complete;
        if (!valid) {
            std::cerr << "aborted-prefix result did not match expected state\n";
        }
        return valid;
    }

    /** A sink exception is diagnostic-only and leaves replay completion intact. */
    bool records_sink_exception_without_changing_completion() {
        RunResult<> result{};
        ThrowingSink sink;
        deliver_run_result(result, sink);
        return result.sink_delivery == RunSinkDeliveryStatus::Failed &&
               result.sink_issue == RunSinkIssue::Threw &&
               result.completion == SimulationCompletion::Completed;
    }

    /** Rejects post-run feed rows before they can alter the captured account. */
    bool excludes_events_after_the_run_end() {
        PortfolioLedger ledger;
        if (!initialize_ledger(ledger)) {
            return false;
        }
        OrderSubmissions orders;
        InstrumentTermsCatalog terms;
        if (!initialize_terms(terms)) {
            return false;
        }
        InstrumentLifecycleEventStore event_store;
        BuiltInInstrumentLifecycleModel lifecycle_model;
        auto policy = must_have_value(FreshStandingQuotePolicy::create(
                0ns, UnknownQuoteSizeRule::AssumeFullRemainder));
        const auto schedule = must_have_value(
                IntervalObservationSchedule::from_interval(5ns, run_start));
        FlatPerOrderFeeModel fee_model{must_have_value(Money::from_scaled_units(usd, 100, 2)),
                                       commission};
        const auto cash_model = [](const Fill &, const WorkingOrder &,
                                   const WorkingOrder &) {
            return CashPosting{
                    .amount = must_have_value(Money::from_scaled_units(usd, -1'000, 2)),
                    .source = ExecutionId{1},
                    .posting_time = quote_at};
        };
        const auto after_end = run_end + 1ns;
        const std::array feed{cash_transfer(usd, 500),
                              cash_transfer_at(after_end, jpy, 700)};
        CaptureStrategy strategy;
        const auto observer = [](const InstrumentLifecycleEvent &) {};
        const auto captured = replay_with_accounting_and_instrument_lifecycle_capture(
                feed, policy, cash_model, fee_model, lifecycle_model, event_store, terms, ledger,
                orders, observer, strategy, metadata_for(schedule), schedule,
                EquityProvider{.ledger = &ledger});
        if (!captured) {
            return false;
        }
        const auto &outcome = captured.value();
        const auto &result = outcome.result;
        const auto *schedule_error = outcome.replay_failure
                                             ? std::get_if<ReplayScheduleError>(
                                                       &*outcome.replay_failure)
                                             : nullptr;
        const auto final_usd = result.final_account
                                       ? std::ranges::find(result.final_account->cash, usd,
                                                           &RunCashBalance::currency_id)
                                       : std::vector<RunCashBalance>::const_iterator{};
        const auto final_jpy = result.final_account
                                       ? std::ranges::find(result.final_account->cash, jpy,
                                                           &RunCashBalance::currency_id)
                                       : std::vector<RunCashBalance>::const_iterator{};
        const bool valid = schedule_error != nullptr &&
                           *schedule_error == ReplayScheduleError::OutsideRunInterval &&
                           result.completion == SimulationCompletion::Aborted && result.failure &&
                           result.failure->effective_at == after_end && result.final_account &&
                           result.final_account->effective_at == run_end &&
                           final_usd != result.final_account->cash.end() &&
                           final_usd->amount.scaled_units() == 10'500 &&
                           final_jpy != result.final_account->cash.end() &&
                           final_jpy->amount.scaled_units() == 0 &&
                           result.committed_facts.cash_transfers.size() == 1;
        if (!valid) {
            std::cerr << "post-run event affected the captured result\n";
        }
        return valid;
    }

    /** Keeps the rejected historical fill's timestamp in the aborted result. */
    bool records_the_time_of_a_typed_historical_failure() {
        PortfolioLedger ledger;
        if (!initialize_ledger(ledger)) {
            return false;
        }
        OrderSubmissions orders;
        InstrumentTermsCatalog terms;
        if (!initialize_terms(terms)) {
            return false;
        }
        InstrumentLifecycleEventStore event_store;
        BuiltInInstrumentLifecycleModel lifecycle_model;
        auto policy = must_have_value(FreshStandingQuotePolicy::create(
                0ns, UnknownQuoteSizeRule::AssumeFullRemainder));
        const auto schedule = must_have_value(
                IntervalObservationSchedule::from_interval(5ns, run_start));
        FlatPerOrderFeeModel fee_model{must_have_value(Money::from_scaled_units(usd, 100, 2)),
                                       commission};
        const auto cash_model = [](const Fill &, const WorkingOrder &,
                                   const WorkingOrder &) {
            return CashPosting{
                    .amount = must_have_value(Money::from_scaled_units(usd, -1'000, 2)),
                    .source = ExecutionId{1},
                    .posting_time = quote_at};
        };
        const auto failure_time = run_start + 7ns;
        const auto historical_fill = must_have_value(Fill::from_execution(
                ExecutionId{90}, OrderId{91}, instrument, OrderSide::Buy, unit_price, one_share,
                failure_time));
        const std::array feed{
                cash_transfer(usd, 500),
                must_have_value(ReplayEvent::from_payload(ReplayPayload{historical_fill},
                                                          failure_time))};
        CaptureStrategy strategy;
        const auto observer = [](const InstrumentLifecycleEvent &) {};
        const auto captured = replay_with_accounting_and_instrument_lifecycle_capture(
                feed, policy, cash_model, fee_model, lifecycle_model, event_store, terms, ledger,
                orders, observer, strategy, metadata_for(schedule), schedule,
                EquityProvider{.ledger = &ledger});
        if (!captured) {
            return false;
        }
        const auto &outcome = captured.value();
        const auto &result = outcome.result;
        const auto *execution_failure = outcome.replay_failure
                                                ? std::get_if<ExecutionReplayFailure>(
                                                          &*outcome.replay_failure)
                                                : nullptr;
        const auto final_usd = result.final_account
                                       ? std::ranges::find(result.final_account->cash, usd,
                                                           &RunCashBalance::currency_id)
                                       : std::vector<RunCashBalance>::const_iterator{};
        const bool valid = execution_failure != nullptr &&
                           *execution_failure == ExecutionReplayFailure::HistoricalFill &&
                           result.completion == SimulationCompletion::Aborted && result.failure &&
                           result.failure->effective_at == failure_time && result.final_account &&
                           result.final_account->effective_at == failure_time &&
                           final_usd != result.final_account->cash.end() &&
                           final_usd->amount.scaled_units() == 10'500 &&
                           result.committed_facts.cash_transfers.size() == 1;
        if (!valid) {
            std::cerr << "typed replay failure has a stale time or account snapshot\n";
        }
        return valid;
    }

} // namespace

int main() try {
    const bool complete = captures_account_history_and_keeps_sink_failure_separate();
    const bool aborted = preserves_committed_prefix_when_strategy_callback_throws();
    const bool sink_exception = records_sink_exception_without_changing_completion();
    const bool bounded = excludes_events_after_the_run_end();
    const bool typed_failure = records_the_time_of_a_typed_historical_failure();
    if (!complete || !aborted || !sink_exception || !bounded || !typed_failure) {
        std::cerr << "accounting result capture integration failed\n";
        return 1;
    }
    return 0;
} catch (...) {
    return 99;
}
