#include "orvyquant/domain/headers/instruments/instrument_alias.hpp"
#include "orvyquant/domain/headers/instruments/instrument_terms.hpp"

#include <chrono>
#include <cstdint>
#include <utility>

namespace {

    using namespace std::chrono_literals;
    using namespace orvyquant;

    constexpr CurrencyId usd{1};
    constexpr InstrumentId stock_id{10};
    constexpr InstrumentId other_stock_id{11};
    constexpr MarketTimestamp t0{0s};
    constexpr MarketTimestamp t5{5s};
    constexpr MarketTimestamp t10{10s};
    constexpr MarketTimestamp t15{15s};
    constexpr MarketTimestamp t20{20s};
    constexpr MarketTimestamp t30{30s};

    CommonInstrumentTerms common_stock_terms(const InstrumentId id) {
        return CommonInstrumentTerms{
            .instrument_id = id,
            .asset_class = AssetClass::Stock,
            .pricing_currency_id = usd,
            .price_scale = PriceScale::from_decimal_places(2).value(),
            .quantity_unit_id = QuantityUnitId{1},
            .quantity_decimal_places = 0,
            .calendars = {{CalendarId{1}, CalendarKind::Trading},
                          {CalendarId{2}, CalendarKind::Settlement}},
            .trading_rules = {InstrumentTradingRules{
                .effective_at = t0,
                .effective_until = t20,
                .tick_size = TickSize::from_increment(Price::from_scaled_units(5).value()),
                .quantity_increment = Quantity::from_scaled_units(5),
            }},
        };
    }

    InstrumentTermsRevision stock_revision(const InstrumentId id,
        const std::uint64_t version, const MarketTimestamp known_at,
        const MarketTimestamp effective_at,
        const std::optional<MarketTimestamp> effective_until = std::nullopt) {
        const auto shares = StockTerms::from_share_decimal_places(usd, 0).value();
        return InstrumentTermsRevision{
            .terms = common_stock_terms(id),
            .family_terms = StockInstrumentTerms{shares, ListingId{1}, VenueId{1}},
            .version = version,
            .known_at = known_at,
            .effective_at = effective_at,
            .effective_until = effective_until,
        };
    }

    /**
     * @brief Prevents a backdated terms correction from leaking before its knowledge time.
     * @details The later revision is economically effective at `t10` but is not visible until `t30`.
     */
    bool terms_lookup_obeys_both_clocks() {
        InstrumentTermsCatalog catalog;
        auto first = stock_revision(stock_id, 1, t0, t0, t20);
        auto corrected = stock_revision(stock_id, 2, t30, t10);
        if (!catalog.insert(std::move(first)) || !catalog.insert(std::move(corrected))) {
            return false;
        }
        const auto before_announcement = catalog.find(stock_id, t20, t15);
        const auto after_announcement = catalog.find(stock_id, t30, t15);
        const auto outside_validity = catalog.find(stock_id, t20, t20);
        return before_announcement && before_announcement.value()->version == 1 &&
               after_announcement && after_announcement.value()->version == 2 &&
               !outside_validity && outside_validity.error() == InstrumentTermsError::UnknownInstrument;
    }

