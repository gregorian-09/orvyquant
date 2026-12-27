#include "orvyquant/domain/headers/results/run_result_report.hpp"

#include <chrono>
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
        result.initial_account = RunAccountSnapshot{
                .effective_at = result.metadata.simulation_start,
                .cash = {{.currency_id = usd, .amount = cash(10'000)},
                         {.currency_id = eur, .amount = money(eur, 5'000)}},
                .positions = {}};
        result.final_account = RunAccountSnapshot{
                .effective_at = result.metadata.simulation_end,
                .cash = {{.currency_id = usd, .amount = cash(10'125)},
                         {.currency_id = eur, .amount = money(eur, 5'000)}},
                .positions = {}};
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
        return first == second && first.find("orvyquant.single_run_report") != std::string::npos &&
               first.find(R"("scaled_units":10000,"decimal_places":2)") != std::string::npos &&
               first.find(R"("status":"incomplete")") != std::string::npos &&
               first.find(R"("lower":-0.1,"upper":null)") != std::string::npos &&
               first.find(R"("parameters":[{"name":"method","value":"fixture"}])") != std::string::npos &&
               first.find(R"("diagnostics":[{"code":"partial-bound")") != std::string::npos &&
               first.find(R"("name":"custom.failed")") != std::string::npos &&
               first.find(R"("code":"metric-exception")") != std::string::npos &&
               first.find(R"("mark":{"source":"trade-mark")") != std::string::npos &&
               first.find(R"("route":"EUR-USD-direct")") != std::string::npos &&
               first.find(R"("rate":{"scaled_units":2020,"decimal_places":3})") !=
                       std::string::npos &&
               first.find(R"("orientation":"unknown")") != std::string::npos &&
               first.find(R"("finish_hook_issue":"standard_exception")") != std::string::npos &&
               first.find(R"("content_id":"dataset-abc","capabilities":["bars","quotes"]},{"source":{"name":"secondary")") != std::string::npos &&
               first.find(R"(missing \"EUR/USD\" rate\nnext checkpoint)") != std::string::npos &&
               terminal.find(R"("custom.failed" v"1" ["failed"])") != std::string::npos &&
               terminal.find(R"("initial account" at ns=10)") != std::string::npos &&
               terminal.find("cash currency=2 amount=") != std::string::npos &&
               built_in_json.find(R"("starting_equity":{"identity")") != std::string::npos &&
               built_in_terminal.find(R"("starting-equity" v"1" ["valid"])") != std::string::npos &&
               failure_json.find(R"("completion":"aborted")") != std::string::npos &&
               failure_json.find(R"("finish_hook":"not_run")") != std::string::npos &&
               failure_json.find(R"("event_index":7,"effective_at_ns":17)") != std::string::npos;
    }

} // namespace

int main() {
    return static_cast<int>(!writes_deterministic_typed_result_json());
}
