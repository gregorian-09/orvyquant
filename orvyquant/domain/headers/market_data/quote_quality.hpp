#ifndef ORVYQUANT_DOMAIN_QUOTE_QUALITY_HPP
#define ORVYQUANT_DOMAIN_QUOTE_QUALITY_HPP

#include "orvyquant/domain/headers/market_data/events.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <type_traits>
#include <utility>

namespace orvyquant {

    namespace detail {

        [[nodiscard]] constexpr bool quote_age_within(
                const MarketTimestamp observed, const MarketTimestamp now,
                const std::chrono::nanoseconds maximum_age) noexcept {
            if (now < observed || maximum_age.count() < 0) {
                return false;
            }
            // Ordered timestamps can span more than a signed duration can represent.
            const auto age = static_cast<std::uint64_t>(now.time_since_epoch().count()) -
                             static_cast<std::uint64_t>(observed.time_since_epoch().count());
            return std::cmp_less_equal(age, maximum_age.count());
        }

    } // namespace detail

    /// Action to take when a quote fails configured quality checks.
    enum class QuoteQualityAction : std::uint8_t {
        SkipForExecution,  ///< Preserve and deliver the quote, but do not match orders against it.
        StopReplay,        ///< Stop replay and return a diagnostic for the quote.
        AllowForExecution, ///< Pass the quote to the execution policy explicitly.
    };

    /// Quality condition that caused a quote to be classified.
    enum class QuoteQualityIssue : std::uint8_t {
        Incomplete,
        Locked,
        Crossed,
        Stale,
    };

    /**
     * @brief Configures execution handling for invalid and stale quotes.
     *
     * Positive two-sided quotes pass to the execution policy unless the
     * optional maximum age is exceeded. Age is the delay from quote
     * observation to replay availability. In skip mode, rejected observations
     * remain visible to strategy callbacks; strict mode stops before them.
     * The same action applies to non-positive spreads and stale quotes.
     */
    struct QuoteQualityPolicy {
        QuoteQualityAction invalid_quote_action{QuoteQualityAction::SkipForExecution}; ///< Response to any quality issue.
        std::optional<std::chrono::nanoseconds> maximum_quote_age;                     ///< No age check when absent; negative values are invalid.
    };

    /** @brief Describes a quote that stopped execution replay.
     *  Includes the observed and available times, instrument, spread state,
     *  issue, observed prices, and configured action.
     */
    struct QuoteQualityDiagnostic {
        MarketTimestamp observed_at;                               ///< Source observation time in Unix-epoch nanoseconds.
        MarketTimestamp available_at;                              ///< Simulated time when the quote became available.
        std::optional<Price> bid;                                  ///< Observed bid price, when present.
        std::optional<Price> ask;                                  ///< Observed ask price, when present.
        InstrumentId instrument_id{};                              ///< Instrument whose quote failed quality handling.
        SpreadState spread_state{SpreadState::Incomplete};         ///< Classification of the observed sides.
        QuoteQualityIssue issue{QuoteQualityIssue::Incomplete};    ///< Specific condition reported.
        QuoteQualityAction action{QuoteQualityAction::StopReplay}; ///< Configured response.
    };

    static_assert(sizeof(QuoteQualityDiagnostic) <= 64);
    static_assert(std::is_trivially_copyable_v<QuoteQualityDiagnostic>);

    /**
     * @brief Builds a diagnostic containing the quote values and replay times.
     * @param event The source quote associated with the quality issue.
     * @param available_at Simulated time at which the quote became available.
     * @param issue Specific quality condition being reported.
     * @param action Action taken by the configured quality policy.
     * @return A value suitable for the replay error result.
     */
    [[nodiscard]] constexpr QuoteQualityDiagnostic quote_quality_diagnostic(
            const QuoteEvent &event, const MarketTimestamp available_at,
            const QuoteQualityIssue issue, const QuoteQualityAction action) noexcept {
        return QuoteQualityDiagnostic{
                .observed_at = event.timestamp,
                .available_at = available_at,
                .bid = event.top_of_book.bid
                               ? std::optional<Price>{event.top_of_book.bid->price}
                               : std::nullopt,
                .ask = event.top_of_book.ask
                               ? std::optional<Price>{event.top_of_book.ask->price}
                               : std::nullopt,
                .instrument_id = event.instrument_id,
                .spread_state = event.top_of_book.spread_state(),
                .issue = issue,
                .action = action,
        };
    }

} // namespace orvyquant

#endif
