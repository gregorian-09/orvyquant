#ifndef ORVYQUANT_DOMAIN_VALUATION_HPP
#define ORVYQUANT_DOMAIN_VALUATION_HPP

#include "orvyquant/domain/headers/accounting/money.hpp"
#include "orvyquant/domain/headers/accounting/position.hpp"
#include "orvyquant/domain/headers/common/checked_arithmetic.hpp"
#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/common/quantity.hpp"
#include "orvyquant/domain/headers/common/rounding.hpp"
#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/execution/fill.hpp"
#include "orvyquant/domain/headers/instruments/stock_terms.hpp"
#include "orvyquant/domain/headers/market_data/bar_event.hpp"
#include "orvyquant/domain/headers/market_data/events.hpp"
#include "orvyquant/domain/headers/pricing/price.hpp"
#include "orvyquant/domain/headers/replay/replay_event.hpp"

#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>
#include <type_traits>
#include <variant>

namespace orvyquant {

    /// Explicit market-data source selected for one instrument's valuation marks.
    enum class ValuationMarkSource : std::uint8_t { QuoteMidpoint, CompletedBarClose, TradePrint };

    /// Failure reasons for selecting or using a valuation mark.
    enum class ValuationError : std::uint8_t {
        InvalidFreshness,     ///< A configured maximum age is negative.
        InvalidSource,        ///< The configured mark-source enum is invalid.
        NotYetAvailable,      ///< Replay has not reached the mark's availability time.
        FutureObservation,    ///< The source timestamp is later than the valuation time.
        StaleMark,            ///< The source timestamp is outside the configured age limit.
        InvalidQuote,         ///< The selected quote is incomplete, locked, or crossed.
        InvalidBar,           ///< The selected completed bar has inconsistent prices.
        InvalidPrice,         ///< The selected source has a nonpositive price.
        InvalidPriceScale,    ///< The mark scale does not match the instrument's configured scale.
        InstrumentMismatch,   ///< The mark and position identify different instruments.
        InvalidPosition,      ///< The position contains an invalid side or quantity state.
        AmountOutOfRange,     ///< The marked contribution does not fit in the requested currency scale.
    };

    /**
     * @brief A normalized mark with source identity and two-time visibility.
     *
     * `observed_at` is the market-data source time used for freshness.
     * `available_at` is the earliest replay time when the value can be used.
     * The value uses `price_scale`; currency conversion is a separate policy.
     */
    struct ValuationMark {
        MarketTimestamp observed_at;         ///< Source timestamp used to assess age.
        MarketTimestamp available_at;        ///< Earliest time replay can expose this mark.
        Price value;                         ///< Marked price in the selected price scale.
        InstrumentId instrument_id;          ///< Instrument identified by the source observation.
        PriceScale price_scale;              ///< Decimal scale of the normalized price.
        ValuationMarkSource source;          ///< Configured source type that produced this mark.
    };

    static_assert(sizeof(ValuationMark) <= 32);
    static_assert(std::is_trivially_copyable_v<ValuationMark>);

    /**
     * @brief Configures a nonnegative maximum age for a source mark.
     *
     * An empty age limit means the source policy does not impose a freshness
     * cap. It never changes source selection or makes an unavailable mark usable.
     */
    class MarkFreshness {
    public:
        /// Creates a freshness rule, rejecting negative age limits.
        [[nodiscard]] static constexpr std::optional<MarkFreshness> from_maximum_age(
                const std::optional<std::chrono::nanoseconds> maximum_age) noexcept {
            if (maximum_age && maximum_age->count() < 0) {
                return std::nullopt;
            }
            return MarkFreshness{maximum_age};
        }

        /// Returns the configured age limit, if any.
        [[nodiscard]] constexpr std::optional<std::chrono::nanoseconds> maximum_age() const noexcept {
            return maximum_age_;
        }

        /**
         * @brief Checks availability, source-time ordering, and maximum age.
         * @param mark Candidate mark to inspect.
         * @param as_of Current simulated time.
         * @return Empty when visible and fresh, otherwise the eligibility error.
         */
        [[nodiscard]] constexpr std::optional<ValuationError> error_at(
                const ValuationMark& mark, const MarketTimestamp as_of) const noexcept {
            return error_at(mark.observed_at, mark.available_at, as_of);
        }

