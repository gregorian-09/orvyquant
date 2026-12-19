#ifndef ORVYQUANT_DOMAIN_INSTRUMENT_TERMS_HPP
#define ORVYQUANT_DOMAIN_INSTRUMENT_TERMS_HPP

#include "orvyquant/domain/headers/common/currency_id.hpp"
#include "orvyquant/domain/headers/common/market_timestamp.hpp"
#include "orvyquant/domain/headers/common/quantity.hpp"
#include "orvyquant/domain/headers/common/result.hpp"
#include "orvyquant/domain/headers/instruments/instrument.hpp"
#include "orvyquant/domain/headers/instruments/instrument_family_terms.hpp"
#include "orvyquant/domain/headers/instruments/instrument_term_ids.hpp"
#include "orvyquant/domain/headers/instruments/tick_size.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <ranges>
#include <type_traits>
#include <utility>
#include <vector>

namespace orvyquant {

    /// A calendar reference carried by normalized instrument terms.
    struct InstrumentCalendarReference {
        CalendarId id;     ///< Calendar in the caller's run mapping.
        CalendarKind kind; ///< Calendar's separate trading or settlement role.
        friend constexpr bool operator==(const InstrumentCalendarReference &,
                                         const InstrumentCalendarReference &) noexcept = default;
    };

    /// Price and quantity rules active during a terms revision's effective interval.
    struct InstrumentTradingRules {
        MarketTimestamp effective_at;                   ///< Inclusive start of this rule interval.
        std::optional<MarketTimestamp> effective_until; ///< Exclusive end, when supplied.
        std::optional<TickSize> tick_size;              ///< Missing means the selected model supplies no tick validation.
        std::optional<Quantity> quantity_increment;     ///< Missing means the selected model supplies no increment validation.
        friend constexpr bool operator==(const InstrumentTradingRules &,
                                         const InstrumentTradingRules &) noexcept = default;
    };

    /// Common normalized terms shared by instrument families.
    struct CommonInstrumentTerms {
        InstrumentId instrument_id;                         ///< Stable catalog identity for this simulation.
        AssetClass asset_class;                             ///< Broad classification; family terms remain separately typed.
        CurrencyId pricing_currency_id;                     ///< Currency of normalized prices and per-unit values.
        PriceScale price_scale;                             ///< Decimal scale used by normalized prices.
        QuantityUnitId quantity_unit_id;                    ///< Meaning of one whole share, contract, lot, or other quantity unit.
        std::uint8_t quantity_decimal_places;               ///< Decimal places in the adapter-normalized quantity units.
        std::vector<InstrumentCalendarReference> calendars; ///< Applicable calendars; trading and settlement stay distinct.
        std::vector<InstrumentTradingRules> trading_rules;  ///< Effective tick and quantity-increment schedule.

        /**
         * @brief Finds a scheduled rule set active at an effective time.
         * @param at Time in the same simulation clock as the revision.
         * @return A borrowed rule set or `nullptr` before the first scheduled interval.
         */
        [[nodiscard]] const InstrumentTradingRules *rules_at(const MarketTimestamp at) const noexcept {
            const InstrumentTradingRules *selected = nullptr;
            for (const auto &rules : trading_rules) {
                if (rules.effective_at <= at && (!rules.effective_until || at < *rules.effective_until) &&
                    (selected == nullptr || rules.effective_at > selected->effective_at)) {
                    selected = &rules;
                }
            }
            return selected;
        }

        /// Tests the active price increment; an absent rule or tick leaves it unconstrained.
        [[nodiscard]] bool allows_price(const Price price, const MarketTimestamp at) const noexcept {
            const auto *rules = rules_at(at);
            return (rules == nullptr) || !rules->tick_size || rules->tick_size->is_on_tick(price);
        }

        /// Tests the active quantity increment; absent rules leave quantity precision unconstrained.
        [[nodiscard]] bool allows_quantity(const Quantity quantity,
                                           const MarketTimestamp at) const noexcept {
            const auto *rules = rules_at(at);
            return quantity.scaled_units() != 0 &&
                   ((rules == nullptr) || !rules->quantity_increment ||
                    (rules->quantity_increment->scaled_units() != 0 &&
                     quantity.scaled_units() % rules->quantity_increment->scaled_units() == 0));
        }

        friend bool operator==(const CommonInstrumentTerms &, const CommonInstrumentTerms &) = default;
    };

