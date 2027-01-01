#ifndef ORVYQUANT_DOMAIN_RUN_RESULT_REPORT_HPP
#define ORVYQUANT_DOMAIN_RUN_RESULT_REPORT_HPP

#include "orvyquant/domain/headers/results/run_metric_types.hpp"
#include "orvyquant/domain/headers/results/run_result.hpp"

#include <algorithm>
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
#include <type_traits>
#include <variant>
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
            const auto [end, error] = std::to_chars(
                    buffer.data(),
                    std::ranges::next(buffer.data(), static_cast<std::ptrdiff_t>(buffer.size())),
                    value);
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
            const auto [end, error] = std::to_chars(
                    buffer.data(),
                    std::ranges::next(buffer.data(), static_cast<std::ptrdiff_t>(buffer.size())),
                    value, std::chars_format::general);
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

        [[nodiscard]] inline std::string_view name(const RunCaptureIssue value) noexcept {
            return enum_name(value, std::array<std::string_view, 7>{
                                            "none", "schedule_failed", "invalid_observation",
                                            "observation_provider_threw", "invalid_account_snapshot",
                                            "account_provider_threw", "committed_facts_provider_threw"});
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

        [[nodiscard]] inline std::string_view name(const RunSinkIssue value) noexcept {
            return enum_name(value, std::array<std::string_view, 3>{"none", "rejected", "threw"});
        }

        [[nodiscard]] inline std::string_view name(const FinishHookIssue value) noexcept {
            return enum_name(value, std::array<std::string_view, 3>{"none", "standard_exception",
                                                                    "nonstandard_exception"});
        }

        [[nodiscard]] inline std::string_view name(const PositionSide value) noexcept {
            return enum_name(value, std::array<std::string_view, 3>{"flat", "long", "short"});
        }

        [[nodiscard]] inline std::string_view name(const PositionAccountingSourceKind value) noexcept {
            return enum_name(value, std::array<std::string_view, 2>{"execution", "lifecycle"});
        }

        [[nodiscard]] inline std::string_view name(const EquityRateOrientation value) noexcept {
            switch (value) {
            case EquityRateOrientation::Direct:
                return "direct";
            case EquityRateOrientation::Inverse:
                return "inverse";
            default:
                return "unknown";
            }
        }

        [[nodiscard]] inline std::string_view name(const OrderSide value) noexcept {
            return enum_name(value, std::array<std::string_view, 2>{"buy", "sell"});
        }

        [[nodiscard]] inline std::string_view name(const OrderType value) noexcept {
            return enum_name(value, std::array<std::string_view, 4>{"market", "limit", "stop_market", "stop_limit"});
        }

        [[nodiscard]] inline std::string_view name(const OrderStatus value) noexcept {
            constexpr std::array<std::string_view, 10> names{
                    "pending_acceptance", "working", "partially_filled", "filled", "canceled",
                    "rejected", "expired", "triggered", "pending_cancel", "contingent"};
            return enum_name(value, names);
        }

        [[nodiscard]] inline std::string_view name(const OrderClosureReason value) noexcept {
            constexpr std::array<std::string_view, 11> names{
                    "none", "user_request", "corporate_action", "time_in_force", "risk_policy",
                    "venue_policy", "instrument_lifecycle", "run_ended", "oco_group", "replacement",
                    "capital_policy"};
            return enum_name(value, names);
        }

        [[nodiscard]] inline std::string_view name(const TimeInForce value) noexcept {
            return enum_name(value, std::array<std::string_view, 6>{
                                            "unresolved", "good_till_canceled", "good_till_date", "day",
                                            "immediate_or_cancel", "fill_or_kill"});
        }

        [[nodiscard]] inline std::string_view name(const StopTriggerSource value) noexcept {
            return enum_name(value, std::array<std::string_view, 4>{
                                            "trade_price", "executable_quote", "completed_bar_range", "custom"});
        }

        [[nodiscard]] inline std::string_view name(const TrailingOffsetKind value) noexcept {
            return enum_name(value, std::array<std::string_view, 3>{
                                            "none", "absolute_price_units", "percentage"});
        }

        [[nodiscard]] inline std::string_view name(const OrderLifecycleFeeKind value) noexcept {
            return enum_name(value, std::array<std::string_view, 8>{
                                            "accepted", "rejected", "triggered", "cancellation_requested",
                                            "cancellation_effective", "expired", "run_ended", "replaced"});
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

        inline void append_price(std::string &output, const Price price,
                                 const std::optional<PriceScale> scale = std::nullopt) {
            output.append("{\"scaled_units\":");
            append_integer(output, price.scaled_units());
            output.append(",\"decimal_places\":");
            if (scale) {
                append_integer(output, scale->decimal_places());
            } else {
                output.append("null");
            }
            output.push_back('}');
        }

        inline void append_quantity(
                std::string &output, const Quantity quantity,
                const std::optional<std::uint8_t> decimal_places = std::nullopt) {
            output.append("{\"scaled_units\":");
            append_integer(output, quantity.scaled_units());
            output.append(",\"decimal_places\":");
            if (decimal_places) {
                append_integer(output, *decimal_places);
            } else {
                output.append("null");
            }
            output.push_back('}');
        }

        inline void append_bool(std::string &output, const bool value) {
            output.append(value ? "true" : "false");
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

        inline void append_metric_parameter(std::string &output, const MetricParameter &parameter) {
            output.append("{\"name\":");
            append_string(output, parameter.name);
            output.append(",\"value\":");
            append_string(output, parameter.value);
            output.push_back('}');
        }

        inline void append_metric_diagnostic(std::string &output, const MetricDiagnostic &diagnostic) {
            output.append("{\"code\":");
            append_string(output, diagnostic.code);
            output.append(",\"message\":");
            append_string(output, diagnostic.message);
            output.push_back('}');
        }

        inline void append_equity_mark(std::string &output, const EquityMarkEvidence &mark) {
            output.append("{\"source\":");
            append_string(output, mark.source);
            output.append(",\"observed_at_ns\":");
            append_timestamp(output, mark.observed_at);
            output.append(",\"available_at_ns\":");
            append_timestamp(output, mark.available_at);
            output.append(",\"price\":");
            append_price(output, mark.price, mark.price_scale);
            output.push_back('}');
        }

        inline void append_equity_conversion(std::string &output, const EquityConversionEvidence &conversion) {
            output.append("{\"source_instrument_id\":");
            append_identifier(output, conversion.source_instrument_id);
            output.append(",\"route\":");
            append_string(output, conversion.route);
            output.append(",\"base_currency_id\":");
            append_identifier(output, conversion.base_currency);
            output.append(",\"quote_currency_id\":");
            append_identifier(output, conversion.quote_currency);
            output.append(",\"orientation\":");
            append_string(output, name(conversion.orientation));
            output.append(",\"observed_at_ns\":");
            append_timestamp(output, conversion.observed_at);
            output.append(",\"available_at_ns\":");
            append_timestamp(output, conversion.available_at);
            output.append(",\"rate\":");
            append_price(output, conversion.rate, conversion.rate_scale);
            output.push_back('}');
        }

        inline void append_order_submission_id(std::string &output, const OrderSubmissionId id) {
            output.append("{\"sequence\":");
            append_integer(output, id.sequence);
            output.append(",\"submitter_id\":");
            append_identifier(output, id.submitter);
            output.push_back('}');
        }

        inline void append_cancel_request_id(std::string &output, const OrderCancelRequestId id) {
            output.append("{\"sequence\":");
            append_integer(output, id.sequence);
            output.append(",\"submitter_id\":");
            append_identifier(output, id.submitter);
            output.push_back('}');
        }

        inline void append_lifecycle_fee_id(std::string &output, const OrderLifecycleFeeEventId &id) {
            output.append("{\"kind\":");
            append_string(output, name(id.kind));
            output.append(",\"source\":");
            std::visit(
                    [&output]<typename Source>(const Source &source) {
                        if constexpr (std::same_as<Source, OrderSubmissionId>) {
                            output.append(R"({"kind":"submission","id":)");
                            append_order_submission_id(output, source);
                        } else {
                            output.append(R"({"kind":"cancellation","id":)");
                            append_cancel_request_id(output, source);
                        }
                        output.push_back('}');
                    },
                    id.source);
            output.append(",\"order_id\":");
            append_optional_identifier(output, id.order_id);
            output.push_back('}');
        }

        inline void append_fill(std::string &output, const Fill &fill,
                                const std::optional<PriceScale> price_scale,
                                const std::optional<std::uint8_t> quantity_decimal_places) {
            output.append("{\"execution_id\":");
            append_identifier(output, fill.execution_id());
            output.append(",\"order_id\":");
            append_identifier(output, fill.order_id());
            output.append(",\"instrument_id\":");
            append_identifier(output, fill.instrument_id());
            output.append(",\"side\":");
            append_string(output, name(fill.side()));
            output.append(",\"price\":");
            append_price(output, fill.price(), price_scale);
            output.append(",\"quantity\":");
            append_quantity(output, fill.quantity(), quantity_decimal_places);
            output.append(",\"executed_at_ns\":");
            append_timestamp(output, fill.executed_at());
            output.push_back('}');
        }

        inline void append_cash_posting(std::string &output, const CashPosting &posting) {
            output.append("{\"amount\":");
            append_money(output, posting.amount);
            output.append(",\"source\":");
            std::visit(
                    [&output]<typename Source>(const Source &source) {
                        if constexpr (std::same_as<Source, CashTransferId>) {
                            output.append(R"({"kind":"cash_transfer","id":)");
                        } else {
                            output.append(R"({"kind":"execution","id":)");
                        }
                        append_identifier(output, source);
                        output.push_back('}');
                    },
                    posting.source);
            output.append(",\"posting_time_ns\":");
            append_timestamp(output, posting.posting_time);
            output.push_back('}');
        }

        inline void append_fee_posting(std::string &output, const FeePosting &posting) {
            output.append("{\"amount\":");
            append_money(output, posting.amount);
            output.append(",\"posting_time_ns\":");
            append_timestamp(output, posting.posting_time);
            output.append(",\"attribution\":");
            std::visit(
                    [&output]<typename Attribution>(const Attribution &id) {
                        if constexpr (std::same_as<Attribution, OrderId>) {
                            output.append(R"({"kind":"order","id":)");
                            append_identifier(output, id);
                        } else {
                            output.append(R"({"kind":"submission","id":)");
                            append_order_submission_id(output, id);
                        }
                        output.push_back('}');
                    },
                    posting.attribution);
            output.append(",\"category_id\":");
            append_identifier(output, posting.category_id);
            output.push_back('}');
        }

        inline void append_account_snapshot(std::string &output,
                                            const std::optional<RunAccountSnapshot> &snapshot) {
            if (!snapshot) {
                output.append("null");
                return;
            }
            output.append("{\"effective_at_ns\":");
            append_timestamp(output, snapshot->effective_at);
            output.append(",\"cash\":");
            append_sequence(output, snapshot->cash, [](std::string &target, const RunCashBalance &balance) {
                target.append("{\"currency_id\":");
                append_identifier(target, balance.currency_id);
                target.append(",\"amount\":");
                append_money(target, balance.amount);
                target.push_back('}');
            });
            output.append(",\"positions\":");
            append_sequence(output, snapshot->positions, [](std::string &target, const RunPositionBalance &balance) {
                target.append("{\"instrument_id\":");
                append_identifier(target, balance.instrument_id);
                target.append(",\"side\":");
                append_string(target, name(balance.position.side()));
                target.append(",\"quantity\":");
                append_quantity(target, balance.position.quantity(),
                                balance.quantity_decimal_places);
                target.push_back('}');
            });
            output.push_back('}');
        }

        inline void append_order_request(
                std::string &output, const OrderRequest &request,
                const std::optional<PriceScale> price_scale = std::nullopt,
                const std::optional<std::uint8_t> quantity_decimal_places = std::nullopt) {
            const auto validity = request.validity();
            const auto offset = request.trailing_offset();
            output.append("{\"instrument_id\":");
            append_identifier(output, request.instrument_id());
            output.append(",\"side\":");
            append_string(output, name(request.side()));
            output.append(",\"quantity\":");
            append_quantity(output, request.quantity(), quantity_decimal_places);
            output.append(",\"type\":");
            append_string(output, name(request.type()));
            output.append(",\"limit_price\":");
            append_optional(output, request.limit_price(), [&price_scale](std::string &target, const Price value) {
                append_price(target, value, price_scale);
            });
            output.append(",\"stop_price\":");
            append_optional(output, request.stop_price(), [&price_scale](std::string &target, const Price value) {
                append_price(target, value, price_scale);
            });
            output.append(",\"stop_trigger_source\":");
            append_optional(output, request.stop_trigger_source(), [](std::string &target, const StopTriggerSource source) {
                append_string(target, name(source));
            });
            output.append(R"(,"trailing_offset":{"kind":)");
            append_string(output, name(offset.kind()));
            output.append(",\"numerator\":");
            append_integer(output, offset.numerator());
            output.append(",\"denominator\":");
            append_integer(output, offset.denominator());
            output.append("},\"time_in_force\":");
            append_string(output, name(validity.time_in_force()));
            output.append(",\"expires_at_ns\":");
            append_optional(output, request.expires_at(), append_timestamp);
            output.append(",\"reduce_only\":");
            append_bool(output, request.reduce_only());
            output.push_back('}');
        }

        inline void append_trigger_evidence(std::string &output,
                                            const std::optional<StopTriggerEvidence> &evidence,
                                            const std::optional<PriceScale> price_scale) {
            if (!evidence) {
                output.append("null");
                return;
            }
            output.append("{\"triggered_at_ns\":");
            append_timestamp(output, evidence->triggered_at);
            output.append(",\"observed_price\":");
            append_price(output, evidence->observed_price, price_scale);
            output.append(",\"trigger_level\":");
            append_price(output, evidence->trigger_level, price_scale);
            output.append(",\"source\":");
            append_string(output, name(evidence->source));
            output.push_back('}');
        }

        inline void append_working_order(
                std::string &output, const WorkingOrder &order,
                const std::optional<PriceScale> price_scale = std::nullopt,
                const std::optional<std::uint8_t> quantity_decimal_places = std::nullopt) {
            output.append("{\"id\":");
            append_identifier(output, order.id());
            output.append(",\"request\":");
            append_order_request(output, order.request(), price_scale, quantity_decimal_places);
            output.append(",\"status\":");
            append_string(output, name(order.status()));
            output.append(",\"closure_reason\":");
            append_string(output, name(order.closure_reason()));
            output.append(",\"triggered\":");
            append_bool(output, order.is_triggered());
            output.append(",\"trigger_evidence\":");
            append_trigger_evidence(output, order.trigger_evidence(), price_scale);
            output.append(",\"trailing_reference_price\":");
            append_optional(output, order.trailing_reference_price(), [&price_scale](std::string &target, const Price value) {
                append_price(target, value, price_scale);
            });
            output.append(",\"filled_quantity\":");
            append_quantity(output, order.filled_quantity(), quantity_decimal_places);
            output.append(",\"open_quantity\":");
            append_quantity(output, order.open_quantity(), quantity_decimal_places);
            output.push_back('}');
        }

        inline void append_order_record(std::string &output, const RunOrderRecord &record) {
            output.append("{\"submission_id\":");
            append_order_submission_id(output, record.submission_id);
            output.append(",\"order\":");
            append_working_order(output, record.order, record.price_scale,
                                 record.quantity_decimal_places);
            output.push_back('}');
        }

        inline void append_execution_record(std::string &output, const RunExecutionRecord &record) {
            output.append("{\"fill\":");
            append_fill(output, record.fill, record.price_scale,
                        record.quantity_decimal_places);
            output.append(",\"accounting_sequence\":");
            append_integer(output, record.accounting_sequence);
            output.append(",\"cash_posting\":");
            append_cash_posting(output, record.cash_posting);
            output.append(",\"fees\":");
            append_sequence(output, record.fees, append_fee_posting);
            output.push_back('}');
        }

        inline void append_lifecycle_fee_record(std::string &output,
                                                const RunLifecycleFeeRecord &record) {
            output.append("{\"id\":");
            append_lifecycle_fee_id(output, record.id);
            output.append(",\"effective_at_ns\":");
            append_timestamp(output, record.effective_at);
            output.append(",\"fees\":");
            append_sequence(output, record.fees, append_fee_posting);
            output.push_back('}');
        }

        inline void append_lifecycle_key(std::string &output, const LifecycleEventKey &key) {
            output.append("{\"source_namespace\":");
            append_string(output, key.source_namespace);
            output.append(",\"source\":");
            append_string(output, key.source);
            output.append(",\"event_id\":");
            append_string(output, key.event_id);
            output.append(",\"revision\":");
            append_integer(output, key.revision);
            output.push_back('}');
        }

        inline void append_lifecycle_signed_quantity(std::string &output,
                                                     const LifecycleSignedQuantity &quantity) {
            output.append("{\"scaled_units\":");
            append_integer(output, quantity.scaled_units);
            output.append(",\"decimal_places\":");
            append_integer(output, quantity.decimal_places);
            output.append(",\"negative\":");
            append_bool(output, quantity.negative);
            output.push_back('}');
        }

        inline void append_lifecycle_leg(std::string &output, const LifecycleSettlementLeg &leg) {
            std::visit(
                    [&output]<typename Leg>(const Leg &value) {
                        if constexpr (std::same_as<Leg, LifecycleAssetLeg>) {
                            output.append(R"({"kind":"asset","instrument_id":)");
                            append_identifier(output, value.instrument_id);
                            output.append(",\"quantity\":");
                            append_lifecycle_signed_quantity(output, value.quantity);
                        } else {
                            output.append(R"({"kind":"cash","amount":)");
                            append_money(output, value.amount);
                        }
                        output.push_back('}');
                    },
                    leg);
        }

        inline void append_lifecycle_legs(std::string &output,
                                          const std::vector<LifecycleSettlementLeg> &legs) {
            append_sequence(output, legs, append_lifecycle_leg);
        }

        inline void append_lifecycle_cash_leg(std::string &output, const LifecycleCashLeg &leg) {
            append_money(output, leg.amount);
        }

        inline void append_lifecycle_cash_legs(std::string &output,
                                               const std::vector<LifecycleCashLeg> &legs) {
            append_sequence(output, legs, append_lifecycle_cash_leg);
        }

        inline std::string_view lifecycle_payload_name(const InstrumentLifecyclePayload &payload) {
            // Keep this schema-v1 table in the same order as InstrumentLifecyclePayload.
            static constexpr std::array<std::string_view, 15> names{
                    "stock_split", "cash_distribution_entitlement", "cash_distribution_payment",
                    "futures_settlement", "physical_delivery_cutoff", "option_exercise",
                    "option_assignment", "option_expiration", "obligation_settlement",
                    "fx_deliverable_spot_trade", "fx_tom_next_rollover", "fx_ndf_fixing",
                    "fx_ndf_settlement", "lifecycle_cancellation", "custom"};
            static_assert(names.size() == std::variant_size_v<InstrumentLifecyclePayload>);
            return names.at(payload.index());
        }

        inline void append_lifecycle_payload(std::string &output,
                                             const InstrumentLifecyclePayload &payload) {
            output.append("{\"kind\":");
            append_string(output, lifecycle_payload_name(payload));
            output.append(",\"data\":");
            std::visit(
                    [&output]<typename Payload>(const Payload &value) {
                        output.push_back('{');
                        if constexpr (std::same_as<Payload, StockSplitEvent>) {
                            output.append(R"("new_units_numerator":)");
                            append_integer(output, value.new_units_numerator);
                            output.append(",\"old_units_denominator\":");
                            append_integer(output, value.old_units_denominator);
                            output.append(",\"cash_in_lieu_price_per_whole_unit\":");
                            append_optional(output, value.cash_in_lieu_price_per_whole_unit, append_money);
                            output.append(",\"cash_in_lieu_rounding\":");
                            append_string(output, enum_name(value.cash_in_lieu_rounding,
                                                            std::array<std::string_view, 4>{"toward_zero", "away_from_zero", "half_up", "half_even"}));
                        } else if constexpr (std::same_as<Payload, CashDistributionEntitlementEvent>) {
                            output.append(R"("eligible_position":)");
                            append_lifecycle_signed_quantity(output, value.eligible_position);
                            output.append(",\"amount_per_whole_unit\":");
                            append_money(output, value.amount_per_whole_unit);
                            output.append(",\"quantity_decimal_places\":");
                            append_integer(output, value.quantity_decimal_places);
                            output.append(",\"ex_at_ns\":");
                            append_timestamp(output, value.ex_at);
                            output.append(",\"record_at_ns\":");
                            append_timestamp(output, value.record_at);
                            output.append(",\"payable_at_ns\":");
                            append_timestamp(output, value.payable_at);
                            output.append(",\"rounding\":");
                            append_string(output, enum_name(value.rounding,
                                                            std::array<std::string_view, 4>{"toward_zero", "away_from_zero", "half_up", "half_even"}));
                        } else if constexpr (std::same_as<Payload, CashDistributionPaymentEvent>) {
                            output.append(R"("entitlement":)");
                            append_lifecycle_key(output, value.entitlement);
                        } else if constexpr (std::same_as<Payload, FuturesSettlementEvent>) {
                            output.append(R"("official_settlement":)");
                            append_price(output, value.official_settlement);
                            output.append(",\"final_settlement\":");
                            append_bool(output, value.final_settlement);
                            output.append(",\"authoritative_variation\":");
                            append_optional(output, value.authoritative_variation, append_money);
                        } else if constexpr (std::same_as<Payload, PhysicalDeliveryCutoffEvent>) {
                            output.append(R"("cutoff_at_ns":)");
                            append_timestamp(output, value.cutoff_at);
                        } else if constexpr (std::same_as<Payload, OptionExerciseEvent> ||
                                             std::same_as<Payload, OptionAssignmentEvent>) {
                            output.append(R"("contracts":)");
                            append_quantity(output, value.contracts);
                            output.append(",\"settlement_at_ns\":");
                            append_timestamp(output, value.settlement_at);
                            output.append(",\"due_legs\":");
                            append_lifecycle_legs(output, value.due_legs);
                        } else if constexpr (std::same_as<Payload, OptionExpirationEvent>) {
                            output.append(R"("outcome":)");
                            append_string(output, enum_name(value.outcome,
                                                            std::array<std::string_view, 5>{"worthless", "exercised", "assigned", "cash_settled", "unresolved"}));
                            output.append(",\"contracts\":");
                            append_quantity(output, value.contracts);
                            output.append(",\"settlement_at_ns\":");
                            append_timestamp(output, value.settlement_at);
                            output.append(",\"due_legs\":");
                            append_lifecycle_legs(output, value.due_legs);
                        } else if constexpr (std::same_as<Payload, LifecycleObligationSettlementEvent>) {
                            output.append(R"("obligation":)");
                            append_lifecycle_key(output, value.obligation);
                        } else if constexpr (std::same_as<Payload, FxDeliverableSpotTradeEvent>) {
                            output.append(R"("execution_id":)");
                            append_identifier(output, value.execution_id);
                            output.append(",\"value_at_ns\":");
                            append_timestamp(output, value.value_at);
                            output.append(",\"legs\":");
                            append_lifecycle_cash_legs(output, value.legs);
                        } else if constexpr (std::same_as<Payload, FxTomNextRolloverEvent>) {
                            output.append(R"("obligation":)");
                            append_lifecycle_key(output, value.obligation);
                            output.append(",\"previous_value_date_ns\":");
                            append_timestamp(output, value.previous_value_date);
                            output.append(",\"next_value_date_ns\":");
                            append_timestamp(output, value.next_value_date);
                            output.append(",\"adjustment_legs\":");
                            append_lifecycle_cash_legs(output, value.adjustment_legs);
                        } else if constexpr (std::same_as<Payload, FxNdfFixingEvent>) {
                            output.append(R"("fixing_rate":)");
                            append_price(output, value.fixing_rate);
                            output.append(",\"fixing_at_ns\":");
                            append_timestamp(output, value.fixing_at);
                        } else if constexpr (std::same_as<Payload, FxNdfSettlementEvent>) {
                            output.append(R"("authoritative_amount":)");
                            append_optional(output, value.authoritative_amount, append_money);
                            output.append(",\"fixing\":");
                            append_lifecycle_key(output, value.fixing);
                        } else if constexpr (std::same_as<Payload, LifecycleCancellationEvent>) {
                            output.append(R"("target":)");
                            append_lifecycle_key(output, value.target);
                        } else {
                            static_assert(std::same_as<Payload, CustomLifecycleEvent>);
                            output.append(R"("family_key":)");
                            append_string(output, value.family_key);
                            output.append(",\"normalized_payload\":");
                            append_string(output, value.normalized_payload);
                        }
                        output.push_back('}');
                    },
                    payload);
            output.push_back('}');
        }

        inline void append_lifecycle_event(std::string &output, const InstrumentLifecycleEvent &event) {
            output.append("{\"key\":");
            append_lifecycle_key(output, event.envelope.key);
            output.append(",\"terms_instrument_id\":");
            append_identifier(output, event.envelope.terms_instrument_id);
            output.append(",\"revision_action\":");
            append_string(output, enum_name(event.envelope.action,
                                            std::array<std::string_view, 4>{"original", "correction", "cancellation", "superseding"}));
            output.append(",\"affected_instruments\":");
            append_sequence(output, event.envelope.affected_instruments,
                            [](std::string &target, const InstrumentId id) {
                                append_identifier(target, id);
                            });
            output.append(",\"known_at_ns\":");
            append_timestamp(output, event.envelope.known_at);
            output.append(",\"effective_at_ns\":");
            append_timestamp(output, event.envelope.effective_at);
            output.append(",\"supersedes\":");
            append_optional(output, event.envelope.supersedes, append_lifecycle_key);
            output.append(",\"payload\":");
            append_lifecycle_payload(output, event.payload);
            output.push_back('}');
        }

        inline void append_lifecycle_position_adjustment(std::string &output,
                                                         const LifecyclePositionAdjustment &adjustment) {
            output.append("{\"instrument_id\":");
            append_identifier(output, adjustment.instrument_id);
            output.append(",\"direction\":");
            append_string(output, name(adjustment.direction));
            output.append(",\"quantity\":");
            append_quantity(output, adjustment.quantity);
            output.push_back('}');
        }

        inline void append_lifecycle_cash_adjustment(std::string &output,
                                                     const LifecycleCashAdjustment &adjustment) {
            append_money(output, adjustment.amount);
        }

        inline void append_receivable_mutation(std::string &output,
                                               const LifecycleReceivableMutation &mutation) {
            std::visit(
                    [&output]<typename Mutation>(const Mutation &value) {
                        output.push_back('{');
                        if constexpr (std::same_as<Mutation, CreateLifecycleReceivable>) {
                            output.append(R"("kind":"create","id":)");
                            append_lifecycle_key(output, value.id);
                            output.append(",\"amount\":");
                            append_money(output, value.amount);
                            output.append(",\"due_at_ns\":");
                            append_timestamp(output, value.due_at);
                        } else if constexpr (std::same_as<Mutation, AdjustLifecycleReceivable>) {
                            output.append(R"("kind":"adjust","id":)");
                            append_lifecycle_key(output, value.id);
                            output.append(",\"delta\":");
                            append_money(output, value.delta);
                        } else {
                            output.append(std::same_as<Mutation, CancelLifecycleReceivable>
                                                  ? R"("kind":"cancel","id":)"
                                                  : R"("kind":"pay","id":)");
                            append_lifecycle_key(output, value.id);
                        }
                        output.push_back('}');
                    },
                    mutation);
        }

        inline void append_due_obligation(std::string &output, const LifecycleDueObligation &obligation) {
            output.append("{\"due_at_ns\":");
            append_timestamp(output, obligation.due_at);
            output.append(",\"legs\":");
            append_lifecycle_legs(output, obligation.legs);
            output.push_back('}');
        }

        inline void append_due_obligation(std::string &output, const MarketTimestamp due_at,
                                          const std::vector<LifecycleSettlementLeg> &legs) {
            output.append("{\"due_at_ns\":");
            append_timestamp(output, due_at);
            output.append(",\"legs\":");
            append_lifecycle_legs(output, legs);
            output.push_back('}');
        }

        inline void append_obligation_mutation(std::string &output,
                                               const LifecycleObligationMutation &mutation) {
            std::visit(
                    [&output]<typename Mutation>(const Mutation &value) {
                        output.push_back('{');
                        if constexpr (std::same_as<Mutation, CreateLifecycleObligation>) {
                            output.append(R"("kind":"create","id":)");
                            append_lifecycle_key(output, value.id);
                            output.append(",\"balance\":");
                            append_due_obligation(output, value.due_at, value.legs);
                        } else if constexpr (std::same_as<Mutation, SettleLifecycleObligation>) {
                            output.append(R"("kind":"settle","id":)");
                            append_lifecycle_key(output, value.id);
                        } else if constexpr (std::same_as<Mutation, RollLifecycleObligation>) {
                            output.append(R"("kind":"roll","id":)");
                            append_lifecycle_key(output, value.id);
                            output.append(",\"previous_due_at_ns\":");
                            append_timestamp(output, value.previous_due_at);
                            output.append(",\"next_due_at_ns\":");
                            append_timestamp(output, value.next_due_at);
                        } else {
                            output.append(R"("kind":"amend","id":)");
                            append_lifecycle_key(output, value.id);
                            output.append(",\"expected_due_at_ns\":");
                            append_timestamp(output, value.expected_due_at);
                            output.append(",\"replacement\":");
                            append_optional(output, value.replacement,
                                            [](std::string &target,
                                               const LifecycleDueObligation &replacement) {
                                                append_due_obligation(target, replacement);
                                            });
                        }
                        output.push_back('}');
                    },
                    mutation);
        }

        inline void append_lifecycle_plan(std::string &output, const LifecyclePostingPlan &plan) {
            output.append("{\"positions\":");
            append_sequence(output, plan.positions, append_lifecycle_position_adjustment);
            output.append(",\"cash\":");
            append_sequence(output, plan.cash, append_lifecycle_cash_adjustment);
            output.append(",\"receivables\":");
            append_sequence(output, plan.receivables, append_receivable_mutation);
            output.append(",\"obligations\":");
            append_sequence(output, plan.obligations, append_obligation_mutation);
            output.push_back('}');
        }

        inline void append_lifecycle_record(std::string &output, const RunLifecycleRecord &record) {
            output.append("{\"event\":");
            append_lifecycle_event(output, record.event);
            output.append(",\"accounting_sequence\":");
            append_integer(output, record.accounting_sequence);
            output.append(",\"applied_at_ns\":");
            append_timestamp(output, record.applied_at);
            output.append(",\"plan\":");
            append_lifecycle_plan(output, record.plan);
            output.push_back('}');
        }

        inline void append_position_state(std::string &output, const Position &position,
                                          const std::optional<std::uint8_t> quantity_decimal_places) {
            output.append("{\"side\":");
            append_string(output, name(position.side()));
            output.append(",\"quantity\":");
            append_quantity(output, position.quantity(), quantity_decimal_places);
            output.push_back('}');
        }

        inline void append_position_transition(std::string &output,
                                               const RunPositionTransition &transition) {
            output.append("{\"accounting_sequence\":");
            append_integer(output, transition.accounting_sequence);
            output.append(",\"source_kind\":");
            append_string(output, name(transition.source_kind));
            output.append(",\"instrument_id\":");
            append_identifier(output, transition.instrument_id);
            output.append(",\"before\":");
            append_position_state(output, transition.before, transition.quantity_decimal_places);
            output.append(",\"after\":");
            append_position_state(output, transition.after, transition.quantity_decimal_places);
            output.append(",\"effective_at_ns\":");
            append_timestamp(output, transition.effective_at);
            output.append(",\"applied_at_ns\":");
            append_timestamp(output, transition.applied_at);
            output.push_back('}');
        }

        inline void append_outstanding_receivable(std::string &output,
                                                  const RunOutstandingReceivable &receivable) {
            output.append("{\"id\":");
            append_lifecycle_key(output, receivable.id);
            output.append(",\"amount\":");
            append_money(output, receivable.balance.amount);
            output.append(",\"due_at_ns\":");
            append_timestamp(output, receivable.balance.due_at);
            output.push_back('}');
        }

        inline void append_outstanding_obligation(std::string &output,
                                                  const RunOutstandingObligation &obligation) {
            output.append("{\"id\":");
            append_lifecycle_key(output, obligation.id);
            output.append(",\"balance\":");
            append_due_obligation(output, obligation.balance);
            output.push_back('}');
        }

        inline void append_common_accounting_facts(std::string &output,
                                                   const RunCommittedFacts &facts) {
            output.append("{\"orders\":");
            append_sequence(output, facts.orders, append_order_record);
            output.append(",\"executions\":");
            append_sequence(output, facts.executions, append_execution_record);
            output.append(",\"lifecycle_fees\":");
            append_sequence(output, facts.lifecycle_fees, append_lifecycle_fee_record);
            output.append(",\"cash_transfers\":");
            append_sequence(output, facts.cash_transfers, append_cash_posting);
            output.append(",\"lifecycle_events\":");
            append_sequence(output, facts.lifecycle_events, append_lifecycle_record);
            output.append(",\"position_transitions\":");
            append_sequence(output, facts.position_transitions, append_position_transition);
            output.append(",\"open_receivables\":");
            append_sequence(output, facts.open_receivables, append_outstanding_receivable);
            output.append(",\"open_obligations\":");
            append_sequence(output, facts.open_obligations, append_outstanding_obligation);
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
                output.append(",\"mark\":");
                append_optional(output, component.mark, append_equity_mark);
                output.append(",\"conversion\":");
                append_optional(output, component.conversion, append_equity_conversion);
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
            output.append(",\"parameters\":");
            append_sequence(output, metric.parameters, append_metric_parameter);
            output.append(",\"diagnostics\":");
            append_sequence(output, metric.diagnostics, append_metric_diagnostic);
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

    template <>
    struct RunMetricJsonAdapter<DrawdownSummary> {
        static void append(std::string &output, const DrawdownSummary &value) {
            output.append("{\"maximum_amount\":");
            result_report_detail::append_money(output, value.maximum_amount);
            output.append(",\"maximum_percent\":");
            result_report_detail::append_optional(output, value.maximum_percent,
                                                  result_report_detail::append_number);
            output.append(",\"peak_at_ns\":");
            result_report_detail::append_timestamp(output, value.peak_at);
            output.append(",\"trough_at_ns\":");
            result_report_detail::append_timestamp(output, value.trough_at);
            output.append(",\"recovered_at_ns\":");
            result_report_detail::append_optional(output, value.recovered_at,
                                                  result_report_detail::append_timestamp);
            output.append(",\"duration_ns\":");
            result_report_detail::append_integer(output, value.duration.count());
            output.append(",\"longest_duration_ns\":");
            result_report_detail::append_integer(output, value.longest_duration.count());
            output.append(",\"has_drawdown\":");
            result_report_detail::append_bool(output, value.has_drawdown);
            output.push_back('}');
        }
    };

    template <>
    struct RunMetricJsonAdapter<RunCashChange> {
        static void append(std::string &output, const RunCashChange &value) {
            output.append("{\"currency_id\":");
            result_report_detail::append_identifier(output, value.currency_id);
            output.append(",\"opening\":");
            result_report_detail::append_money(output, value.opening);
            output.append(",\"ending\":");
            result_report_detail::append_money(output, value.ending);
            output.append(",\"change\":");
            result_report_detail::append_money(output, value.change);
            output.push_back('}');
        }
    };

    template <>
    struct RunMetricJsonAdapter<RunCurrencyPnl> {
        static void append(std::string &output, const RunCurrencyPnl &value) {
            output.append("{\"source_currency_id\":");
            result_report_detail::append_identifier(output, value.source_currency);
            output.append(",\"reporting_change\":");
            result_report_detail::append_money(output, value.reporting_change);
            output.push_back('}');
        }
    };

    template <>
    struct RunMetricJsonAdapter<RunFeeByCurrency> {
        static void append(std::string &output, const RunFeeByCurrency &value) {
            output.append("{\"currency_id\":");
            result_report_detail::append_identifier(output, value.currency_id);
            output.append(",\"net_amount\":");
            result_report_detail::append_money(output, value.net_amount);
            output.push_back('}');
        }
    };

    template <>
    struct RunMetricJsonAdapter<RunActivitySummary> {
        static void append(std::string &output, const RunActivitySummary &value) {
            output.append("{\"accepted_orders\":");
            result_report_detail::append_integer(output, value.accepted_orders);
            output.append(",\"executions\":");
            result_report_detail::append_integer(output, value.executions);
            output.append(",\"position_changes\":");
            result_report_detail::append_integer(output, value.position_changes);
            output.append(",\"execution_fee_postings\":");
            result_report_detail::append_integer(output, value.execution_fee_postings);
            output.append(",\"lifecycle_fee_postings\":");
            result_report_detail::append_integer(output, value.lifecycle_fee_postings);
            output.append(",\"lifecycle_events\":");
            result_report_detail::append_integer(output, value.lifecycle_events);
            output.append(",\"cash_transfers\":");
            result_report_detail::append_integer(output, value.cash_transfers);
            output.push_back('}');
        }
    };

    template <>
    struct RunMetricJsonAdapter<RunCompletenessSummary> {
        static void append(std::string &output, const RunCompletenessSummary &value) {
            output.append("{\"completion\":");
            result_report_detail::append_string(output, result_report_detail::name(value.completion));
            output.append(",\"capture\":");
            result_report_detail::append_string(output, result_report_detail::name(value.capture));
            output.append(",\"accounting_capture\":");
            result_report_detail::append_string(output, result_report_detail::name(value.accounting));
            output.append(",\"observations\":");
            result_report_detail::append_integer(output, value.observations);
            output.append(",\"incomplete_observations\":");
            result_report_detail::append_integer(output, value.incomplete_observations);
            output.append(",\"diagnostics\":");
            result_report_detail::append_integer(output, value.diagnostics);
            output.append(",\"opening_observation_present\":");
            result_report_detail::append_bool(output, value.opening_observation_present);
            output.append(",\"opening_observation_complete\":");
            result_report_detail::append_bool(output, value.opening_observation_complete);
            output.push_back('}');
        }
    };

    template <>
    struct RunMetricJsonAdapter<BuiltInRunMetrics> {
        static void append(std::string &output, const BuiltInRunMetrics &value) {
            output.append("{\"starting_equity\":");
            result_report_detail::append_metric(output, value.starting_equity);
            output.append(",\"ending_equity\":");
            result_report_detail::append_metric(output, value.ending_equity);
            output.append(",\"equity_change\":");
            result_report_detail::append_metric(output, value.equity_change);
            output.append(",\"net_pnl\":");
            result_report_detail::append_metric(output, value.net_pnl);
            output.append(",\"cumulative_return\":");
            result_report_detail::append_metric(output, value.cumulative_return);
            output.append(",\"drawdown\":");
            result_report_detail::append_metric(output, value.drawdown);
            output.append(",\"periodic_volatility\":");
            result_report_detail::append_metric(output, value.periodic_volatility);
            output.append(",\"periodic_sharpe\":");
            result_report_detail::append_metric(output, value.periodic_sharpe);
            output.append(",\"periodic_sortino\":");
            result_report_detail::append_metric(output, value.periodic_sortino);
            output.append(",\"cash_by_currency\":");
            result_report_detail::append_metric(output, value.cash_by_currency);
            output.append(",\"pnl_by_source_currency\":");
            result_report_detail::append_metric(output, value.pnl_by_source_currency);
            output.append(",\"fees_by_currency\":");
            result_report_detail::append_metric(output, value.fees_by_currency);
            output.append(",\"activity\":");
            result_report_detail::append_metric(output, value.activity);
            output.append(",\"completeness\":");
            result_report_detail::append_metric(output, value.completeness);
            output.push_back('}');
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
     * @note The schema remains subject to completion of the reporting detail slice.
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
        output.append(",\"finish_hook_issue\":");
        append_string(output, name(view.finish_hook_issue()));
        output.append(",\"capture\":");
        append_string(output, name(view.capture_status()));
        output.append(",\"capture_issue\":");
        append_string(output, name(view.capture_issue()));
        output.append(",\"accounting_capture\":");
        append_string(output, name(view.accounting_capture()));
        output.append(",\"sink_delivery\":");
        append_string(output, name(view.sink_delivery()));
        output.append(",\"sink_issue\":");
        append_string(output, name(view.sink_issue()));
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
        output.append(R"(},"accounting":{"initial_account":)");
        append_account_snapshot(output, view.initial_account());
        output.append(",\"final_account\":");
        append_account_snapshot(output, view.final_account());
        output.append(",\"facts\":");
        append_common_accounting_facts(output, view.committed_facts());
        output.append(R"(},"activity":{"accepted_orders":)");
        append_integer(output, view.committed_facts().orders.size());
        output.append(",\"executions\":");
        append_integer(output, view.committed_facts().executions.size());
        output.append(",\"position_transitions\":");
        append_integer(output, view.committed_facts().position_transitions.size());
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

    namespace result_report_detail {

        template <typename Value>
        inline void append_terminal_metric(std::string &output, const MetricResult<Value> &metric) {
            output.append("  - ");
            append_string(output, metric.identity.name);
            output.append(" v");
            append_string(output, metric.identity.version);
            output.append(" [");
            append_string(output, name(metric.status));
            output.append("] = ");
            append_optional(output, metric.value, RunMetricJsonAdapter<Value>::append);
            output.push_back('\n');
            for (const auto &parameter : metric.parameters) {
                output.append("      ");
                append_string(output, parameter.name);
                output.push_back('=');
                append_string(output, parameter.value);
                output.push_back('\n');
            }
            for (const auto &diagnostic : metric.diagnostics) {
                output.append("      diagnostic ");
                append_string(output, diagnostic.code);
                output.append(": ");
                append_string(output, diagnostic.message);
                output.push_back('\n');
            }
        }

        inline void append_terminal_metrics(std::string &output, const BuiltInRunMetrics &metrics) {
            append_terminal_metric(output, metrics.starting_equity);
            append_terminal_metric(output, metrics.ending_equity);
            append_terminal_metric(output, metrics.equity_change);
            append_terminal_metric(output, metrics.net_pnl);
            append_terminal_metric(output, metrics.cumulative_return);
            append_terminal_metric(output, metrics.drawdown);
            append_terminal_metric(output, metrics.periodic_volatility);
            append_terminal_metric(output, metrics.periodic_sharpe);
            append_terminal_metric(output, metrics.periodic_sortino);
            append_terminal_metric(output, metrics.cash_by_currency);
            append_terminal_metric(output, metrics.pnl_by_source_currency);
            append_terminal_metric(output, metrics.fees_by_currency);
            append_terminal_metric(output, metrics.activity);
            append_terminal_metric(output, metrics.completeness);
        }

        template <typename... Values>
        inline void append_terminal_metrics(std::string &output, const std::tuple<Values...> &metrics) {
            std::apply([&output](const auto &...metric) {
                (append_terminal_metric(output, metric), ...);
            },
                       metrics);
        }

        template <typename Bundle>
        inline void append_terminal_metrics(std::string &output, const Bundle &metrics) {
            output.append("  - custom metric bundle: ");
            RunMetricJsonAdapter<Bundle>::append(output, metrics);
            output.push_back('\n');
        }

        inline void append_terminal_account(std::string &output, const std::string_view label,
                                            const std::optional<RunAccountSnapshot> &account) {
            if (!account) {
                output.append("  ");
                append_string(output, label);
                output.append(": unavailable\n");
                return;
            }
            output.append("  ");
            append_string(output, label);
            output.append(" at ns=");
            append_integer(output, account->effective_at.time_since_epoch().count());
            output.push_back('\n');
            for (const auto &cash : account->cash) {
                output.append("    cash currency=");
                append_integer(output, underlying(cash.currency_id));
                output.append(" amount=");
                append_money(output, cash.amount);
                output.push_back('\n');
            }
            for (const auto &position : account->positions) {
                output.append("    position instrument=");
                append_integer(output, underlying(position.instrument_id));
                output.append(" side=");
                append_string(output, name(position.position.side()));
                output.append(" quantity=");
                append_quantity(output, position.position.quantity(),
                                position.quantity_decimal_places);
                output.push_back('\n');
            }
        }

    } // namespace result_report_detail

    /** @brief Renders a concise text summary from one immutable canonical result.
     * @tparam MetricBundle Attached built-in or custom typed metric bundle.
     * @param view Borrowed immutable result; its owner must outlive the call.
     * @return A deterministic terminal-oriented report without recalculating metrics.
     * @throws Exceptions from a custom metric adapter or output allocation propagate.
     */
    template <typename MetricBundle>
        requires RunMetricJsonSerializable<MetricBundle>
    [[nodiscard]] inline std::string run_result_terminal_summary(const RunResultView<MetricBundle> &view) {
        using namespace result_report_detail;
        std::string output;
        output.append("OrvyQuant single-run result\nrun: ");
        append_string(output, view.metadata().run_id);
        output.append("\nstrategy: ");
        append_string(output, view.metadata().strategy.name);
        output.append(" v");
        append_string(output, view.metadata().strategy.version);
        output.append("\ninterval_ns: [");
        append_timestamp(output, view.metadata().simulation_start);
        output.append(", ");
        append_timestamp(output, view.metadata().simulation_end);
        output.append("]\noutcome: ");
        append_string(output, name(view.completion()));
        output.append("\nfinish_hook: ");
        append_string(output, name(view.finish_hook()));
        output.append(" (issue: ");
        append_string(output, name(view.finish_hook_issue()));
        output.push_back(')');
        output.append("\ncapture: ");
        append_string(output, name(view.capture_status()));
        output.append(" (issue: ");
        append_string(output, name(view.capture_issue()));
        output.push_back(')');
        output.append("\naccounting_capture: ");
        append_string(output, name(view.accounting_capture()));
        output.append("\ninputs: ");
        append_integer(output, view.metadata().inputs.size());
        output.append("\nobservation_schedule: ");
        append_descriptor(output, view.metadata().observation_schedule);
        output.append("\npolicies: ");
        append_integer(output, view.metadata().policies.size());
        for (const auto &policy : view.metadata().policies) {
            output.append("\n  ");
            append_descriptor(output, policy);
        }
        for (const auto &input : view.metadata().inputs) {
            output.append("\ninput: ");
            append_descriptor(output, input.source);
            output.append(" content_id=");
            append_string(output, input.content_id);
            output.append(" capabilities=");
            append_sequence(output, input.capabilities, [](std::string &target, const std::string &capability) {
                append_string(target, capability);
            });
        }
        output.append("\nequity observations: ");
        append_integer(output, view.observations().size());
        const auto incomplete = std::ranges::count_if(view.observations(), [](const EquityObservation &sample) {
            return sample.status == EquityObservationStatus::Incomplete;
        });
        output.append(" (incomplete: ");
        append_integer(output, incomplete);
        output.append("\nopening_equity: ");
        append_optional(output, view.initial_equity(), append_equity);
        output.append("\nlast_observation: ");
        if (view.observations().empty()) {
            output.append("unavailable");
        } else {
            append_equity(output, view.observations().back());
        }
        output.append(")\nactivity: orders=");
        append_integer(output, view.committed_facts().orders.size());
        output.append(", executions=");
        append_integer(output, view.committed_facts().executions.size());
        output.append(", execution_fee_events=");
        auto execution_fees = std::size_t{};
        auto fee_count_overflow = false;
        for (const auto &record : view.committed_facts().executions) {
            if (record.fees.size() > std::numeric_limits<std::size_t>::max() - execution_fees) {
                fee_count_overflow = true;
                break;
            }
            execution_fees += record.fees.size();
        }
        if (fee_count_overflow) {
            output.append("overflow");
        } else {
            append_integer(output, execution_fees);
        }
        output.append(", lifecycle_fee_events=");
        append_integer(output, view.committed_facts().lifecycle_fees.size());
        output.append(", lifecycle_events=");
        append_integer(output, view.committed_facts().lifecycle_events.size());
        output.append(", cash_transfers=");
        append_integer(output, view.committed_facts().cash_transfers.size());
        output.append("\nportfolio:\n");
        append_terminal_account(output, "initial account", view.initial_account());
        append_terminal_account(output, "final account", view.final_account());
        output.append("metrics:\n");
        if constexpr (std::same_as<MetricBundle, std::tuple<>>) {
            output.append("  (none)\n");
        } else {
            append_terminal_metrics(output, view.metrics());
        }
        output.append("diagnostics: ");
        append_integer(output, view.diagnostics().size());
        output.push_back('\n');
        for (const auto &diagnostic : view.diagnostics()) {
            output.append("  ");
            append_string(output, diagnostic.code);
            output.append(": ");
            append_string(output, diagnostic.message);
            output.push_back('\n');
        }
        for (const auto &observation : view.observations()) {
            if (observation.status == EquityObservationStatus::Incomplete) {
                output.append("incomplete valuation at ns=");
                append_timestamp(output, observation.effective_at);
                output.push_back('\n');
                for (const auto &component : observation.components) {
                    if (!component.diagnostic.empty()) {
                        output.append("  ");
                        append_string(output, component.diagnostic);
                        output.push_back('\n');
                    }
                }
            }
        }
        return output;
    }

} // namespace orvyquant

#endif
