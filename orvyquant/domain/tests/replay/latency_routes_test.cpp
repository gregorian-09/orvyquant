#include "orvyquant/concepts/headers/concepts.hpp"

#include <cstdio>
#include <optional>
#include <variant>
#include <vector>

namespace {
    using namespace orvyquant;

    static_assert(LatencyRouteBindingPolicy<LatencyRouteBindings>);
    constexpr auto market_route = *MarketDataRouteId::from_value(11);
    constexpr auto order_route = *OrderRouteId::from_value(21);
    constexpr auto report_route = *ReportRouteId::from_value(31);
    constexpr auto endpoint_a = *LatencyEndpointId::from_value(1);
    constexpr auto endpoint_b = *LatencyEndpointId::from_value(2);
    constexpr auto endpoint_c = *LatencyEndpointId::from_value(3);
    constexpr auto invalid_market_route = MarketDataRouteId{};
    constexpr auto absent_market_route = MarketDataRouteId::from_value(5).value_or(invalid_market_route);

    template <typename Value>
    bool has_error(const Result<Value, RouteBindingError> &result,
                   const RouteBindingError expected) noexcept {
        try {
            return !result && result.error() == expected;
        } catch (const std::bad_variant_access &) {
            return false;
        }
    }

    std::vector<LatencyRouteDefinition> route_definitions() {
        return {{LatencyRoute{market_route}, {endpoint_a, endpoint_b}, "region-a", "feed", "tcp"},
                {LatencyRoute{order_route}, {endpoint_b, endpoint_c}, "region-b", "gateway", "fix"},
                {LatencyRoute{report_route}, {endpoint_c, endpoint_a}, "region-c", "drop", "tcp"}};
    }

