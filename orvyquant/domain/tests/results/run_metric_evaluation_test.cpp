#include "orvyquant/domain/headers/results/run_metric_evaluation.hpp"

#include <cstddef>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

    using namespace orvyquant;

    [[nodiscard]] MetricDefinition definition(const char *name,
                                              const MetricRequirements requirements = {}) {
        return {.identity = {.name = name, .version = "test-1"},
                .unit = {.kind = MetricUnitKind::Ratio, .currency = std::nullopt, .label = {}},
                .scope = {.kind = MetricScopeKind::Run, .instrument_id = std::nullopt, .currency_id = std::nullopt, .label = {}},
                .parameters = {{.name = "fixture", .value = "deterministic"}},
                .requirements = requirements};
    }

    struct ScalarMetric {
        using value_type = double;
        MetricDefinition descriptor;
        std::size_t *calls{};
        bool throws{};

        [[nodiscard]] MetricDefinition definition() const { return descriptor; }
        [[nodiscard]] MetricResult<double> evaluate(const RunResultView<> &view) const {
            static_cast<void>(view);
            ++*calls;
            if (throws) {
                throw std::runtime_error("deliberate metric failure");
            }
            return {.identity = descriptor.identity, .unit = descriptor.unit, .scope = descriptor.scope, .status = MetricStatus::Valid, .value = 0.25, .parameters = descriptor.parameters, .diagnostics = {}};
        }
    };

    struct VectorMetric {
        using value_type = std::vector<int>;
        [[nodiscard]] static MetricDefinition definition() {
            return ::definition("test.vector");
        }
        [[nodiscard]] static MetricResult<value_type> evaluate(const RunResultView<> &view) {
            static_cast<void>(view);
            const auto details = definition();
            return {.identity = details.identity, .unit = details.unit, .scope = details.scope, .status = MetricStatus::Valid, .value = value_type{2, 4, 6}, .parameters = details.parameters, .diagnostics = {}};
        }
    };

    /** @brief Custom metric outputs retain heterogeneous value types and isolate failures. */
    [[nodiscard]] bool custom_metrics_keep_independent_typed_results() {
        auto result = RunResult<>{};
        std::size_t calls = 0;
        const auto failed = ScalarMetric{.descriptor = definition("test.throw"), .calls = &calls, .throws = true};
        const auto passed = ScalarMetric{.descriptor = definition("test.pass"), .calls = &calls, .throws = false};
        const auto values = evaluate_run_metrics(RunResultView<>{result}, failed, passed, VectorMetric{});
        static_assert(std::same_as<decltype(values),
                                   const std::tuple<MetricResult<double>, MetricResult<double>,
                                                    MetricResult<std::vector<int>>>>);
        auto completed = with_run_metrics(std::move(result), std::tuple{std::get<0>(values),
                                                                        std::get<1>(values), std::get<2>(values)});
        const RunResultView view{completed};
        const auto &vector_result = std::get<2>(view.metrics());
        return calls == 2 && std::get<0>(view.metrics()).status == MetricStatus::Failed &&
               std::get<1>(view.metrics()).is_valid() && vector_result.value.has_value() &&
               vector_result.value->size() == 3;
    }

    /** @brief A declared gap requirement prevents a custom metric from bridging samples. */
    [[nodiscard]] bool custom_metric_preflight_reports_gaps() {
        auto result = RunResult<>{};
        result.observations.push_back(EquityObservation{});
        std::size_t calls = 0;
        auto required = MetricRequirements{};
        required.minimum_observations = 1;
        const auto metric = ScalarMetric{.descriptor = definition("test.complete", required),
                                         .calls = &calls,
                                         .throws = false};
        const auto output = evaluate_run_metrics(RunResultView<>{result}, metric);
        const auto &entry = std::get<0>(output);
        return calls == 0 && entry.status == MetricStatus::Incomplete &&
               entry.diagnostics.at(0).code == "incomplete-observation";
    }

    /** @brief A custom metric can explicitly opt into its own gap handling. */
    [[nodiscard]] bool custom_metric_can_handle_declared_gaps() {
        auto result = RunResult<>{};
        result.observations.push_back(EquityObservation{});
        std::size_t calls = 0;
        auto required = MetricRequirements{};
        required.minimum_observations = 1;
        required.accepts_observation_gaps = true;
        const auto metric = ScalarMetric{.descriptor = definition("test.gap-aware", required),
                                         .calls = &calls,
                                         .throws = false};
        const auto output = evaluate_run_metrics(RunResultView<>{result}, metric);
        return calls == 1 && std::get<0>(output).is_valid();
    }

    /** @brief A valid metric drops a caller-provided fallback failure code. */
    [[nodiscard]] bool valid_metric_has_no_failure_diagnostic() {
        const auto result = run_metric_detail::metric<double>(
                "test.valid", {.kind = MetricUnitKind::Ratio, .currency = std::nullopt, .label = {}},
                MetricStatus::Valid, 0.5, "non-finite-return");
        return result.is_valid() && result.diagnostics.empty();
    }

} // namespace

int main() {
    if (!custom_metrics_keep_independent_typed_results()) {
        return 1;
    }
    if (!custom_metric_preflight_reports_gaps()) {
        return 2;
    }
    if (!custom_metric_can_handle_declared_gaps()) {
        return 3;
    }
    if (!valid_metric_has_no_failure_diagnostic()) {
        return 4;
    }
    return 0;
}