    /// Identifies one immutable, point-in-time version of common instrument terms.
    struct InstrumentTermsRevision {
        CommonInstrumentTerms terms;                    ///< Normalized family-independent terms.
        InstrumentFamilyTerms family_terms;             ///< Family-specific contract terms.
        std::uint64_t version;                          ///< Monotonic version assigned by the adapter within this instrument.
        MarketTimestamp known_at;                       ///< Earliest replay time at which this version may be observed.
        MarketTimestamp effective_at;                   ///< Inclusive start of the version's economic validity.
        std::optional<MarketTimestamp> effective_until; ///< Exclusive end of the version's validity.
        friend bool operator==(const InstrumentTermsRevision &, const InstrumentTermsRevision &) = default;
    };

    /// Errors reported while adding or selecting a terms revision.
    enum class InstrumentTermsError : std::uint8_t {
        InvalidEffectiveInterval, ///< An end time is not later than its start.
        InvalidQuantityScale,     ///< The normalized quantity scale exceeds the exact decimal limit.
        InvalidVersion,           ///< Terms revisions use a nonzero caller-assigned version.
        DuplicateVersion,         ///< The instrument and version pair already exists.
        UnknownInstrument,        ///< No known revision covers the requested point in time.
        FamilyMismatch,           ///< Family terms do not match the common asset classification.
        InvalidFamilyTerms,       ///< A required family term or interval is invalid.
    };

    /**
     * @brief Stores immutable common terms revisions for point-in-time replay.
     *
     * A query selects only revisions known by `known_at` and effective at
     * `effective_at`. If corrections overlap, the latest known revision wins;
     * ties use the greatest adapter-supplied version. Returned pointers remain
     * valid for the catalog lifetime because entries are stored in ordered
     * nodes and revisions are never erased.
     */
    class InstrumentTermsCatalog {
    public:
        /**
         * @brief Adds one immutable revision.
         * @param revision Terms and their independent knowledge/effective times.
         * @return Success or a structural validation error.
         * @throws std::bad_alloc If catalog storage cannot grow.
         */
        [[nodiscard]] Result<void, InstrumentTermsError> insert(
                InstrumentTermsRevision revision) {
            using Outcome = Result<void, InstrumentTermsError>;
            if (revision.effective_until && *revision.effective_until <= revision.effective_at) {
                return Outcome::failure(InstrumentTermsError::InvalidEffectiveInterval);
            }
            if (revision.version == 0) {
                return Outcome::failure(InstrumentTermsError::InvalidVersion);
            }
            if (revision.terms.quantity_decimal_places > max_quantity_decimal_places) {
                return Outcome::failure(InstrumentTermsError::InvalidQuantityScale);
            }
            if (revision.terms.asset_class != AssetClass::Forex &&
                revision.terms.asset_class != AssetClass::Stock &&
                revision.terms.asset_class != AssetClass::Option &&
                revision.terms.asset_class != AssetClass::Future &&
                revision.terms.asset_class != AssetClass::Other) {
                return Outcome::failure(InstrumentTermsError::InvalidFamilyTerms);
            }
            if (std::ranges::any_of(revision.terms.calendars, [](const auto &calendar) {
                    return calendar.kind != CalendarKind::Trading &&
                           calendar.kind != CalendarKind::Settlement;
                })) {
                return Outcome::failure(InstrumentTermsError::InvalidFamilyTerms);
            }
            if (!family_matches(revision.terms.asset_class, revision.family_terms)) {
                return Outcome::failure(InstrumentTermsError::FamilyMismatch);
            }
            if (!valid_family_terms(revision.terms, revision.family_terms)) {
                return Outcome::failure(InstrumentTermsError::InvalidFamilyTerms);
            }
            const auto &rules = revision.terms.trading_rules;
            if (std::ranges::any_of(rules, [](const auto &rule) {
                    return (rule.effective_until && *rule.effective_until <= rule.effective_at) ||
                           (rule.quantity_increment && rule.quantity_increment->scaled_units() == 0);
                }) ||
                std::ranges::any_of(rules, [&rules](const auto &rule) {
                    return std::ranges::any_of(rules, [&rule](const auto &other) {
                        if (&rule == &other) {
                            return false;
                        }
                        const bool left_before_right_end = !other.effective_until ||
                                                           rule.effective_at < *other.effective_until;
                        const bool right_before_left_end = !rule.effective_until ||
                                                           other.effective_at < *rule.effective_until;
                        return left_before_right_end && right_before_left_end;
                    });
                })) {
                return Outcome::failure(InstrumentTermsError::InvalidEffectiveInterval);
            }
            const auto instrument_id = revision.terms.instrument_id;
            const auto version = revision.version;
            auto instrument = revisions_.find(instrument_id);
            if (instrument == revisions_.end()) {
                std::map<std::uint64_t, InstrumentTermsRevision> versions;
                versions.emplace(version, std::move(revision));
                revisions_.emplace(instrument_id, std::move(versions));
                return Outcome::success();
            }
            if (!instrument->second.emplace(version, std::move(revision)).second) {
                return Outcome::failure(InstrumentTermsError::DuplicateVersion);
            }
            return Outcome::success();
        }