    /**
     * @brief Enforces nonoverlapping, nonzero trading rules only at their stated time boundary.
     * @details A 0.05 tick and five-share increment must accept their exact multiples and reject nearby values.
     */
    bool trading_rules_are_point_in_time_and_checked() {
        const auto terms = common_stock_terms(stock_id);
        const auto tick = Price::from_scaled_units(10'005).value();
        const auto off_tick = Price::from_scaled_units(10'003).value();
        const auto multiple = Quantity::from_scaled_units(10).value();
        const auto off_increment = Quantity::from_scaled_units(6).value();
        const auto zero = Quantity::from_scaled_units(0).value();
        return terms.rules_at(t0) != nullptr && terms.rules_at(t20) == nullptr &&
               terms.allows_price(tick, t0) && !terms.allows_price(off_tick, t0) &&
               terms.allows_quantity(multiple, t0) &&
               !terms.allows_quantity(off_increment, t0) &&
               !terms.allows_quantity(zero, t0);
    }

    /**
     * @brief Rejects invalid term revisions before they enter the point-in-time catalog.
     * @details Covers zero versions, excessive quantity scale, overlapping rule intervals, and family mismatch.
     */
    bool invalid_term_revisions_are_not_registered() {
        InstrumentTermsCatalog catalog;
        auto zero_version = stock_revision(stock_id, 0, t0, t0);
        auto invalid_scale = stock_revision(stock_id, 1, t0, t0);
        invalid_scale.terms.quantity_decimal_places = 19;
        auto overlapping = stock_revision(stock_id, 2, t0, t0);
        overlapping.terms.trading_rules.push_back(InstrumentTradingRules{
            .effective_at = t10,
            .effective_until = t30,
            .tick_size = std::nullopt,
            .quantity_increment = std::nullopt,
        });
        auto wrong_family = stock_revision(stock_id, 3, t0, t0);
        wrong_family.family_terms = FuturesInstrumentTerms{
            .contract_month = {2026, 3},
            .multiplier = Money::from_scaled_units(usd, 5'000, 2).value(),
            .settlement_currency = usd,
            .settlement_calendar = CalendarId{2},
            .settlement_type = FuturesSettlementType::Cash,
            .settlement_model = InstrumentModelId{1},
            .first_position_at = std::nullopt,
            .first_notice_at = std::nullopt,
            .last_trade_at = std::nullopt,
            .delivery_from = std::nullopt,
            .delivery_until = std::nullopt,
            .official_settlement_source = {},
        };
        const auto z = catalog.insert(std::move(zero_version));
        const auto s = catalog.insert(std::move(invalid_scale));
        const auto o = catalog.insert(std::move(overlapping));
        const auto f = catalog.insert(std::move(wrong_family));
        return !z && z.error() == InstrumentTermsError::InvalidVersion &&
               !s && s.error() == InstrumentTermsError::InvalidQuantityScale &&
               !o && o.error() == InstrumentTermsError::InvalidEffectiveInterval &&
               !f && f.error() == InstrumentTermsError::FamilyMismatch &&
               !catalog.find(stock_id, t30, t30);
    }

    /**
     * @brief Resolves source aliases by their knowledge and effective intervals.
     * @details Vendor scopes remain distinct, while overlapping known aliases to different instruments are ambiguous.
     */
    bool alias_resolution_is_scoped_and_point_in_time() {
        InstrumentAliasCatalog aliases;
        if (!aliases.insert({stock_id, "ticker", "vendor-a", "XYZ", t0, t0, t10}) ||
            !aliases.insert({other_stock_id, "ticker", "vendor-a", "XYZ", t30, t10, std::nullopt}) ||
            !aliases.insert({other_stock_id, "ticker", "vendor-b", "XYZ", t0, t0, std::nullopt})) {
            return false;
        }
        const auto early = aliases.resolve("ticker", "vendor-a", "XYZ", t20, t5);
        const auto late = aliases.resolve("ticker", "vendor-a", "XYZ", t30, t10);
        const auto other_source = aliases.resolve("ticker", "vendor-b", "XYZ", t20, t10);
        const auto expired = aliases.resolve("ticker", "vendor-a", "XYZ", t20, t10);
        return early && early.value() == stock_id && late && late.value() == other_stock_id &&
               other_source && other_source.value() == other_stock_id &&
               !expired && expired.error() == InstrumentAliasError::UnknownAlias;
    }

    /**
     * @brief Detects ambiguous aliases only when both conflicting records are known and valid.
     * @details The catalog accepts source history; point-in-time resolution decides when identity is ambiguous.
     */
    bool conflicting_known_aliases_are_reported_as_ambiguous() {
        InstrumentAliasCatalog aliases;
        if (!aliases.insert({stock_id, "vendor-symbol", "source", "ABC", t0, t0, std::nullopt}) ||
            !aliases.insert({other_stock_id, "vendor-symbol", "source", "ABC", t0, t0, std::nullopt})) {
            return false;
        }
        const auto result = aliases.resolve("vendor-symbol", "source", "ABC", t0, t0);
        return !result && result.error() == InstrumentAliasError::AmbiguousAlias;
    }

}  // namespace

int main() {
    return terms_lookup_obeys_both_clocks() &&
                   trading_rules_are_point_in_time_and_checked() &&
                   invalid_term_revisions_are_not_registered() &&
                   alias_resolution_is_scoped_and_point_in_time() &&
                   conflicting_known_aliases_are_reported_as_ambiguous()
        ? 0 : 1;
}
