#ifndef ORVYQUANT_DOMAIN_QUOTE_QUALITY_HPP
#define ORVYQUANT_DOMAIN_QUOTE_QUALITY_HPP

#include "orvyquant/domain/headers/market_data/events.hpp"

#include <cstdint>
#include <optional>
#include <type_traits>

namespace orvyquant {

    /// Action to take when a quote is not a positive two-sided market.
    enum class QuoteQualityAction : std::uint8_t {
        SkipForExecution, ///< Preserve and deliver the quote, but do not match orders against it.
        StopReplay,       ///< Stop replay and return a diagnostic for the quote.
        AllowForExecution,///< Pass the quote to the execution policy explicitly.
    };

    /**
     * @brief Configures execution handling for locked, crossed, and incomplete quotes.
     *
     * Positive two-sided quotes always pass to the execution policy. In skip
     * mode, invalid observations remain visible to the strategy callback;
     * strict mode stops before that callback. This policy does not cache
     * quotes, so a standing-quote execution policy must maintain its own
     * state and enforce a freshness limit.
     */
    struct QuoteQualityPolicy {
        QuoteQualityAction invalid_quote_action{QuoteQualityAction::SkipForExecution}; ///< Locked/crossed/incomplete response.
    };

    /** @brief Describes a quote that stopped execution replay.
     *  Includes the observed and available times, instrument, spread state,
     *  observed prices, and configured action.
     */
    struct QuoteQualityDiagnostic {
        MarketTimestamp observed_at{}; ///< Source observation time in Unix-epoch nanoseconds.
        MarketTimestamp available_at{}; ///< Simulated time when the quote became available.
        std::optional<Price> bid{}; ///< Observed bid price, when present.
        std::optional<Price> ask{}; ///< Observed ask price, when present.
        InstrumentId instrument_id{}; ///< Instrument whose quote failed quality handling.
        SpreadState spread_state{SpreadState::Incomplete}; ///< Classification of the observed sides.
        QuoteQualityAction action{QuoteQualityAction::StopReplay}; ///< Configured response.
    };

    static_assert(sizeof(QuoteQualityDiagnostic) <= 64);
    static_assert(std::is_trivially_copyable_v<QuoteQualityDiagnostic>);

    /**
     * @brief Builds a diagnostic containing the quote values and replay times.
     * @param event The invalid source quote.
     * @param available_at Simulated time at which the quote became available.
     * @param action Action taken by the configured quality policy.
     * @return A value suitable for the replay error result.
     */
    [[nodiscard]] constexpr QuoteQualityDiagnostic quote_quality_diagnostic(
        const QuoteEvent& event, const MarketTimestamp available_at,
        const QuoteQualityAction action) noexcept {
        return QuoteQualityDiagnostic{
            .observed_at = event.timestamp,
            .available_at = available_at,
            .bid = event.top_of_book.bid
                ? std::optional<Price>{event.top_of_book.bid->price} : std::nullopt,
            .ask = event.top_of_book.ask
                ? std::optional<Price>{event.top_of_book.ask->price} : std::nullopt,
            .instrument_id = event.instrument_id,
            .spread_state = event.top_of_book.spread_state(),
            .action = action,
        };
    }

}  // namespace orvyquant

#endif
