#ifndef ORVYQUANT_DOMAIN_RUN_RESULT_REPORT_HPP
#define ORVYQUANT_DOMAIN_RUN_RESULT_REPORT_HPP

#include "orvyquant/domain/headers/results/run_metric_types.hpp"
#include "orvyquant/domain/headers/results/run_result.hpp"

#include <array>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <limits>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <vector>

namespace orvyquant {

    /** @brief Writes one custom metric value as exactly one JSON value.
     * @tparam Value Metric value handled by the adapter specialization.
     *
     * Specialize this class for metric value types that do not have a built-in
     * adapter. Implementations must be deterministic and emit finite JSON;
     * represent unavailable numeric values as `null`, never NaN or infinity.
     */
    template <typename Value, typename = void>
    struct RunMetricJsonAdapter {};

    /// Compile-time requirement for a `Value` with a `RunMetricJsonAdapter` specialization.
    template <typename Value>
    concept RunMetricJsonSerializable = requires(std::string &output, const Value &value) {
        { RunMetricJsonAdapter<Value>::append(output, value) } -> std::same_as<void>;
    };

    namespace result_report_detail {

        inline void append_integer(std::string &output, const auto value) {
            std::array<char, std::numeric_limits<decltype(value)>::digits10 + 4> buffer{};
            const auto [end, error] = std::to_chars(buffer.data(), std::ranges::end(buffer), value);
            if (error == std::errc{}) {
                output.append(buffer.data(), end);
            } else {
                output.append("null");
            }
        }

        inline void append_number(std::string &output, const double value) {
            if (!std::isfinite(value)) {
                output.append("null");
                return;
            }
            std::array<char, 64> buffer{};
            const auto [end, error] = std::to_chars(buffer.data(), std::ranges::end(buffer), value,
                                                    std::chars_format::general);
            if (error == std::errc{}) {
                output.append(buffer.data(), end);
            } else {
                output.append("null");
            }
        }