        /**
         * @brief Checks a source's two-time visibility and age.
         * @param observed_at Source timestamp used for freshness.
         * @param available_at Earliest time replay may expose the source.
         * @param as_of Current simulated time.
         * @return Empty when visible and fresh, otherwise the eligibility error.
         */
        [[nodiscard]] constexpr std::optional<ValuationError> error_at(
                const MarketTimestamp observed_at, const MarketTimestamp available_at,
                const MarketTimestamp as_of) const noexcept {
            if (available_at > as_of) {
                return ValuationError::NotYetAvailable;
            }
            if (observed_at > as_of) {
                return ValuationError::FutureObservation;
            }
            if (!maximum_age_) {
                return std::nullopt;
            }

            const auto observed = observed_at.time_since_epoch().count();
            const auto current = as_of.time_since_epoch().count();
            const auto limit = maximum_age_->count();
            if (observed <= std::numeric_limits<std::int64_t>::max() - limit &&
                current > observed + limit) {
                return ValuationError::StaleMark;
            }
            return std::nullopt;
        }

    private:
        explicit constexpr MarkFreshness(
                const std::optional<std::chrono::nanoseconds> maximum_age) noexcept
            : maximum_age_{maximum_age} {}

        std::optional<std::chrono::nanoseconds> maximum_age_;
    };

    /**
     * @brief Selects exactly one configured source and derives a price mark.
     *
     * Events from other source types produce an empty optional, so a missing
     * or stale selected source never falls back to another source. Quote marks
     * require a positive spread and use nearest-even rounding at the supplied
     * price scale. Trade marks are candidates from which the caller retains
     * the latest eligible print for each instrument.
     */
    class DefaultMarkPolicy {
    public:
        /// Selects one source type and its configured freshness rule.
        constexpr DefaultMarkPolicy(const ValuationMarkSource source,
                                    const MarkFreshness freshness) noexcept
            : source_{source}, freshness_{freshness} {}

        /// Returns the source type this policy is configured to select.
        [[nodiscard]] constexpr ValuationMarkSource source() const noexcept {
            return source_;
        }

        /**
         * @brief Builds a mark from a matching replay event if visible and fresh.
         * @param event Delivered market-data envelope.
         * @param price_scale Configured decimal scale for this instrument.
         * @param as_of Current simulated time.
         * @return A mark, empty for an event from another source, or a typed error.
         */
        [[nodiscard]] Result<std::optional<ValuationMark>, ValuationError> select(
                const ReplayEvent& event, const PriceScale price_scale,
                const MarketTimestamp as_of) const noexcept {
            std::optional<ValuationMark> selected;
            const auto& payload = event.payload();
            if (source_ == ValuationMarkSource::QuoteMidpoint) {
                if (const auto* quote = std::get_if<QuoteEvent>(&payload)) {
                    if (quote->top_of_book.spread_state() != SpreadState::Positive) {
                        return Result<std::optional<ValuationMark>, ValuationError>::failure(
                                ValuationError::InvalidQuote);
                    }
                    if (!quote->top_of_book.bid || !quote->top_of_book.ask) {
                        return Result<std::optional<ValuationMark>, ValuationError>::failure(
                                ValuationError::InvalidQuote);
                    }
                    const auto bid = quote->top_of_book.bid->price.scaled_units();
                    const auto ask = quote->top_of_book.ask->price.scaled_units();
                    selected = ValuationMark{.observed_at = quote->timestamp,
                                             .available_at = event.available_at(),
                                             .value = midpoint_nearest_even(bid, ask),
                                             .instrument_id = quote->instrument_id,
                                             .price_scale = price_scale,
                                             .source = source_};
                }
            } else if (source_ == ValuationMarkSource::CompletedBarClose) {
                if (const auto* bar = std::get_if<BarEvent>(&payload)) {
                    if (!bar->bar().has_consistent_prices()) {
                        return Result<std::optional<ValuationMark>, ValuationError>::failure(
                                ValuationError::InvalidBar);
                    }
                    selected = ValuationMark{.observed_at = bar->interval().end(),
                                             .available_at = event.available_at(),
                                             .value = bar->bar().close,
                                             .instrument_id = bar->instrument_id(),
                                             .price_scale = price_scale,
                                             .source = source_};
                }
            } else if (source_ == ValuationMarkSource::TradePrint) {
                if (const auto* trade = std::get_if<TradePrintEvent>(&payload)) {
                    selected = ValuationMark{.observed_at = trade->timestamp,
                                             .available_at = event.available_at(),
                                             .value = trade->trade.price,
                                             .instrument_id = trade->instrument_id,
                                             .price_scale = price_scale,
                                             .source = source_};
                }
            } else {
                return Result<std::optional<ValuationMark>, ValuationError>::failure(
                        ValuationError::InvalidSource);
            }
            if (!selected) {
                return Result<std::optional<ValuationMark>, ValuationError>::success(std::nullopt);
            }
            if (selected->value.scaled_units() <= 0) {
                return Result<std::optional<ValuationMark>, ValuationError>::failure(
                        ValuationError::InvalidPrice);
            }
            if (const auto error = freshness_.error_at(*selected, as_of)) {
                return Result<std::optional<ValuationMark>, ValuationError>::failure(*error);
            }
            return Result<std::optional<ValuationMark>, ValuationError>::success(selected);
        }