        /**
         * @brief Selects the best revision visible at a simulation point.
         * @param instrument_id Stable ID from this run's catalog.
         * @param known_at Latest knowledge time available to the caller.
         * @param effective_at Effective time whose terms are requested.
         * @return A borrowed revision or `UnknownInstrument` when none applies.
         */
        [[nodiscard]] Result<const InstrumentTermsRevision *, InstrumentTermsError> find(
                const InstrumentId instrument_id, const MarketTimestamp known_at,
                const MarketTimestamp effective_at) const noexcept {
            using Outcome = Result<const InstrumentTermsRevision *, InstrumentTermsError>;
            const auto instrument = revisions_.find(instrument_id);
            if (instrument == revisions_.end()) {
                return Outcome::failure(InstrumentTermsError::UnknownInstrument);
            }

            const InstrumentTermsRevision *selected = nullptr;
            for (const auto &[version, revision] : instrument->second) {
                (void)version;
                const bool effective = revision.effective_at <= effective_at &&
                                       (!revision.effective_until || effective_at < *revision.effective_until);
                if (revision.known_at <= known_at && effective &&
                    (selected == nullptr || revision.known_at > selected->known_at ||
                     (revision.known_at == selected->known_at && revision.version > selected->version))) {
                    selected = &revision;
                }
            }
            return (selected != nullptr) ? Outcome::success(selected)
                                         : Outcome::failure(InstrumentTermsError::UnknownInstrument);
        }

    private:
        [[nodiscard]] static bool has_calendar(const CommonInstrumentTerms &common,
                                               const CalendarId id, const CalendarKind kind) noexcept {
            return std::ranges::any_of(common.calendars, [id, kind](const auto &calendar) {
                return calendar.id == id && calendar.kind == kind;
            });
        }

        [[nodiscard]] static bool family_matches(const AssetClass asset_class,
                                                 const InstrumentFamilyTerms &family) noexcept {
            if (family.valueless_by_exception()) {
                return false;
            }
            try {
                return std::visit([asset_class]<typename Family>(const Family &) {
                    if constexpr (std::is_same_v<Family, StockInstrumentTerms>) {
                        return asset_class == AssetClass::Stock;
                    } else if constexpr (std::is_same_v<Family, FuturesInstrumentTerms>) {
                        return asset_class == AssetClass::Future;
                    } else if constexpr (std::is_same_v<Family, OptionInstrumentTerms>) {
                        return asset_class == AssetClass::Option;
                    } else if constexpr (std::is_same_v<Family, DeliverableSpotTerms> ||
                                         std::is_same_v<Family, RollingSpotTerms> ||
                                         std::is_same_v<Family, NonDeliverableForwardTerms>) {
                        return asset_class == AssetClass::Forex;
                    } else {
                        return true;
                    }
                },
                                  family);
            } catch (const std::bad_variant_access &) {
                return false;
            }
        }