        inline void append_string(std::string &output, const std::string_view value) {
            output.push_back('"');
            for (const char raw_character : value) {
                switch (const auto character = static_cast<unsigned char>(raw_character); character) {
                case '"':
                    output.append("\\\"");
                    break;
                case '\\':
                    output.append("\\\\");
                    break;
                case '\b':
                    output.append("\\b");
                    break;
                case '\f':
                    output.append("\\f");
                    break;
                case '\n':
                    output.append("\\n");
                    break;
                case '\r':
                    output.append("\\r");
                    break;
                case '\t':
                    output.append("\\t");
                    break;
                default:
                    if (character < 0x20U) {
                        constexpr std::array hex{'0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
                        const auto bits = static_cast<unsigned int>(character);
                        output.append("\\u00");
                        output.push_back(hex.at((bits >> 4U) & 0x0fU));
                        output.push_back(hex.at(bits & 0x0fU));
                    } else {
                        output.push_back(static_cast<char>(character));
                    }
                    break;
                }
            }
            output.push_back('"');
        }

        template <typename Enum>
        [[nodiscard]] constexpr auto underlying(const Enum value) noexcept {
            return static_cast<std::underlying_type_t<Enum>>(value);
        }

        template <typename Enum, std::size_t Size>
        [[nodiscard]] inline std::string_view enum_name(
                const Enum value, const std::array<std::string_view, Size> &names) {
            const auto index = static_cast<std::size_t>(underlying(value));
            if (index >= names.size()) {
                return "unknown";
            }
            return names.at(index);
        }

        [[nodiscard]] inline std::string_view name(const SimulationCompletion value) noexcept {
            return enum_name(value, std::array<std::string_view, 2>{"completed", "aborted"});
        }

        [[nodiscard]] inline std::string_view name(const FinishHookOutcome value) noexcept {
            return enum_name(value, std::array<std::string_view, 4>{
                                            "not_configured", "not_run", "succeeded", "failed"});
        }

        [[nodiscard]] inline std::string_view name(const RunCaptureStatus value) noexcept {
            return enum_name(value, std::array<std::string_view, 2>{"complete", "incomplete"});
        }

        [[nodiscard]] inline std::string_view name(const RunAccountingCaptureStatus value) noexcept {
            return enum_name(value, std::array<std::string_view, 3>{
                                            "not_provided", "complete", "incomplete"});
        }

        [[nodiscard]] inline std::string_view name(const EquityObservationStatus value) noexcept {
            return enum_name(value, std::array<std::string_view, 2>{"complete", "incomplete"});
        }

        [[nodiscard]] inline std::string_view name(const MetricStatus value) noexcept {
            return enum_name(value, std::array<std::string_view, 5>{
                                            "valid", "incomplete", "insufficient_input",
                                            "not_applicable", "failed"});
        }

        [[nodiscard]] inline std::string_view name(const MetricUnitKind value) noexcept {
            return enum_name(value, std::array<std::string_view, 6>{
                                            "currency", "ratio", "percentage", "count",
                                            "duration", "custom"});
        }

        [[nodiscard]] inline std::string_view name(const MetricScopeKind value) noexcept {
            return enum_name(value, std::array<std::string_view, 4>{
                                            "run", "instrument", "currency", "custom"});
        }

        [[nodiscard]] inline std::string_view name(const EquityComponentKind value) noexcept {
            return enum_name(value, std::array<std::string_view, 2>{"cash", "position"});
        }

        [[nodiscard]] inline std::string_view name(const RunSinkDeliveryStatus value) noexcept {
            return enum_name(value, std::array<std::string_view, 3>{"not_requested", "delivered", "failed"});
        }

        inline void append_money(std::string &output, const Money &amount) {
            output.append("{\"currency_id\":");
            append_integer(output, underlying(amount.currency_id()));
            output.append(",\"scaled_units\":");
            append_integer(output, amount.scaled_units());
            output.append(",\"decimal_places\":");
            append_integer(output, amount.decimal_places());
            output.push_back('}');
        }

        template <typename Value, typename Formatter>
        inline void append_optional(std::string &output, const std::optional<Value> &value,
                                    const Formatter &formatter) {
            if (value) {
                formatter(output, *value);
            } else {
                output.append("null");
            }
        }

        template <typename Identifier>
        inline void append_identifier(std::string &output, const Identifier identifier) {
            append_integer(output, underlying(identifier));
        }

        template <typename Identifier>
        inline void append_optional_identifier(std::string &output,
                                               const std::optional<Identifier> &identifier) {
            append_optional(output, identifier, [](std::string &target, const Identifier value) {
                append_identifier(target, value);
            });
        }

        inline void append_timestamp(std::string &output, const MarketTimestamp timestamp) {
            append_integer(output, timestamp.time_since_epoch().count());
        }

        inline void append_separator(std::string &output, bool &first) {
            if (first) {
                first = false;
            } else {
                output.push_back(',');
            }
        }

        template <typename Range, typename Formatter>
        inline void append_sequence(std::string &output, const Range &values, const Formatter &formatter) {
            output.push_back('[');
            bool first = true;
            for (const auto &value : values) {
                append_separator(output, first);
                formatter(output, value);
            }
            output.push_back(']');
        }

        inline void append_descriptor(std::string &output, const ResultComponentDescriptor &descriptor) {
            output.append("{\"name\":");
            append_string(output, descriptor.name);
            output.append(",\"version\":");
            append_string(output, descriptor.version);
            output.append(",\"configuration\":");
            append_string(output, descriptor.configuration);
            output.push_back('}');
        }

        inline void append_equity(std::string &output, const EquityObservation &observation) {
            output.append("{\"effective_at_ns\":");
            append_integer(output, observation.effective_at.time_since_epoch().count());
            output.append(",\"status\":");
            append_string(output, name(observation.status));
            output.append(",\"reporting_equity\":");
            append_optional(output, observation.reporting_equity, append_money);
            output.append(",\"components\":[");
            bool first = true;
            for (const auto &component : observation.components) {
                append_separator(output, first);
                output.append("{\"kind\":");
                append_string(output, name(component.kind));
                output.append(",\"instrument_id\":");
                append_optional_identifier(output, component.instrument_id);
                output.append(",\"source_currency_id\":");
                append_identifier(output, component.source_currency);
                output.append(",\"source_value\":");
                append_optional(output, component.source_value, append_money);
                output.append(",\"reporting_value\":");
                append_optional(output, component.reporting_value, append_money);
                output.append(",\"diagnostic\":");
                append_string(output, component.diagnostic);
                output.push_back('}');
            }
            output.append("]}");
        }

        inline void append_metric_unit(std::string &output, const MetricUnit &unit) {
            output.append("{\"kind\":");
            append_string(output, name(unit.kind));
            output.append(",\"currency_id\":");
            append_optional_identifier(output, unit.currency);
            output.append(",\"label\":");
            append_string(output, unit.label);
            output.push_back('}');
        }

        inline void append_metric_scope(std::string &output, const MetricScope &scope) {
            output.append("{\"kind\":");
            append_string(output, name(scope.kind));
            output.append(",\"instrument_id\":");
            append_optional_identifier(output, scope.instrument_id);
            output.append(",\"currency_id\":");
            append_optional_identifier(output, scope.currency_id);
            output.append(",\"label\":");
            append_string(output, scope.label);
            output.push_back('}');
        }

        template <typename Value>
        inline void append_metric(std::string &output, const MetricResult<Value> &metric) {
            output.append(R"({"identity":{"name":)");
            append_string(output, metric.identity.name);
            output.append(",\"version\":");
            append_string(output, metric.identity.version);
            output.append("},\"unit\":");
            append_metric_unit(output, metric.unit);
            output.append(",\"scope\":");
            append_metric_scope(output, metric.scope);
            output.append(",\"status\":");
            append_string(output, name(metric.status));
            output.append(",\"value\":");
            append_optional(output, metric.value, RunMetricJsonAdapter<Value>::append);
            output.push_back('}');
        }

    } // namespace result_report_detail

