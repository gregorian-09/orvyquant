#ifndef ORVYQUANT_DOMAIN_LATENCY_ROUTES_HPP
#define ORVYQUANT_DOMAIN_LATENCY_ROUTES_HPP

#include "orvyquant/domain/headers/replay/latency_profile.hpp"
#include "orvyquant/domain/headers/replay/replay_feed.hpp"
#include "orvyquant/domain/headers/instruments/instrument.hpp"
#include "orvyquant/domain/headers/common/result.hpp"

#include <algorithm>
#include <compare>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <tuple>
#include <utility>
#include <vector>

namespace orvyquant {

    /** @brief Non-convertible, nonzero ID for one directional route category.
     * @tparam Tag Unique route category.
     */
    template <typename Tag>
    class LatencyRouteId {
    public:
        constexpr LatencyRouteId() noexcept = default;

        /** @brief Validates a caller route value; zero is reserved.
         * @param value Stable number in the caller's route registry.
         * @return The typed ID or empty for zero.
         */
        [[nodiscard]] static constexpr std::optional<LatencyRouteId> from_value(
                const std::uint32_t value) noexcept {
            if (value == 0) {
                return std::nullopt;
            }
            return LatencyRouteId{value};
        }

        [[nodiscard]] constexpr std::uint32_t value() const noexcept { return value_; }
        [[nodiscard]] constexpr bool valid() const noexcept { return value_ != 0; }
        friend constexpr auto operator<=>(const LatencyRouteId &, const LatencyRouteId &) noexcept = default;

    private:
        explicit constexpr LatencyRouteId(const std::uint32_t value) noexcept : value_{value} {}
        std::uint32_t value_{};
    };

    struct MarketDataRouteTag;
    struct OrderRouteTag;
    struct ReportRouteTag;
    using MarketDataRouteId = LatencyRouteId<MarketDataRouteTag>;
    using OrderRouteId = LatencyRouteId<OrderRouteTag>;
    using ReportRouteId = LatencyRouteId<ReportRouteTag>;

    /// Distinguishes directional route domains after typed selection.
    enum class LatencyRouteKind : std::uint8_t { MarketData, Order, Report };

    /// Type-erased route key that preserves the route category and numeric ID.
    class LatencyRoute {
    public:
        explicit constexpr LatencyRoute(const MarketDataRouteId id) noexcept
            : value_{id.value()} {}
        explicit constexpr LatencyRoute(const OrderRouteId id) noexcept
            : value_{id.value()}, kind_{LatencyRouteKind::Order} {}
        explicit constexpr LatencyRoute(const ReportRouteId id) noexcept
            : value_{id.value()}, kind_{LatencyRouteKind::Report} {}

        [[nodiscard]] constexpr bool valid() const noexcept { return value_ != 0; }
        [[nodiscard]] constexpr std::uint32_t value() const noexcept { return value_; }
        friend constexpr auto operator<=>(const LatencyRoute &, const LatencyRoute &) noexcept = default;

    private:
        std::uint32_t value_{};
        LatencyRouteKind kind_{LatencyRouteKind::MarketData};
    };

    /// Opaque endpoint identity; labels and geography do not imply a route or delay.
    struct LatencyEndpointTag;
    using LatencyEndpointId = LatencyRouteId<LatencyEndpointTag>;

    /** @brief Directed route path and descriptive user metadata.
     * @details First and last endpoints are the source and destination. Labels
     * never infer a route, duration, venue, or physical topology.
     */
    struct LatencyRouteDefinition {
        LatencyRoute route;
        std::vector<LatencyEndpointId> ordered_endpoints;
        std::string location;
        std::string facility;
        std::string connection_type;
    };

