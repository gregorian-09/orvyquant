#ifndef ORVYQUANT_ENGINE_STRATEGY_SUBSCRIPTIONS_HPP
#define ORVYQUANT_ENGINE_STRATEGY_SUBSCRIPTIONS_HPP

#include "orvyquant/domain/headers/replay/replay_event.hpp"

#include <algorithm>
#include <concepts>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <ranges>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace orvyquant {

    /// A public replay payload family that a strategy may observe.
    enum class StrategyEventKind : std::uint8_t {
        MarketEvent,
        BarEvent,
        BarOpenEvent,
        QuoteEvent,
        TradePrintEvent,
        DepthFrame,
        Fill,
        OrderUpdate,
        FeePosting,
        OrderCancelReport,
        InstrumentLifecycle,
        CashTransfer,
    };

    /// Selects one replay payload family, optionally for one instrument.
    struct StrategyEventSubscription {
        StrategyEventKind kind;                    ///< Exact public payload family to receive.
        std::optional<InstrumentId> instrument_id; ///< Empty selects every instrument for this kind.
    };

    /**
     * @brief Chooses which public replay events are delivered to a strategy.
     *
     * Subscriptions filter only calls to the strategy event handler. The engine
     * still processes every event for execution, accounting, lifecycle, and
     * report-visible state. Event kinds without a direct instrument ID, such as
     * `FeePosting` and `InstrumentLifecycle`, match only unscoped subscriptions.
     */
    class StrategySubscriptions {
    public:
        /// Receives every public event. Internal replay controls are never matched.
        [[nodiscard]] static StrategySubscriptions all() { return StrategySubscriptions{true, {}}; }

        /// Receives no public events.
        [[nodiscard]] static StrategySubscriptions none() { return StrategySubscriptions{false, {}}; }

        /**
         * @brief Receives the listed payload families and instrument scopes.
         * @param subscriptions Rules to match. An empty list is equivalent to `none()`.
         */
        [[nodiscard]] static StrategySubscriptions only(
                std::initializer_list<StrategyEventSubscription> subscriptions) {
            return StrategySubscriptions{false,
                                         std::vector<StrategyEventSubscription>{subscriptions}};
        }

        /**
         * @brief Receives a dynamically assembled set of payload subscriptions.
         * @param subscriptions Owned rules to match.
         */
        [[nodiscard]] static StrategySubscriptions only(
                std::vector<StrategyEventSubscription> subscriptions) {
            return StrategySubscriptions{false, std::move(subscriptions)};
        }

        /**
         * @brief Checks whether the event is selected for strategy delivery.
         * @param event Event whose callback visibility is being checked.
         * @return `true` when an exact kind and optional instrument rule matches.
         */
        [[nodiscard]] bool matches(const ReplayEvent &event) const noexcept {
            if (all_) {
                return !std::holds_alternative<ReplayControlEvent>(event.payload());
            }
            const auto identity = event_identity(event.payload());
            if (!identity) {
                return false;
            }
            return std::ranges::any_of(subscriptions_, [&](const auto &subscription) {
                return subscription.kind == identity->kind &&
                       (!subscription.instrument_id ||
                        (identity->instrument_id &&
                         *subscription.instrument_id == *identity->instrument_id));
            });
        }

    private:
        struct EventIdentity {
            StrategyEventKind kind;
            std::optional<InstrumentId> instrument_id;
        };

        [[nodiscard]] static std::optional<EventIdentity>
        event_identity(const ReplayPayload &payload) noexcept {
            try {
                return std::visit(
                        []<typename Event>(const Event &value) -> std::optional<EventIdentity> {
                            if constexpr (std::same_as<Event, ReplayControlEvent>) {
                                return std::nullopt;
                            } else if constexpr (std::same_as<Event, MarketEvent>) {
                                return EventIdentity{.kind = StrategyEventKind::MarketEvent,
                                                     .instrument_id = value.instrument_id};
                            } else if constexpr (std::same_as<Event, BarEvent>) {
                                return EventIdentity{.kind = StrategyEventKind::BarEvent,
                                                     .instrument_id = value.instrument_id()};
                            } else if constexpr (std::same_as<Event, BarOpenEvent>) {
                                return EventIdentity{.kind = StrategyEventKind::BarOpenEvent,
                                                     .instrument_id = value.instrument_id};
                            } else if constexpr (std::same_as<Event, QuoteEvent>) {
                                return EventIdentity{.kind = StrategyEventKind::QuoteEvent,
                                                     .instrument_id = value.instrument_id};
                            } else if constexpr (std::same_as<Event, TradePrintEvent>) {
                                return EventIdentity{.kind = StrategyEventKind::TradePrintEvent,
                                                     .instrument_id = value.instrument_id};
                            } else if constexpr (std::same_as<Event, DepthFrame>) {
                                return EventIdentity{.kind = StrategyEventKind::DepthFrame,
                                                     .instrument_id = value.book.instrument_id};
                            } else if constexpr (std::same_as<Event, Fill>) {
                                return EventIdentity{.kind = StrategyEventKind::Fill,
                                                     .instrument_id = value.instrument_id()};
                            } else if constexpr (std::same_as<Event, OrderUpdate>) {
                                return EventIdentity{.kind = StrategyEventKind::OrderUpdate,
                                                     .instrument_id = value.instrument_id()};
                            } else if constexpr (std::same_as<Event, FeePosting>) {
                                return EventIdentity{.kind = StrategyEventKind::FeePosting,
                                                     .instrument_id = std::nullopt};
                            } else if constexpr (std::same_as<Event, CashPosting>) {
                                return EventIdentity{.kind = StrategyEventKind::CashTransfer,
                                                     .instrument_id = std::nullopt};
                            } else if constexpr (std::same_as<Event, OrderCancelReport>) {
                                return EventIdentity{
                                        .kind = StrategyEventKind::OrderCancelReport,
                                        .instrument_id = value.instrument_id()};
                            } else if constexpr (std::same_as<Event, LifecycleReplayEvent>) {
                                return EventIdentity{
                                        .kind = StrategyEventKind::InstrumentLifecycle,
                                        .instrument_id = std::nullopt};
                            } else {
                                static_assert(std::same_as<Event, void>,
                                              "ReplayPayload needs a strategy event mapping");
                            }
                        },
                        payload);
            } catch (const std::bad_variant_access &) {
                return std::nullopt;
            }
        }

        StrategySubscriptions(const bool all,
                              std::vector<StrategyEventSubscription> subscriptions)
            : all_{all}, subscriptions_{std::move(subscriptions)} {}

        bool all_;
        std::vector<StrategyEventSubscription> subscriptions_;
    };

    static_assert(std::is_trivially_copyable_v<StrategyEventSubscription>);

} // namespace orvyquant

#endif
