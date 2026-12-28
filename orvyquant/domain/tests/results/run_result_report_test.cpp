#include "orvyquant/domain/headers/results/run_result_report.hpp"
#include "orvyquant/domain/headers/orders/order_submissions.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>

namespace {

    using namespace orvyquant;
    constexpr auto usd = static_cast<CurrencyId>(1);
    constexpr auto eur = static_cast<CurrencyId>(2);

    struct RiskBand {
        double lower{};
        double upper{};
    };

    [[nodiscard]] RunMetadata metadata() {
        return {.schema_version = 3,
                .run_id = "run\"alpha",
                .engine_version = "0.4.0",
                .simulation_start = MarketTimestamp{std::chrono::nanoseconds{10}},
                .simulation_end = MarketTimestamp{std::chrono::nanoseconds{20}},
                .reporting_currency = usd,
                .strategy = {.name = "mean-revert", .version = "2", .configuration = "window=5"},
                .observation_schedule = {.name = "final-only", .version = "1", .configuration = ""},
                .policies = {{.name = "marketable-limit", .version = "1", .configuration = ""}},
                .inputs = {{.source = {.name = "fixture", .version = "1", .configuration = ""}, .content_id = "dataset-abc", .capabilities = {"bars", "quotes"}}, {.source = {.name = "secondary", .version = "1", .configuration = ""}, .content_id = "dataset-secondary", .capabilities = {}}}};
    }

    template <typename Value>
    [[nodiscard]] MetricResult<Value> metric(const std::string &name, const MetricUnit &unit,
                                             const MetricStatus status, std::optional<Value> value) {
        return {.identity = {.name = name, .version = "1"}, .unit = unit, .scope = {.kind = MetricScopeKind::Run, .instrument_id = std::nullopt, .currency_id = std::nullopt, .label = ""}, .status = status, .value = std::move(value), .parameters = {{.name = "method", .value = "fixture"}}, .diagnostics = {}};
    }

    [[nodiscard]] Money cash(const std::int64_t units) {
        const auto amount = Money::from_scaled_units(usd, units, 2);
        if (amount.has_value()) {
            return *amount;
        }
        throw std::logic_error("test fixture has an invalid cash amount");
    }

    [[nodiscard]] Money money(const CurrencyId currency, const std::int64_t units) {
        const auto amount = Money::from_scaled_units(currency, units, 2);
        if (amount.has_value()) {
            return *amount;
        }
        throw std::logic_error("test fixture has an invalid currency amount");
    }

    template <typename Value>
    [[nodiscard]] Value required(std::optional<Value> value) {
        if (!value.has_value()) {
            throw std::logic_error("test fixture has an invalid value");
        }
        return std::move(*value);
    }

    [[nodiscard]] EquityObservation complete_observation(const MarketTimestamp time,
                                                         const Money amount) {
        return {.effective_at = time,
                .status = EquityObservationStatus::Complete,
                .reporting_equity = amount,
                .components = {{.kind = EquityComponentKind::Cash, .instrument_id = std::nullopt, .source_currency = usd, .source_value = amount, .reporting_value = amount, .mark = std::nullopt, .conversion = std::nullopt, .diagnostic = ""}}};
    }

} // namespace

namespace orvyquant {

    template <>
    struct RunMetricJsonAdapter<RiskBand> {
        static void append(std::string &output, const RiskBand &band) {
            output.append("{\"lower\":");
            result_report_detail::append_number(output, band.lower);
            output.append(",\"upper\":");
            result_report_detail::append_number(output, band.upper);
            output.push_back('}');
        }
    };

} // namespace orvyquant

namespace {

    using CustomMetrics = std::tuple<MetricResult<RiskBand>, MetricResult<double>>;