        [[nodiscard]] static bool valid_family_terms(const CommonInstrumentTerms &common,
                                                     const InstrumentFamilyTerms &family) noexcept {
            if (family.valueless_by_exception()) {
                return false;
            }
            try {
                return std::visit([&common]<typename Family>(const Family &terms) {
                    if constexpr (std::is_same_v<Family, StockInstrumentTerms>) {
                        return terms.shares.pricing_currency_id() == common.pricing_currency_id &&
                               terms.shares.share_decimal_places() == common.quantity_decimal_places;
                    } else if constexpr (std::is_same_v<Family, FuturesInstrumentTerms>) {
                        return terms.contract_month.year > 0 &&
                               terms.contract_month.month >= 1 && terms.contract_month.month <= 12 &&
                               terms.multiplier.scaled_units() > 0 &&
                               (terms.settlement_type == FuturesSettlementType::Cash ||
                                terms.settlement_type == FuturesSettlementType::Physical ||
                                terms.settlement_type == FuturesSettlementType::AdapterDefined) &&
                               has_calendar(common, terms.settlement_calendar, CalendarKind::Settlement) &&
                               (!terms.delivery_from || !terms.delivery_until ||
                                *terms.delivery_from <= *terms.delivery_until);
                    } else if constexpr (std::is_same_v<Family, OptionInstrumentTerms>) {
                        return terms.underlying_id != common.instrument_id &&
                               terms.premium_multiplier > 0 &&
                               (terms.right == OptionRight::Call || terms.right == OptionRight::Put) &&
                               (terms.exercise_style == OptionExerciseStyle::American ||
                                terms.exercise_style == OptionExerciseStyle::European ||
                                terms.exercise_style == OptionExerciseStyle::Bermudan ||
                                terms.exercise_style == OptionExerciseStyle::AdapterDefined) &&
                               (terms.settlement_type == OptionSettlementType::Physical ||
                                terms.settlement_type == OptionSettlementType::Cash ||
                                terms.settlement_type == OptionSettlementType::AdapterDefined) &&
                               (terms.settlement_rounding == RoundingMode::TowardZero ||
                                terms.settlement_rounding == RoundingMode::AwayFromZero ||
                                terms.settlement_rounding == RoundingMode::HalfUp ||
                                terms.settlement_rounding == RoundingMode::HalfEven) &&
                               terms.expires_at >= terms.last_trading_at &&
                               terms.exercise_cutoff <= terms.expires_at &&
                               has_calendar(common, terms.settlement_calendar, CalendarKind::Settlement) &&
                               std::ranges::all_of(terms.deliverable, [&terms](const auto &leg) {
                                   return std::visit([&terms]<typename Leg>(const Leg &item) {
                                       if constexpr (std::is_same_v<Leg, OptionAssetDeliverable>) {
                                           return item.scaled_quantity != 0 &&
                                                  item.quantity_decimal_places <= max_quantity_decimal_places;
                                       } else {
                                           return item.amount.currency_id() == terms.settlement_currency;
                                       }
                                   },
                                                     leg);
                               }) &&
                               (terms.settlement_type != OptionSettlementType::Physical || !terms.deliverable.empty());
                    } else if constexpr (std::is_same_v<Family, DeliverableSpotTerms>) {
                        return terms.base_currency != terms.quote_currency &&
                               (terms.quote_convention == FxQuoteConvention::QuoteCurrencyPerBase ||
                                terms.quote_convention == FxQuoteConvention::BaseCurrencyPerQuote) &&
                               common.pricing_currency_id ==
                                       (terms.quote_convention == FxQuoteConvention::QuoteCurrencyPerBase
                                                ? terms.quote_currency
                                                : terms.base_currency) &&
                               has_calendar(common, terms.settlement_calendar, CalendarKind::Settlement) &&
                               terms.local_cutoff >= std::chrono::seconds::zero() &&
                               terms.local_cutoff < std::chrono::hours{24};
                    } else if constexpr (std::is_same_v<Family, RollingSpotTerms>) {
                        return terms.spot.base_currency != terms.spot.quote_currency &&
                               (terms.spot.quote_convention == FxQuoteConvention::QuoteCurrencyPerBase ||
                                terms.spot.quote_convention == FxQuoteConvention::BaseCurrencyPerQuote) &&
                               common.pricing_currency_id ==
                                       (terms.spot.quote_convention == FxQuoteConvention::QuoteCurrencyPerBase
                                                ? terms.spot.quote_currency
                                                : terms.spot.base_currency) &&
                               has_calendar(common, terms.spot.settlement_calendar, CalendarKind::Settlement) &&
                               terms.spot.local_cutoff >= std::chrono::seconds::zero() &&
                               terms.spot.local_cutoff < std::chrono::hours{24};
                    } else if constexpr (std::is_same_v<Family, NonDeliverableForwardTerms>) {
                        return terms.notional.currency_id() == terms.notional_currency &&
                               terms.notional.scaled_units() > 0 && terms.agreed_rate.scaled_units() > 0 &&
                               has_calendar(common, terms.settlement_calendar, CalendarKind::Settlement);
                    } else {
                        return !terms.family_key.empty();
                    }
                },
                                  family);
            } catch (const std::bad_variant_access &) {
                return false;
            }
        }

        std::map<InstrumentId, std::map<std::uint64_t, InstrumentTermsRevision>> revisions_;
    };

    static_assert(std::is_trivially_copyable_v<InstrumentCalendarReference>);
    static_assert(std::is_trivially_copyable_v<InstrumentTradingRules>);

} // namespace orvyquant

#endif