    template <typename Value>
        requires std::integral<Value> && (!std::same_as<Value, bool>)
    struct RunMetricJsonAdapter<Value> {
        static void append(std::string &output, const Value value) {
            result_report_detail::append_integer(output, value);
        }
    };

    template <>
    struct RunMetricJsonAdapter<double> {
        static void append(std::string &output, const double value) {
            result_report_detail::append_number(output, value);
        }
    };

    template <>
    struct RunMetricJsonAdapter<std::string> {
        static void append(std::string &output, const std::string &value) {
            result_report_detail::append_string(output, value);
        }
    };

    template <>
    struct RunMetricJsonAdapter<Money> {
        static void append(std::string &output, const Money &value) {
            result_report_detail::append_money(output, value);
        }
    };

    template <typename Value>
        requires RunMetricJsonSerializable<Value>
    struct RunMetricJsonAdapter<std::vector<Value>> {
        static void append(std::string &output, const std::vector<Value> &values) {
            result_report_detail::append_sequence(output, values, [](std::string &target, const Value &value) {
                RunMetricJsonAdapter<Value>::append(target, value);
            });
        }
    };

    template <typename Value>
        requires RunMetricJsonSerializable<Value>
    struct RunMetricJsonAdapter<MetricResult<Value>> {
        static void append(std::string &output, const MetricResult<Value> &metric) {
            result_report_detail::append_metric(output, metric);
        }
    };

    template <typename... Values>
        requires(RunMetricJsonSerializable<Values> && ...)
    struct RunMetricJsonAdapter<std::tuple<Values...>> {
        static void append(std::string &output, const std::tuple<Values...> &metrics) {
            output.push_back('[');
            bool first = true;
            std::apply([&]<typename... MetricValues>(const MetricValues &...metric) {
                ((result_report_detail::append_separator(output, first),
                  RunMetricJsonAdapter<MetricValues>::append(output, metric)),
                 ...);
            },
                       metrics);
            output.push_back(']');
        }
    };