    /** @brief JSON preserves provenance, exact amount scales, and incomplete metric values. */
    [[nodiscard]] bool writes_deterministic_typed_result_json() {
        auto result = RunResult<CustomMetrics>{};
        result.metadata = metadata();
        result.initial_equity = complete_observation(result.metadata.simulation_start, cash(10'000));
        const auto instrument = static_cast<InstrumentId>(8);
        auto position = Position{instrument};
        const auto position_applied = position.apply_adjustment(
                PositionSide::Long, required(Quantity::from_scaled_units(500)));
        if (!position_applied) {
            throw std::logic_error("test fixture could not create its account position");
        }
        result.initial_account = RunAccountSnapshot{
                .effective_at = result.metadata.simulation_start,
                .cash = {{.currency_id = usd, .amount = cash(10'000)},
                         {.currency_id = eur, .amount = money(eur, 5'000)}},
                .positions = {{.instrument_id = instrument, .position = position, .quantity_decimal_places = 3}}};
        result.final_account = RunAccountSnapshot{
                .effective_at = result.metadata.simulation_end,
                .cash = {{.currency_id = usd, .amount = cash(10'125)},
                         {.currency_id = eur, .amount = money(eur, 5'000)}},
                .positions = {{.instrument_id = instrument, .position = position, .quantity_decimal_places = 3}}};
        const auto execution_id = static_cast<ExecutionId>(9);
        const auto submission_id = OrderSubmissionId{.sequence = 3,
                                                     .submitter = static_cast<OrderSubmitterId>(2)};
        const auto request = required(OrderRequest::limit(
                instrument, OrderSide::Buy, required(Quantity::from_scaled_units(12'000)),
                required(Price::from_scaled_units(1'250)), OrderValidity::day()));
        auto submissions = OrderSubmissions{};
        const auto accepted_at = MarketTimestamp{std::chrono::nanoseconds{11}};
        const auto resolved_expiry = MarketTimestamp{std::chrono::nanoseconds{19}};
        const auto receipt = submissions.submit(
                submission_id, request, [](const OrderRequest &) noexcept { return true; },
                accepted_at, resolved_expiry);
        if (!receipt.has_value() || !receipt.value().order_id) {
            throw std::logic_error("test fixture could not accept its DAY order");
        }
        const auto order_id = *receipt.value().order_id;
        const auto price_scale = required(PriceScale::from_decimal_places(2));
        submissions.visit_orders_with_acceptance(
                [&result, price_scale](const OrderSubmissionId &id, const WorkingOrder &order,
                                       const std::optional<MarketTimestamp> &) {
                    result.committed_facts.orders.push_back(
                            {.submission_id = id, .order = order, .price_scale = price_scale, .quantity_decimal_places = 3});
                });
        const auto fill = required(Fill::from_execution(
                execution_id, order_id, instrument, OrderSide::Buy,
                required(Price::from_scaled_units(1'250)),
                required(Quantity::from_scaled_units(5'000)),
                MarketTimestamp{std::chrono::nanoseconds{16}}));
        const auto trade_cash = CashPosting{
                .amount = cash(-6'250),
                .source = execution_id,
                .posting_time = MarketTimestamp{std::chrono::nanoseconds{16}}};
        const auto execution_fee = FeePosting{
                .amount = cash(25),
                .posting_time = MarketTimestamp{std::chrono::nanoseconds{16}},
                .attribution = order_id,
                .category_id = static_cast<FeeCategoryId>(1)};
        result.committed_facts.executions.push_back(
                {.fill = fill,
                 .cash_posting = trade_cash,
                 .fees = {execution_fee},
                 .price_scale = price_scale,
                 .quantity_decimal_places = 3,
                 .accounting_sequence = 4});
        result.committed_facts.lifecycle_fees.push_back(
                {.id = {.kind = OrderLifecycleFeeKind::Accepted,
                        .source = OrderSubmissionId{.sequence = 3,
                                                    .submitter = static_cast<OrderSubmitterId>(2)},
                        .order_id = order_id},
                 .effective_at = MarketTimestamp{std::chrono::nanoseconds{11}},
                 .fees = {{.amount = cash(10),
                           .posting_time = MarketTimestamp{std::chrono::nanoseconds{11}},
                           .attribution = OrderSubmissionId{.sequence = 3,
                                                            .submitter = static_cast<OrderSubmitterId>(2)},
                           .category_id = static_cast<FeeCategoryId>(2)}}});
        const auto lifecycle_key = LifecycleEventKey{.source_namespace = "fixture",
                                                     .source = "adapter",
                                                     .event_id = "distribution-1",
                                                     .revision = 1};
        const auto lifecycle_event = InstrumentLifecycleEvent{
                .envelope = {.key = lifecycle_key,
                             .terms_instrument_id = instrument,
                             .action = LifecycleRevisionAction::Original,
                             .affected_instruments = {instrument},
                             .known_at = MarketTimestamp{std::chrono::nanoseconds{13}},
                             .effective_at = MarketTimestamp{std::chrono::nanoseconds{14}},
                             .supersedes = std::nullopt},
                .payload = CustomLifecycleEvent{.family_key = "fixture-family",
                                                .normalized_payload = "distribution"}};
        const auto lifecycle_amount = money(eur, 125);
        const auto lifecycle_due = MarketTimestamp{std::chrono::nanoseconds{20}};
        const auto lifecycle_plan = LifecyclePostingPlan{
                .positions = {{.instrument_id = instrument,
                               .direction = PositionSide::Long,
                               .quantity = required(Quantity::from_scaled_units(500))}},
                .cash = {{.amount = cash(50)}},
                .receivables = {CreateLifecycleReceivable{
                        .id = lifecycle_key,
                        .amount = lifecycle_amount,
                        .due_at = lifecycle_due}},
                .obligations = {CreateLifecycleObligation{
                        .id = lifecycle_key,
                        .due_at = lifecycle_due,
                        .legs = {LifecycleCashLeg{.amount = money(eur, -200)}}}}};
        result.committed_facts.lifecycle_events.push_back(
                {.event = lifecycle_event,
                 .applied_at = MarketTimestamp{std::chrono::nanoseconds{15}},
                 .plan = lifecycle_plan,
                 .accounting_sequence = 5});
        auto position_before_fill = Position{instrument};
        auto position_after_fill = position_before_fill;
        static_cast<void>(position_after_fill.apply_fill(fill));
        auto position_after_lifecycle = position_after_fill;
        static_cast<void>(position_after_lifecycle.apply_adjustment(
                PositionSide::Long, required(Quantity::from_scaled_units(500))));
        result.committed_facts.position_transitions = {
                {.accounting_sequence = 4,
                 .instrument_id = instrument,
                 .before = position_before_fill,
                 .after = position_after_fill,
                 .effective_at = fill.executed_at(),
                 .applied_at = trade_cash.posting_time,
                 .source_kind = PositionAccountingSourceKind::Execution,
                 .quantity_decimal_places = 3},
                {.accounting_sequence = 5,
                 .instrument_id = instrument,
                 .before = position_after_fill,
                 .after = position_after_lifecycle,
                 .effective_at = lifecycle_event.envelope.effective_at,
                 .applied_at = MarketTimestamp{std::chrono::nanoseconds{15}},
                 .source_kind = PositionAccountingSourceKind::Lifecycle,
                 .quantity_decimal_places = 3},
        };
        result.committed_facts.open_receivables.push_back(
                {.id = lifecycle_key,
                 .balance = {.amount = lifecycle_amount, .due_at = lifecycle_due}});
        result.committed_facts.open_obligations.push_back(
                {.id = lifecycle_key,
                 .balance = {.due_at = lifecycle_due,
                             .legs = {LifecycleCashLeg{.amount = money(eur, -200)},
                                      LifecycleAssetLeg{
                                              .instrument_id = instrument,
                                              .quantity = {.scaled_units = 1'000,
                                                           .decimal_places = 2,
                                                           .negative = false}}}}});
        const auto lifecycle_price = required(Price::from_scaled_units(1'250));
        const auto lifecycle_quantity = required(Quantity::from_scaled_units(500));
        const auto payloads = std::array<InstrumentLifecyclePayload, 15>{
                StockSplitEvent{.new_units_numerator = 2,
                                .old_units_denominator = 1,
                                .cash_in_lieu_price_per_whole_unit = cash(25),
                                .cash_in_lieu_rounding = RoundingMode::HalfEven},
                CashDistributionEntitlementEvent{.eligible_position = LifecycleSignedQuantity{
                                                         .scaled_units = 100,
                                                         .decimal_places = 0,
                                                         .negative = false},
                                                 .amount_per_whole_unit = cash(10),
                                                 .quantity_decimal_places = 0,
                                                 .ex_at = lifecycle_due,
                                                 .record_at = lifecycle_due,
                                                 .payable_at = lifecycle_due,
                                                 .rounding = RoundingMode::HalfUp},
                CashDistributionPaymentEvent{.entitlement = lifecycle_key}, FuturesSettlementEvent{.official_settlement = lifecycle_price, .final_settlement = true, .authoritative_variation = cash(50)}, PhysicalDeliveryCutoffEvent{.cutoff_at = lifecycle_due}, OptionExerciseEvent{.contracts = lifecycle_quantity, .settlement_at = lifecycle_due, .due_legs = {}}, OptionAssignmentEvent{.contracts = lifecycle_quantity, .settlement_at = lifecycle_due, .due_legs = {}}, OptionExpirationEvent{.outcome = OptionExpirationEvent::Outcome::CashSettled, .contracts = lifecycle_quantity, .settlement_at = lifecycle_due, .due_legs = {}}, LifecycleObligationSettlementEvent{.obligation = lifecycle_key}, FxDeliverableSpotTradeEvent{.execution_id = execution_id, .value_at = lifecycle_due, .legs = {LifecycleCashLeg{.amount = money(eur, -100)}}}, FxTomNextRolloverEvent{.obligation = lifecycle_key, .previous_value_date = lifecycle_due, .next_value_date = result.metadata.simulation_end, .adjustment_legs = {LifecycleCashLeg{.amount = money(eur, 1)}}}, FxNdfFixingEvent{.fixing_rate = lifecycle_price, .fixing_at = lifecycle_due}, FxNdfSettlementEvent{.authoritative_amount = money(eur, 75), .fixing = lifecycle_key}, LifecycleCancellationEvent{.target = lifecycle_key}, CustomLifecycleEvent{.family_key = "family", .normalized_payload = "value"}};
        constexpr auto payload_names = std::array<std::string_view, 15>{
                "stock_split", "cash_distribution_entitlement", "cash_distribution_payment",
                "futures_settlement", "physical_delivery_cutoff", "option_exercise",
                "option_assignment", "option_expiration", "obligation_settlement",
                "fx_deliverable_spot_trade", "fx_tom_next_rollover", "fx_ndf_fixing",
                "fx_ndf_settlement", "lifecycle_cancellation", "custom"};
        auto all_payloads_encode = true;
        for (std::size_t index = 0; index < payloads.size(); ++index) {
            auto encoded = std::string{};
            result_report_detail::append_lifecycle_payload(encoded, payloads.at(index));
            auto expected_kind = std::string{R"("kind":")"};
            expected_kind.append(payload_names.at(index));
            expected_kind.push_back('"');
            all_payloads_encode = all_payloads_encode &&
                                  encoded.find(expected_kind) != std::string::npos &&
                                  encoded.find(R"("data":{)") != std::string::npos;
        }
        const auto receivable_mutations = std::array<LifecycleReceivableMutation, 4>{
                CreateLifecycleReceivable{.id = lifecycle_key,
                                          .amount = lifecycle_amount,
                                          .due_at = lifecycle_due},
                AdjustLifecycleReceivable{.id = lifecycle_key, .delta = money(eur, 1)},
                CancelLifecycleReceivable{.id = lifecycle_key},
                PayLifecycleReceivable{.id = lifecycle_key}};
        const auto obligation_mutations = std::array<LifecycleObligationMutation, 4>{
                CreateLifecycleObligation{.id = lifecycle_key,
                                          .due_at = lifecycle_due,
                                          .legs = {LifecycleCashLeg{.amount = money(eur, -1)}}},
                SettleLifecycleObligation{.id = lifecycle_key},
                RollLifecycleObligation{.id = lifecycle_key,
                                        .previous_due_at = lifecycle_due,
                                        .next_due_at = result.metadata.simulation_end},
                AmendLifecycleObligation{.id = lifecycle_key,
                                         .expected_due_at = lifecycle_due,
                                         .replacement = LifecycleDueObligation{
                                                 .due_at = result.metadata.simulation_end,
                                                 .legs = {LifecycleCashLeg{.amount = money(eur, 1)}}}}};
        const auto receivable_kinds = std::array<std::string_view, 4>{"create", "adjust", "cancel", "pay"};
        const auto obligation_kinds = std::array<std::string_view, 4>{"create", "settle", "roll", "amend"};
        auto all_mutations_encode = true;
        for (std::size_t index = 0; index < receivable_mutations.size(); ++index) {
            auto encoded = std::string{};
            result_report_detail::append_receivable_mutation(encoded, receivable_mutations.at(index));
            auto expected_kind = std::string{R"("kind":")"};
            expected_kind.append(receivable_kinds.at(index));
            expected_kind.push_back('"');
            all_mutations_encode = all_mutations_encode &&
                                   encoded.find(expected_kind) != std::string::npos;
        }
        for (std::size_t index = 0; index < obligation_mutations.size(); ++index) {
            auto encoded = std::string{};
            result_report_detail::append_obligation_mutation(encoded, obligation_mutations.at(index));
            auto expected_kind = std::string{R"("kind":")"};
            expected_kind.append(obligation_kinds.at(index));
            expected_kind.push_back('"');
            all_mutations_encode = all_mutations_encode &&
                                   encoded.find(expected_kind) != std::string::npos;
        }
        result.committed_facts.cash_transfers.push_back(
                {.amount = cash(10'000),
                 .source = static_cast<CashTransferId>(1),
                 .posting_time = result.metadata.simulation_start});
        auto marked = EquityObservation{};
        marked.effective_at = MarketTimestamp{std::chrono::nanoseconds{15}};
        marked.status = EquityObservationStatus::Complete;
        marked.reporting_equity = cash(10'100);
        marked.components.push_back({.kind = EquityComponentKind::Position,
                                     .instrument_id = static_cast<InstrumentId>(8),
                                     .source_currency = eur,
                                     .source_value = money(eur, 5'000),
                                     .reporting_value = cash(10'100),
                                     .mark = EquityMarkEvidence{
                                             .source = "trade-mark",
                                             .observed_at = MarketTimestamp{std::chrono::nanoseconds{14}},
                                             .available_at = MarketTimestamp{std::chrono::nanoseconds{15}},
                                             .price = required(Price::from_scaled_units(1'250)),
                                             .price_scale = required(PriceScale::from_decimal_places(2))},
                                     .conversion = EquityConversionEvidence{.source_instrument_id = static_cast<InstrumentId>(90), .route = "EUR-USD-direct", .base_currency = eur, .quote_currency = usd, .orientation = EquityRateOrientation::Direct, .observed_at = MarketTimestamp{std::chrono::nanoseconds{14}}, .available_at = MarketTimestamp{std::chrono::nanoseconds{15}}, .rate = required(Price::from_scaled_units(2'020)), .rate_scale = required(PriceScale::from_decimal_places(3))},
                                     .diagnostic = ""});
        result.observations.push_back(marked);
        auto unknown_orientation = marked;
        if (auto &conversion = unknown_orientation.components.at(0).conversion; conversion) {
            conversion->orientation = static_cast<EquityRateOrientation>(255);
        } else {
            return false;
        }
        result.observations.push_back(std::move(unknown_orientation));
        result.observations.push_back(complete_observation(result.metadata.simulation_end, cash(10'125)));
        result.observations.push_back(EquityObservation{
                .effective_at = result.metadata.simulation_end,
                .status = EquityObservationStatus::Incomplete,
                .reporting_equity = std::nullopt,
                .components = {{.kind = EquityComponentKind::Cash, .instrument_id = std::nullopt, .source_currency = usd, .source_value = cash(10'125), .reporting_value = std::nullopt, .mark = std::nullopt, .conversion = std::nullopt, .diagnostic = "conversion missing"}}});
        result.diagnostics.push_back({.code = "valuation-gap",
                                      .message = "missing \"EUR/USD\" rate\nnext checkpoint",
                                      .effective_at = result.metadata.simulation_end,
                                      .instrument_id = std::nullopt});
        auto successful = metric<RiskBand>(
                "custom.risk-band", {.kind = MetricUnitKind::Custom, .currency = std::nullopt, .label = "return-range"},
                MetricStatus::Valid,
                std::optional<RiskBand>{RiskBand{.lower = -0.1, .upper = std::numeric_limits<double>::infinity()}});
        successful.diagnostics.push_back({.code = "partial-bound", .message = "upper bound is unavailable"});
        auto failed = metric<double>("custom.failed", {.kind = MetricUnitKind::Ratio, .currency = std::nullopt, .label = ""},
                                     MetricStatus::Failed, std::nullopt);
        failed.diagnostics.push_back({.code = "metric-exception", .message = "metric callback threw"});
        result.metrics = CustomMetrics{successful, failed};
        result.finish_hook = FinishHookOutcome::Failed;
        result.finish_hook_issue = FinishHookIssue::StandardException;
        result.diagnostics.push_back({.code = "finish-hook-threw", .message = "on_finish threw", .effective_at = result.metadata.simulation_end, .instrument_id = std::nullopt});
        const auto view = RunResultView{result};
        const auto first = run_result_json(view);
        const auto second = run_result_json(view);
        const auto terminal = run_result_terminal_summary(view);
        auto built_in_result = RunResult<BuiltInRunMetrics>{};
        built_in_result.metadata = metadata();
        built_in_result.metrics.starting_equity = metric<Money>(
                "starting-equity", {.kind = MetricUnitKind::Currency, .currency = usd, .label = ""},
                MetricStatus::Valid, cash(10'000));
        const auto built_in_view = RunResultView{built_in_result};
        const auto built_in_json = run_result_json(built_in_view);
        const auto built_in_terminal = run_result_terminal_summary(built_in_view);
        auto aborted = RunResult<>{};
        aborted.metadata = metadata();
        aborted.completion = SimulationCompletion::Aborted;
        aborted.finish_hook = FinishHookOutcome::NotRun;
        aborted.failure = RunFailure{.event_index = 7, .effective_at = MarketTimestamp{std::chrono::nanoseconds{17}}, .callback = "on_event", .diagnostic = "callback threw"};
        const auto failure_json = run_result_json(RunResultView{aborted});
        const std::array checks{
                first == second,
                first.find("orvyquant.single_run_report") != std::string::npos,
                first.find(R"("scaled_units":10000,"decimal_places":2)") != std::string::npos,
                first.find(R"("status":"incomplete")") != std::string::npos,
                first.find(R"("lower":-0.1,"upper":null)") != std::string::npos,
                first.find(R"("parameters":[{"name":"method","value":"fixture"}])") != std::string::npos,
                first.find(R"("diagnostics":[{"code":"partial-bound")") != std::string::npos,
                first.find(R"("name":"custom.failed")") != std::string::npos,
                first.find(R"("code":"metric-exception")") != std::string::npos,
                first.find(R"("mark":{"source":"trade-mark")") != std::string::npos,
                first.find(R"("route":"EUR-USD-direct")") != std::string::npos,
                first.find(R"("rate":{"scaled_units":2020,"decimal_places":3})") != std::string::npos,
                first.find(R"("orientation":"unknown")") != std::string::npos,
                first.find(R"("finish_hook_issue":"standard_exception")") != std::string::npos,
                first.find(R"("orders":[{"submission_id":{"sequence":3)") != std::string::npos,
                first.find(R"("quantity":{"scaled_units":12000,"decimal_places":3},"type":"limit","limit_price":{"scaled_units":1250,"decimal_places":2})") != std::string::npos,
                first.find(R"("time_in_force":"day","expires_at_ns":19)") != std::string::npos,
                first.find(R"("executions":[{"fill":{"execution_id":9,"order_id":1)") != std::string::npos,
                first.find(R"("accounting_sequence":4,"source_kind":"execution","instrument_id":8)") != std::string::npos,
                first.find(R"("position_transitions":[{"accounting_sequence":4,"source_kind":"execution")") != std::string::npos,
                first.find(R"("price":{"scaled_units":1250,"decimal_places":2},"quantity":{"scaled_units":5000,"decimal_places":3})") != std::string::npos,
                first.find(R"("instrument_id":8,"side":"long","quantity":{"scaled_units":500,"decimal_places":3})") != std::string::npos,
                first.find(R"("attribution":{"kind":"order","id":1},"category_id":1)") != std::string::npos,
                first.find(R"("lifecycle_fees":[{"id":{"kind":"accepted","source":{"kind":"submission")") != std::string::npos,
                first.find(R"("kind":"submission","id":{"sequence":3,"submitter_id":2})") != std::string::npos,
                first.find(R"("payload":{"kind":"custom","data":{"family_key":"fixture-family","normalized_payload":"distribution"}})") != std::string::npos,
                first.find(R"("applied_at_ns":15,"plan":{"positions":[{"instrument_id":8,"direction":"long")") != std::string::npos,
                first.find(R"("open_receivables":[{"id":{"source_namespace":"fixture")") != std::string::npos,
                first.find(R"("open_obligations":[{"id":{"source_namespace":"fixture")") != std::string::npos,
                first.find(R"("kind":"asset","instrument_id":8,"quantity":{"scaled_units":1000)") != std::string::npos,
                all_payloads_encode,
                all_mutations_encode,
                first.find(R"("cash_transfers":[{"amount":{"currency_id":1,"scaled_units":10000)") != std::string::npos,
                first.find(R"("source":{"kind":"cash_transfer","id":1})") != std::string::npos,
                first.find(R"("content_id":"dataset-abc","capabilities":["bars","quotes"]},{"source":{"name":"secondary")") != std::string::npos,
                first.find(R"(missing \"EUR/USD\" rate\nnext checkpoint)") != std::string::npos,
                terminal.find(R"("custom.failed" v"1" ["failed"] = null)") != std::string::npos,
                terminal.find(R"("initial account" at ns=10)") != std::string::npos,
                terminal.find("cash currency=2 amount=") != std::string::npos,
                built_in_json.find(R"("starting_equity":{"identity")") != std::string::npos,
                built_in_terminal.find(R"("starting-equity" v"1" ["valid"] = )") != std::string::npos,
                failure_json.find(R"("completion":"aborted")") != std::string::npos,
                failure_json.find(R"("finish_hook":"not_run")") != std::string::npos,
                failure_json.find(R"("event_index":7,"effective_at_ns":17)") != std::string::npos};
        const auto all_passed = std::ranges::all_of(checks, [](const bool passed) { return passed; });
        if (!all_passed) {
            for (std::size_t index = 0; index < checks.size(); ++index) {
                if (!checks.at(index)) {
                    std::cerr << "failed check " << index << '\n';
                }
            }
        }
        return all_passed;
    }

} // namespace

int main() {
    try {
        return static_cast<int>(!writes_deterministic_typed_result_json());
    } catch (...) {
        return 1;
    }
}