    enum class RouteBindingError : std::uint8_t {
        InvalidRoute,      ///< Route ID is zero or has no matching definition.
        InvalidEndpoint,   ///< Endpoint ID is zero or the route path has fewer than two endpoints.
        DuplicateBinding,  ///< A route definition or binding key occurs more than once.
        MissingBinding,    ///< No configured binding matches the requested feed or direction.
        AmbiguousBinding,  ///< Equally specific bindings or route overrides match.
        InvalidStage,      ///< The stage value is not one of the defined latency stages.
    };

    /** @brief Binds a feed to a route, optionally narrowed to one instrument.
     * @param feed Replay feed; @param instrument optional scope; @param route defined market-data path.
     */
    struct MarketDataRouteBinding {
        ReplayFeedId feed; ///< Feed matched by this binding.
        std::optional<InstrumentId> instrument; ///< Empty means feed-wide fallback.
        MarketDataRouteId route; ///< Explicit route selected on a match.
    };

    /** @brief Binds a directed path with optional sender/receiver wildcards.
     * @tparam RouteId `OrderRouteId` or `ReportRouteId`.
     */
    template <typename RouteId>
    struct DirectionalRouteBinding {
        std::optional<LatencyEndpointId> sender; ///< Empty matches any sender.
        std::optional<LatencyEndpointId> receiver; ///< Empty matches any receiver.
        RouteId route; ///< Explicit route selected by this rule.
    };

    using OrderRouteBinding = DirectionalRouteBinding<OrderRouteId>;
    using ReportRouteBinding = DirectionalRouteBinding<ReportRouteId>;

    /** @brief Replaces the base duration for one route and stage.
     * @param route Defined route; @param stage Named stage; @param duration Nonnegative replacement.
     */
    struct RouteStageOverride {
        LatencyRoute route{MarketDataRouteId{}}; ///< Exact directional route scope.
        LatencyStage stage{}; ///< Stage whose base value is replaced.
        LatencyDuration duration{LatencyDuration::zero()}; ///< Replacement value, not an additive delay.
    };

