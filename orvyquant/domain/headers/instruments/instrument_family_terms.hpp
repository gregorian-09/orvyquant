#ifndef ORVYQUANT_DOMAIN_INSTRUMENT_FAMILY_TERMS_HPP
#define ORVYQUANT_DOMAIN_INSTRUMENT_FAMILY_TERMS_HPP

#include "orvyquant/domain/headers/accounting/money.hpp"
#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/common/rounding.hpp"
#include "orvyquant/domain/headers/instruments/instrument.hpp"
#include "orvyquant/domain/headers/instruments/stock_terms.hpp"
#include "orvyquant/domain/headers/instruments/instrument_term_ids.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace orvyquant {

    /// Identifies a listing relation independently from instrument identity.
    enum class ListingId : std::uint32_t {};

    /// Identifies a venue under a caller-supplied venue mapping.
    enum class VenueId : std::uint32_t {};

    /// Identifies a caller-supplied settlement calculation or family adapter.
    enum class InstrumentModelId : std::uint32_t {};

    /// A listed cash-security trading line and its exchange-independent share terms.
    struct StockInstrumentTerms {
        StockTerms shares; ///< Price currency and normalized share precision.
        ListingId listing_id; ///< Listing relationship; it is not the instrument ID.
        VenueId venue_id; ///< Venue relationship, when the source identifies one.
        friend bool operator==(const StockInstrumentTerms&, const StockInstrumentTerms&) = default;
    };

    /// Determines whether a futures contract is cash settled or physically delivered.
    enum class FuturesSettlementType : std::uint8_t { Cash, Physical, AdapterDefined };

    /// Contract month represented independently from a continuous-series symbol.
    struct FuturesContractMonth {
        int year; ///< Four-digit calendar year.
        std::uint8_t month; ///< Calendar month, from 1 through 12.
        friend constexpr bool operator==(FuturesContractMonth, FuturesContractMonth) noexcept = default;
    };

    /// Contract-specific futures terms; margin remains an external policy.
    struct FuturesInstrumentTerms {
        FuturesContractMonth contract_month; ///< Listed expiry, not a continuous series.
        Money multiplier; ///< Money amount per one whole price point and contract.
        CurrencyId settlement_currency; ///< Currency used for variation and settlement cash.
        CalendarId settlement_calendar; ///< Product-specific settlement business-day calendar.
        FuturesSettlementType settlement_type; ///< Cash, physical, or adapter-defined behavior.
        InstrumentModelId settlement_model; ///< Selected calculator for this product.
        std::optional<MarketTimestamp> first_position_at; ///< First-position cutoff when supplied.
        std::optional<MarketTimestamp> first_notice_at; ///< Notice cutoff when supplied.
        std::optional<MarketTimestamp> last_trade_at; ///< Last-trading cutoff when supplied.
        std::optional<MarketTimestamp> delivery_from; ///< Start of the delivery window when physical.
        std::optional<MarketTimestamp> delivery_until; ///< End of the delivery window when physical.
        std::string official_settlement_source; ///< Source label for supplied official settlements.
        friend bool operator==(const FuturesInstrumentTerms&, const FuturesInstrumentTerms&) = default;
    };

    /// Call or put rights for a listed option series.
    enum class OptionRight : std::uint8_t { Call, Put };

    /// Exercise convention supplied by the contract terms.
    enum class OptionExerciseStyle : std::uint8_t { American, European, Bermudan, AdapterDefined };

    /// Settlement convention supplied by the option contract.
    enum class OptionSettlementType : std::uint8_t { Physical, Cash, AdapterDefined };

    /// One signed asset component delivered per whole option contract.
    struct OptionAssetDeliverable {
        InstrumentId instrument_id; ///< Asset delivered or received.
        std::uint64_t scaled_quantity; ///< Magnitude in that asset's adapter-defined scale.
        std::uint8_t quantity_decimal_places; ///< Scale needed to interpret the magnitude.
        bool negative; ///< True when the deliverable reduces the recipient's position.
        friend constexpr bool operator==(OptionAssetDeliverable,
                                         OptionAssetDeliverable) noexcept = default;
    };

    /// One signed cash component delivered per whole option contract.
    struct OptionCashDeliverable {
        Money amount; ///< Signed amount per contract; currency and scale are explicit.
        friend constexpr bool operator==(OptionCashDeliverable, OptionCashDeliverable) noexcept = default;
    };

    /// Full deliverable basket, including any cash-in-lieu or adjusted contract legs.
    using OptionDeliverableLeg = std::variant<OptionAssetDeliverable, OptionCashDeliverable>;

    /// Terms for an option series without assuming a standard 100-share deliverable.
    struct OptionInstrumentTerms {
        InstrumentId underlying_id; ///< Underlying instrument, independent of option identity.
        OptionRight right; ///< Call or put.
        Price strike; ///< Strike in the option's normalized price scale.
        OptionExerciseStyle exercise_style; ///< Explicit exercise convention.
        OptionSettlementType settlement_type; ///< Physical, cash, or adapter-defined.
        std::uint64_t premium_multiplier; ///< Premium units per option contract.
        CurrencyId settlement_currency; ///< Currency used for exercise or cash settlement.
        CalendarId settlement_calendar; ///< Calendar used by the supplied delivery schedule.
        MarketTimestamp expires_at; ///< Contract expiration instant.
        MarketTimestamp last_trading_at; ///< Last permitted trading instant.
        MarketTimestamp exercise_cutoff; ///< Explicit exercise instruction cutoff.
        std::optional<Price> final_settlement_reference; ///< Supplied final reference, if part of terms.
        RoundingMode settlement_rounding; ///< Monetary rounding for calculated deliverable amounts.
        std::vector<OptionDeliverableLeg> deliverable; ///< Complete contract deliverable, not a guessed multiplier.
        friend bool operator==(const OptionInstrumentTerms&, const OptionInstrumentTerms&) = default;
    };

    /// FX quote convention declared by the product adapter.
    enum class FxQuoteConvention : std::uint8_t { QuoteCurrencyPerBase, BaseCurrencyPerQuote };

    /// User-selected FX product family; no common FX lifecycle is implied.
    enum class FxProductKind : std::uint8_t { DeliverableSpot, RollingSpot, NonDeliverableForward };

    /// Deliverable spot pair terms. Calendar and value-date convention are pair specific.
    struct DeliverableSpotTerms {
        CurrencyId base_currency; ///< Currency bought or sold in the base amount.
        CurrencyId quote_currency; ///< Currency used to express one base unit's price.
        FxQuoteConvention quote_convention; ///< Explicit pair direction.
        CalendarId settlement_calendar; ///< Pair-specific joint settlement calendar.
        std::uint8_t settlement_lag_business_days; ///< Adapter-supplied lag, not a global default.
        std::chrono::seconds local_cutoff; ///< Pair cutoff as local wall-clock seconds after midnight.
        friend constexpr bool operator==(DeliverableSpotTerms, DeliverableSpotTerms) noexcept = default;
    };

    /// Rolling spot terms require explicit rollover inputs at every roll boundary.
    struct RollingSpotTerms {
        DeliverableSpotTerms spot; ///< Pair convention for the underlying rolling position.
        InstrumentModelId rollover_model; ///< Selected model for source points or cash adjustments.
        friend constexpr bool operator==(RollingSpotTerms, RollingSpotTerms) noexcept = default;
    };

    /// NDF terms declare the product calculator and do not imply principal exchange.
    struct NonDeliverableForwardTerms {
        CurrencyId notional_currency; ///< Currency in which notional is expressed.
        Money notional; ///< Exact notional amount and scale.
        Price agreed_rate; ///< Agreed rate using the product's declared rate scale.
        CurrencyId settlement_currency; ///< Currency of the final cash difference.
        CalendarId settlement_calendar; ///< Product-specific fixing/payment calendar.
        InstrumentModelId calculation_model; ///< Product-specific payout formula and rounding contract.
        friend constexpr bool operator==(NonDeliverableForwardTerms, NonDeliverableForwardTerms) noexcept = default;
    };

    /// Terms owned by an explicitly registered user family adapter.
    struct CustomInstrumentTerms {
        std::string family_key; ///< Stable adapter key selected by the run configuration.
        std::string normalized_metadata; ///< Adapter-owned serialized metadata; not interpreted by core accounting.
        friend bool operator==(const CustomInstrumentTerms&, const CustomInstrumentTerms&) = default;
    };

    /// Strongly typed family-specific terms stored alongside a common terms envelope.
    using InstrumentFamilyTerms = std::variant<StockInstrumentTerms, FuturesInstrumentTerms,
        OptionInstrumentTerms, DeliverableSpotTerms, RollingSpotTerms,
        NonDeliverableForwardTerms, CustomInstrumentTerms>;

}  // namespace orvyquant

#endif