    private:
        [[nodiscard]] static constexpr Price midpoint_nearest_even(
                const std::int64_t bid, const std::int64_t ask) noexcept {
            const auto base = (bid / 2) + (ask / 2);
            const auto remainder = (bid % 2) + (ask % 2);
            auto rounded = base + (remainder / 2);
            if ((remainder == 1 || remainder == -1) && (rounded % 2 != 0)) {
                rounded += remainder > 0 ? 1 : -1;
            }
            return Price::from_scaled_units(rounded).value_or(Price{});
        }

        ValuationMarkSource source_;
        MarkFreshness freshness_;
    };

    /**
     * @brief Computes a simple cash asset's signed marked market value.
     *
     * The contribution uses the stock's pricing currency and share scale.
     * It is not a derivative valuation rule and does not mutate the position.
     */
    class CashAssetValuationModel {
    public:
        /**
         * @brief Values one stock position using its selected eligible mark.
         * @param position Position whose signed quantity is valued.
         * @param terms Exchange-independent stock currency and share scale.
         * @param price_scale Configured instrument scale that must match the mark.
         * @param mark Eligible mark for the same instrument.
         * @return Marked value in the stock pricing currency and mark scale.
         */
        [[nodiscard]] static constexpr Result<Money, ValuationError> value(
                const Position& position, const StockTerms& terms, const PriceScale price_scale,
                const ValuationMark& mark) noexcept {
            using Outcome = Result<Money, ValuationError>;
            if (mark.instrument_id != position.instrument_id()) {
                return Outcome::failure(ValuationError::InstrumentMismatch);
            }
            if (mark.value.scaled_units() <= 0) {
                return Outcome::failure(ValuationError::InvalidPrice);
            }
            if (mark.price_scale != price_scale) {
                return Outcome::failure(ValuationError::InvalidPriceScale);
            }
            if ((position.side() != PositionSide::Flat && position.side() != PositionSide::Long &&
                 position.side() != PositionSide::Short) ||
                ((position.side() == PositionSide::Flat) !=
                 (position.quantity().scaled_units() == 0))) {
                return Outcome::failure(ValuationError::InvalidPosition);
            }
            const auto amount = checked_amount_for_quantity(
                    mark.value.scaled_units(), position.quantity().scaled_units(),
                    static_cast<std::uint8_t>(terms.share_decimal_places()),
                    position.side() == PositionSide::Short, RoundingMode::HalfEven);
            if (!amount) {
                return Outcome::failure(ValuationError::AmountOutOfRange);
            }
            const auto money = Money::from_scaled_units(terms.pricing_currency_id(), *amount,
                                                        mark.price_scale.decimal_places());
            if (!money) {
                return Outcome::failure(ValuationError::AmountOutOfRange);
            }
            return Outcome::success(*money);
        }
    };

} // namespace orvyquant

#endif