    /** @brief Immutable bindings for market-data, order, and report paths.
     * Market-data instrument scope beats feed scope. Directional rules choose
     * the most specific sender/receiver match; ties are typed errors.
     */
    class LatencyRouteBindings {
    public:
        /** @brief Validates and owns the route definitions and binding rules.
         * @param definitions Unique routes with at least two ordered endpoints.
         * @param market_data Feed-wide or instrument-specific data bindings.
         * @param orders Sender/receiver outbound bindings.
         * @param reports Sender/receiver report bindings.
         * @return Immutable table or a typed validation error.
         */
        [[nodiscard]] static Result<LatencyRouteBindings, RouteBindingError> create(
                std::vector<LatencyRouteDefinition> definitions,
                std::vector<MarketDataRouteBinding> market_data,
                std::vector<OrderRouteBinding> orders,
                std::vector<ReportRouteBinding> reports) {
            std::ranges::sort(definitions, {}, &LatencyRouteDefinition::route);
            std::ranges::sort(market_data, [](const auto &left, const auto &right) {
                return std::tie(left.feed, left.instrument) < std::tie(right.feed, right.instrument);
            });
            const auto directional_order = [](const auto &left, const auto &right) {
                return std::tie(left.sender, left.receiver) < std::tie(right.sender, right.receiver);
            };
            std::ranges::sort(orders, directional_order);
            std::ranges::sort(reports, directional_order);
            const auto validation = validate(definitions, market_data, orders, reports);
            if (validation) {
                return Result<LatencyRouteBindings, RouteBindingError>::failure(*validation);
            }
            return Result<LatencyRouteBindings, RouteBindingError>::success(
                    LatencyRouteBindings{std::move(definitions), std::move(market_data),
                                         std::move(orders), std::move(reports)});
        }
        /** @brief Resolves a market-data path, preferring instrument scope.
         * @param feed Configured replay feed that supplied the event.
         * @param instrument Instrument scope, if known for the event.
         * @return The bound route, or `MissingBinding` when no rule matches.
         */
        [[nodiscard]] Result<MarketDataRouteId, RouteBindingError> market_data_route(
                const ReplayFeedId feed, const std::optional<InstrumentId> instrument) const noexcept {
            const auto find_binding = [this](const ReplayFeedId selected_feed,
                                             const std::optional<InstrumentId> selected_instrument) {
                const auto key = std::pair{selected_feed, selected_instrument};
                return std::ranges::lower_bound(market_data_, key, {}, [](const auto &binding) {
                    return std::pair{binding.feed, binding.instrument};
                });
            };
            auto match = find_binding(feed, instrument);
            if (match == market_data_.end() || match->feed != feed || match->instrument != instrument) {
                if (!instrument) {
                    return Result<MarketDataRouteId, RouteBindingError>::failure(
                            RouteBindingError::MissingBinding);
                }
                match = find_binding(feed, std::nullopt);
            }
            if (match == market_data_.end() || match->feed != feed ||
                (match->instrument && match->instrument != instrument) ||
                (!instrument && match->instrument)) {
                return Result<MarketDataRouteId, RouteBindingError>::failure(
                        RouteBindingError::MissingBinding);
            }
            return Result<MarketDataRouteId, RouteBindingError>::success(match->route);
        }
        /** @brief Resolves a directed outbound order route.
         * @param sender Sending endpoint; wildcard bindings may omit it.
         * @param receiver Destination endpoint; wildcard bindings may omit it.
         * @return The most specific route or an error for missing/equally specific matches.
         */
        [[nodiscard]] Result<OrderRouteId, RouteBindingError> order_route(
                const LatencyEndpointId sender, const LatencyEndpointId receiver) const noexcept {
            return resolve_directional(orders_, sender, receiver);
        }
        /** @brief Resolves report delivery independently of order routing.
         * @param sender Reporting endpoint; wildcard bindings may omit it.
         * @param receiver Strategy or consumer endpoint; wildcard bindings may omit it.
         * @return The most specific route or an error for missing/equally specific matches.
         */
        [[nodiscard]] Result<ReportRouteId, RouteBindingError> report_route(
                const LatencyEndpointId sender, const LatencyEndpointId receiver) const noexcept {
            return resolve_directional(reports_, sender, receiver);
        }
        /** @brief Selects a route override or fixed profile base duration.
         * @param base Fixed profile identity and base stage durations.
         * @param stage Stage whose duration is requested.
         * @param route Explicit route resolved for this event or message.
         * @param overrides Route-scoped values; a match replaces the base duration.
         * @return Selected duration, or invalid-route, invalid-stage, or ambiguity error.
         */
        [[nodiscard]] Result<LatencyDuration, RouteBindingError> route_duration(
                const LatencyProfileMetadata &base, const LatencyStage stage,
                const LatencyRoute &route,
                const std::span<const RouteStageOverride> overrides) const {
            if (!contains_route(definitions_, route)) {
                return Result<LatencyDuration, RouteBindingError>::failure(
                        RouteBindingError::InvalidRoute);
            }
            const auto base_duration = base.durations.for_stage(stage);
            if (!base_duration) {
                return Result<LatencyDuration, RouteBindingError>::failure(
                        RouteBindingError::InvalidStage);
            }
            const RouteStageOverride *match = nullptr;
            for (const auto &override_value : overrides) {
                if (override_value.stage == stage && override_value.route == route) {
                    if (match != nullptr) {
                        return Result<LatencyDuration, RouteBindingError>::failure(
                                RouteBindingError::AmbiguousBinding);
                    }
                    match = &override_value;
                }
            }
            return Result<LatencyDuration, RouteBindingError>::success(
                    match == nullptr ? *base_duration : match->duration);
        }
        /** @brief Looks up ordered endpoints and descriptive route metadata.
         * @param route Typed route key.
         * @return Borrowed definition valid while this table lives, or `nullptr` if unknown.
         */
        [[nodiscard]] const LatencyRouteDefinition *definition(const LatencyRoute &route) const {
            const auto found = std::ranges::find_if(definitions_, [&route](const auto &candidate) {
                return candidate.route == route;
            });
            return found == definitions_.end() || found->route != route ? nullptr : &*found;
        }