    /** @brief Serializes one immutable result using schema `orvyquant.single_run_report` v1.
     * @tparam MetricBundle Attached result metric type; custom values need an adapter specialization.
     * @param view Immutable result view whose owner remains alive for the call.
     * @return Deterministic JSON text. Money retains signed units and decimal scale; timestamps are
     *         signed Unix-epoch nanoseconds. Absent values use `null` and are never coerced to zero.
     * @pre Result strings and custom adapter output are valid UTF-8.
     * @throws Exceptions from custom adapters or output allocation propagate to the caller.
     * @note This schema slice summarizes committed facts as counts; the native result retains them.
     */
    template <typename MetricBundle>
        requires RunMetricJsonSerializable<MetricBundle>
    [[nodiscard]] inline std::string run_result_json(const RunResultView<MetricBundle> &view) {
        using namespace result_report_detail;
        std::string output;
        output.reserve(2048);
        output.append(R"({"schema":{"name":"orvyquant.single_run_report","version":1},"run":{"schema_version":)");
        append_integer(output, view.metadata().schema_version);
        output.append(",\"run_id\":");
        append_string(output, view.metadata().run_id);
        output.append(",\"engine_version\":");
        append_string(output, view.metadata().engine_version);
        output.append(",\"simulation_start_ns\":");
        append_timestamp(output, view.metadata().simulation_start);
        output.append(",\"simulation_end_ns\":");
        append_timestamp(output, view.metadata().simulation_end);
        output.append(",\"reporting_currency_id\":");
        append_identifier(output, view.metadata().reporting_currency);
        output.append(",\"strategy\":");
        append_descriptor(output, view.metadata().strategy);
        output.append(",\"observation_schedule\":");
        append_descriptor(output, view.metadata().observation_schedule);
        output.append(",\"policies\":");
        append_sequence(output, view.metadata().policies, append_descriptor);
        output.append(",\"inputs\":[");
        bool first_input = true;
        for (const auto &input : view.metadata().inputs) {
            append_separator(output, first_input);
            output.append("{\"source\":");
            append_descriptor(output, input.source);
            output.append(",\"content_id\":");
            append_string(output, input.content_id);
            output.append(",\"capabilities\":");
            append_sequence(output, input.capabilities, append_string);
            output.push_back('}');
        }
        output.append(R"(]},"outcome":{"completion":)");
        append_string(output, name(view.completion()));
        output.append(",\"finish_hook\":");
        append_string(output, name(view.finish_hook()));
        output.append(",\"capture\":");
        append_string(output, name(view.capture_status()));
        output.append(",\"accounting_capture\":");
        append_string(output, name(view.accounting_capture()));
        output.append(",\"sink_delivery\":");
        append_string(output, name(view.sink_delivery()));
        output.append(",\"failure\":");
        if (view.failure()) {
            output.append("{\"event_index\":");
            append_integer(output, view.failure()->event_index);
            output.append(",\"effective_at_ns\":");
            append_integer(output, view.failure()->effective_at.time_since_epoch().count());
            output.append(",\"callback\":");
            append_string(output, view.failure()->callback);
            output.append(",\"diagnostic\":");
            append_string(output, view.failure()->diagnostic);
            output.push_back('}');
        } else {
            output.append("null");
        }
        output.append(R"(},"equity":{"initial":)");
        append_optional(output, view.initial_equity(), append_equity);
        output.append(",\"observations\":");
        append_sequence(output, view.observations(), append_equity);
        output.append(R"(},"activity":{"accepted_orders":)");
        append_integer(output, view.committed_facts().orders.size());
        output.append(",\"executions\":");
        append_integer(output, view.committed_facts().executions.size());
        output.append(",\"lifecycle_events\":");
        append_integer(output, view.committed_facts().lifecycle_events.size());
        output.append(",\"lifecycle_fee_events\":");
        append_integer(output, view.committed_facts().lifecycle_fees.size());
        output.append(",\"cash_transfers\":");
        append_integer(output, view.committed_facts().cash_transfers.size());
        output.append("},\"metrics\":");
        RunMetricJsonAdapter<MetricBundle>::append(output, view.metrics());
        output.append(",\"diagnostics\":[");
        bool first = true;
        for (const auto &diagnostic : view.diagnostics()) {
            append_separator(output, first);
            output.append("{\"code\":");
            append_string(output, diagnostic.code);
            output.append(",\"message\":");
            append_string(output, diagnostic.message);
            output.append(",\"effective_at_ns\":");
            append_optional(output, diagnostic.effective_at, append_timestamp);
            output.append(",\"instrument_id\":");
            append_optional_identifier(output, diagnostic.instrument_id);
            output.push_back('}');
        }
        output.append("]}");
        return output;
    }

} // namespace orvyquant

#endif