    /** @brief Routes retain type safety and resolve by explicit direction and specificity. */
    bool route_ids_and_directional_resolution_are_distinct() {
        static_assert(!std::is_convertible_v<MarketDataRouteId, OrderRouteId>);
        const std::vector<MarketDataRouteBinding> market_bindings{
                {ReplayFeedId{4}, std::nullopt, market_route},
                {ReplayFeedId{4}, static_cast<InstrumentId>(7), market_route},
        };
        const std::vector<OrderRouteBinding> order_bindings{{endpoint_b, endpoint_c, order_route}};
        const std::vector<ReportRouteBinding> report_bindings{{endpoint_c, endpoint_a, report_route}};
        auto created = LatencyRouteBindings::create(route_definitions(), market_bindings, order_bindings,
                                                    report_bindings);
        if (!created) {
            return false;
        }
        const auto instrument_route = created.value().market_data_route(
                ReplayFeedId{4}, static_cast<InstrumentId>(7));
        const auto feed_default = created.value().market_data_route(ReplayFeedId{4}, std::nullopt);
        const auto selected_order = created.value().order_route(endpoint_b, endpoint_c);
        const auto reverse_order = created.value().order_route(endpoint_c, endpoint_b);
        const auto selected_report = created.value().report_route(endpoint_c, endpoint_a);
        return instrument_route && instrument_route.value() == market_route && feed_default &&
               feed_default.value() == market_route && selected_order &&
               selected_order.value() == order_route && selected_report &&
               selected_report.value() == report_route &&
               has_error(reverse_order, RouteBindingError::MissingBinding);
    }
    /** @brief Missing routes and equal-specificity directional conflicts fail explicitly. */
    bool missing_and_equally_specific_routes_are_rejected() {
        const std::vector<MarketDataRouteBinding> market_bindings{{ReplayFeedId{4}, std::nullopt,
                                                                   market_route}};
        const std::vector<OrderRouteBinding> ambiguous_orders{
                {endpoint_b, std::nullopt, order_route},
                {std::nullopt, endpoint_c, order_route},
        };
        const std::vector<ReportRouteBinding> report_bindings{{endpoint_c, endpoint_a, report_route}};
        auto created = LatencyRouteBindings::create(route_definitions(), market_bindings, ambiguous_orders,
                                                    report_bindings);
        auto valid_routes = LatencyRouteBindings::create(route_definitions(), market_bindings,
                {{std::nullopt, std::nullopt, order_route}}, report_bindings);
        if (!valid_routes) {
            return false;
        }
        const auto missing = valid_routes.value().market_data_route(ReplayFeedId{9}, std::nullopt);
        return has_error(created, RouteBindingError::AmbiguousBinding) &&
               has_error(missing, RouteBindingError::MissingBinding);
    }
    /** @brief Duplicate selectors and references to undefined route IDs are rejected. */
    bool duplicate_bindings_and_unbound_routes_are_rejected() {
        auto duplicate_bindings = LatencyRouteBindings::create(
                route_definitions(),
                {{ReplayFeedId{4}, std::nullopt, market_route},
                 {ReplayFeedId{4}, std::nullopt, market_route}},
                {}, {});
        auto unbound_route = LatencyRouteBindings::create(
                route_definitions(),
                {{ReplayFeedId{4}, std::nullopt, invalid_market_route}},
                {}, {});
        auto mismatched_order = LatencyRouteBindings::create(
                route_definitions(), {}, {{endpoint_a, endpoint_b, order_route}}, {});
        return has_error(duplicate_bindings, RouteBindingError::DuplicateBinding) &&
               has_error(unbound_route, RouteBindingError::InvalidRoute) &&
               has_error(mismatched_order, RouteBindingError::InvalidEndpoint);
    }
    /** @brief A route override replaces the base value and preserves fallback behavior. */
    bool route_duration_overrides_replace_the_base_stage() {
        const LatencyProfileMetadata base{
                .durations = {.market_data_delivery = LatencyDuration::from_nanoseconds(10).value_or(
                        LatencyDuration::zero())},
                .profile_id = static_cast<LatencyProfileId>(1),
                .version = 1,
                .kind = LatencyProfileKind::FixedDuration,
        };
        auto created = LatencyRouteBindings::create(route_definitions(), {}, {}, {});
        if (!created) {
            return false;
        }
        const std::vector<RouteStageOverride> overrides{
                {LatencyRoute{market_route}, LatencyStage::MarketDataDelivery,
                 LatencyDuration::from_nanoseconds(25).value_or(LatencyDuration::zero())},
        };
        const auto selected = created.value().route_duration(
                base, LatencyStage::MarketDataDelivery, LatencyRoute{market_route}, overrides);
        const auto fallback = created.value().route_duration(
                base, LatencyStage::MarketDataDelivery, LatencyRoute{order_route}, overrides);
        const std::vector<RouteStageOverride> duplicate_overrides{
                {LatencyRoute{market_route}, LatencyStage::MarketDataDelivery, LatencyDuration::zero()},
                {LatencyRoute{market_route}, LatencyStage::MarketDataDelivery, LatencyDuration::zero()}};
        const auto duplicate = created.value().route_duration(
                base, LatencyStage::MarketDataDelivery, LatencyRoute{market_route}, duplicate_overrides);
        const auto *const path = created.value().definition(LatencyRoute{market_route});
        const auto *const absent_path = created.value().definition(LatencyRoute{absent_market_route});
        return selected && selected.value().value().count() == 25 && fallback &&
               fallback.value().value().count() == 10 && path != nullptr &&
               absent_path == nullptr && path->ordered_endpoints.size() == 2 &&
               path->location == "region-a" &&
               has_error(duplicate, RouteBindingError::AmbiguousBinding);
    }

} // namespace

int main() noexcept {
    const bool routes_valid = route_ids_and_directional_resolution_are_distinct();
    const bool missing_valid = missing_and_equally_specific_routes_are_rejected();
    const bool duplicate_valid = duplicate_bindings_and_unbound_routes_are_rejected();
    const bool duration_valid = route_duration_overrides_replace_the_base_stage();
    if (!routes_valid || !missing_valid || !duplicate_valid || !duration_valid) {
        std::fputs("Latency route contract check failed\n", stderr);
    }
    return routes_valid && missing_valid && duplicate_valid && duration_valid ? 0 : 1;
}