    private:
        LatencyRouteBindings(std::vector<LatencyRouteDefinition> definitions,
                             std::vector<MarketDataRouteBinding> market_data,
                             std::vector<OrderRouteBinding> orders,
                             std::vector<ReportRouteBinding> reports) noexcept
            : definitions_{std::move(definitions)}, market_data_{std::move(market_data)},
              orders_{std::move(orders)}, reports_{std::move(reports)} {}
        template <typename RouteId>
        [[nodiscard]] static Result<RouteId, RouteBindingError> resolve_directional(
                const std::vector<DirectionalRouteBinding<RouteId>> &bindings,
                const LatencyEndpointId sender, const LatencyEndpointId receiver) noexcept {
            const DirectionalRouteBinding<RouteId> *best = nullptr;
            unsigned best_specificity = 0;
            bool ambiguous = false;
            for (const auto &binding : bindings) {
                if ((binding.sender && binding.sender != sender) ||
                    (binding.receiver && binding.receiver != receiver)) {
                    continue;
                }
                const unsigned specificity = static_cast<unsigned>(binding.sender.has_value()) +
                                             static_cast<unsigned>(binding.receiver.has_value());
                if (best == nullptr || specificity > best_specificity) {
                    best = &binding;
                    best_specificity = specificity;
                    ambiguous = false;
                } else if (specificity == best_specificity) {
                    ambiguous = true;
                }
            }
            if (ambiguous) {
                return Result<RouteId, RouteBindingError>::failure(
                        RouteBindingError::AmbiguousBinding);
            }
            if (best == nullptr) {
                return Result<RouteId, RouteBindingError>::failure(RouteBindingError::MissingBinding);
            }
            return Result<RouteId, RouteBindingError>::success(best->route);
        }
        [[nodiscard]] static std::optional<RouteBindingError> validate(
                const std::vector<LatencyRouteDefinition> &definitions,
                const std::vector<MarketDataRouteBinding> &market_data,
                const std::vector<OrderRouteBinding> &orders,
                const std::vector<ReportRouteBinding> &reports) {
            for (std::size_t index = 0; index < definitions.size(); ++index) {
                const auto &definition = definitions.at(index);
                if (!definition.route.valid()) {
                    return RouteBindingError::InvalidRoute;
                }
                if (definition.ordered_endpoints.size() < 2 ||
                    std::ranges::any_of(definition.ordered_endpoints,
                                        [](const auto endpoint) { return !endpoint.valid(); })) {
                    return RouteBindingError::InvalidEndpoint;
                }
                if (index > 0 && definitions.at(index - 1).route == definition.route) {
                    return RouteBindingError::DuplicateBinding;
                }
            }
            const auto is_defined = [&definitions](const auto &binding) {
                return contains_route(definitions, LatencyRoute{binding.route});
            };
            if (!std::ranges::all_of(market_data, is_defined) ||
                !std::ranges::all_of(orders, is_defined) ||
                !std::ranges::all_of(reports, is_defined)) {
                return RouteBindingError::InvalidRoute;
            }
            if (!valid_directional_endpoints(orders) || !valid_directional_endpoints(reports)) {
                return RouteBindingError::InvalidEndpoint;
            }
            if (!directions_match(definitions, orders) || !directions_match(definitions, reports)) {
                return RouteBindingError::InvalidEndpoint;
            }
            if (!unique_market_data(market_data) || !unique_directional(orders) ||
                !unique_directional(reports)) {
                return RouteBindingError::DuplicateBinding;
            }
            if (has_equal_specificity_conflict(orders) || has_equal_specificity_conflict(reports)) {
                return RouteBindingError::AmbiguousBinding;
            }
            return std::nullopt;
        }
        [[nodiscard]] static bool unique_market_data(
                const std::vector<MarketDataRouteBinding> &bindings) noexcept {
            for (std::size_t index = 0; index < bindings.size(); ++index) {
                if (index > 0 && bindings.at(index - 1).feed == bindings.at(index).feed &&
                    bindings.at(index - 1).instrument == bindings.at(index).instrument) {
                    return false;
                }
            }
            return true;
        }
        template <typename RouteId>
        [[nodiscard]] static bool valid_directional_endpoints(
                const std::vector<DirectionalRouteBinding<RouteId>> &bindings) noexcept {
            return std::ranges::none_of(bindings, [](const auto &binding) {
                return (binding.sender && !binding.sender->valid()) ||
                       (binding.receiver && !binding.receiver->valid());
            });
        }

