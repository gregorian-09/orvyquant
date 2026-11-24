#include "orvyquant/domain/headers/instruments/stock_terms.hpp"

#include "orvyquant/domain/headers/common/quantity.hpp"
#include "orvyquant/domain/headers/instruments/instrument.hpp"

#include <cstdint>
#include <cstdio>
#include <limits>
#include <type_traits>

namespace {

    using orvyquant::AssetClass;
    using orvyquant::CurrencyId;
    using orvyquant::Instrument;
    using orvyquant::Price;
    using orvyquant::PriceScale;
    using orvyquant::Quantity;
    using orvyquant::StockTerms;
    using orvyquant::Symbol;

    constexpr CurrencyId eur{7};
    constexpr CurrencyId gbp{8};
    constexpr CurrencyId hkd{11};
    constexpr CurrencyId rmb{12};

    template <typename Currency, typename Scale>
    concept AcceptsStockTerms = requires(Currency currency, Scale scale) {
        StockTerms::from_share_decimal_places(currency, scale);
    };

    static_assert(AcceptsStockTerms<CurrencyId, int>);
    static_assert(AcceptsStockTerms<CurrencyId, std::uint64_t>);
    static_assert(!AcceptsStockTerms<CurrencyId, bool>);
    static_assert(!AcceptsStockTerms<CurrencyId, double>);
    static_assert(!AcceptsStockTerms<std::uint32_t, int>);
    static_assert(!std::is_default_constructible_v<StockTerms>);

    constexpr auto whole_shares = StockTerms::from_share_decimal_places(eur, 0).value();
    static_assert(whole_shares.share_decimal_places() == 0 && whole_shares.units_per_share() == 1);
    constexpr auto millionths = StockTerms::from_share_decimal_places(eur, 6u).value();
    static_assert(millionths.share_decimal_places() == 6 && millionths.units_per_share() == 1'000'000);
    constexpr auto finest = StockTerms::from_share_decimal_places(gbp, 18).value();
    static_assert(finest.units_per_share() == 1'000'000'000'000'000'000ULL);
    static_assert(finest.pricing_currency_id() == gbp && finest.share_decimal_places() == 18);
    static_assert(!StockTerms::from_share_decimal_places(eur, -1));
    static_assert(!StockTerms::from_share_decimal_places(eur, 19u));
    static_assert(!StockTerms::from_share_decimal_places(eur, 256));
    static_assert(!StockTerms::from_share_decimal_places(eur, std::numeric_limits<std::uint64_t>::max()));

    constexpr bool interprets_fractional_shares_separately_from_prices(const int share_scale) {
        constexpr Instrument instrument{
            .symbol = Symbol::parse("EXAMPLE").value(),
            .asset_class = AssetClass::Stock,
            .price_scale = PriceScale::from_decimal_places(2).value(),
        };
        constexpr auto price = Price::from_scaled_units(2'000).value();
        constexpr auto quantity = Quantity::from_scaled_units(1'500).value();
        const auto terms = StockTerms::from_share_decimal_places(eur, share_scale);
        if (!terms || terms->pricing_currency_id() != eur || terms->share_decimal_places() != 3 ||
            terms->units_per_share() != 1'000 || instrument.price_scale.decimal_places() != 2) {
            return false;
        }

        // The exact fixture is EUR 20.00 per share times 1.5 shares, in cents.
        const auto price_cents = static_cast<std::uint64_t>(price.scaled_units());
        return price_cents * quantity.scaled_units() / terms->units_per_share() == 3'000;
    }

    constexpr bool distinct_trading_currencies_can_share_a_quantity_convention(const int share_scale) {
        const auto hkd_line = StockTerms::from_share_decimal_places(hkd, share_scale);
        const auto rmb_line = StockTerms::from_share_decimal_places(rmb, share_scale);
        constexpr auto shares = Quantity::from_scaled_units(100).value();
        return hkd_line && rmb_line &&
               hkd_line->pricing_currency_id() == hkd && rmb_line->pricing_currency_id() == rmb &&
               shares.scaled_units() / hkd_line->units_per_share() == 100 &&
               shares.scaled_units() / rmb_line->units_per_share() == 100;
    }

    static_assert(interprets_fractional_shares_separately_from_prices(3));
    static_assert(distinct_trading_currencies_can_share_a_quantity_convention(0));

}  // namespace

int main() {
    const volatile int runtime_scale = 3;
    const int share_scale = runtime_scale;
    if (!interprets_fractional_shares_separately_from_prices(share_scale) ||
        !distinct_trading_currencies_can_share_a_quantity_convention(share_scale - 3) ||
        StockTerms::from_share_decimal_places(eur, share_scale + 16)) {
        std::fputs("Stock terms did not preserve the currency and share-quantity convention\n", stderr);
        return 1;
    }
}