        template <typename RouteId>
        [[nodiscard]] static bool directions_match(
                const std::vector<LatencyRouteDefinition> &definitions,
                const std::vector<DirectionalRouteBinding<RouteId>> &bindings) {
            for (const auto &binding : bindings) {
                const LatencyRoute route{binding.route};
                const auto found = std::ranges::lower_bound(
                        definitions, route, {}, &LatencyRouteDefinition::route);
                if (found == definitions.end() || found->route != route ||
                    (binding.sender && *binding.sender != found->ordered_endpoints.front()) ||
                    (binding.receiver && *binding.receiver != found->ordered_endpoints.back())) {
                    return false;
                }
            }
            return true;
        }

        template <typename RouteId>
        [[nodiscard]] static bool unique_directional(
                const std::vector<DirectionalRouteBinding<RouteId>> &bindings) noexcept {
            for (std::size_t index = 0; index < bindings.size(); ++index) {
                if (index > 0 && bindings.at(index - 1).sender == bindings.at(index).sender &&
                    bindings.at(index - 1).receiver == bindings.at(index).receiver) {
                    return false;
                }
            }
            return true;
        }

        template <typename RouteId>
        [[nodiscard]] static bool has_equal_specificity_conflict(
                const std::vector<DirectionalRouteBinding<RouteId>> &bindings) noexcept {
            for (std::size_t index = 0; index < bindings.size(); ++index) {
                const auto &left = bindings.at(index);
                const auto left_specificity = static_cast<unsigned>(left.sender.has_value()) +
                                              static_cast<unsigned>(left.receiver.has_value());
                for (std::size_t prior = 0; prior < index; ++prior) {
                    const auto &right = bindings.at(prior);
                    const auto right_specificity = static_cast<unsigned>(right.sender.has_value()) +
                                                   static_cast<unsigned>(right.receiver.has_value());
                    const bool senders_overlap = !left.sender || !right.sender ||
                                                 left.sender == right.sender;
                    const bool receivers_overlap = !left.receiver || !right.receiver ||
                                                   left.receiver == right.receiver;
                    if (left_specificity == right_specificity && senders_overlap && receivers_overlap) {
                        return true;
                    }
                }
            }
            return false;
        }

        [[nodiscard]] static bool contains_route(
                const std::vector<LatencyRouteDefinition> &definitions,
                const LatencyRoute &route) {
            return std::ranges::binary_search(
                    definitions, route, {}, &LatencyRouteDefinition::route);
        }

        std::vector<LatencyRouteDefinition> definitions_;
        std::vector<MarketDataRouteBinding> market_data_;
        std::vector<OrderRouteBinding> orders_;
        std::vector<ReportRouteBinding> reports_;
    };

    static_assert(std::is_trivially_copyable_v<MarketDataRouteId>);
    static_assert(sizeof(MarketDataRouteId) == sizeof(std::uint32_t));
    static_assert(!std::is_convertible_v<MarketDataRouteId, OrderRouteId>);

} // namespace orvyquant

#endif
