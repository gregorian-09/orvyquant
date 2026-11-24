#include "orvyquant/domain/headers/instruments/instrument_catalog.hpp"

#include <cstdint>

int main() {
    using orvyquant::AssetClass;
    using orvyquant::Instrument;
    using orvyquant::InstrumentCatalog;
    using orvyquant::InstrumentId;
    using orvyquant::PriceScale;
    using orvyquant::Symbol;

    constexpr InstrumentId first_id{1};
    constexpr InstrumentId second_id{2};
    constexpr auto symbol = Symbol::parse("EXAMPLE").value();
    constexpr Instrument first{symbol, AssetClass::Stock, PriceScale::from_decimal_places(2).value()};
    constexpr Instrument second{symbol, AssetClass::Future, PriceScale::from_decimal_places(4).value()};

    InstrumentCatalog catalog;
    if (catalog.find(first_id) != nullptr || !catalog.insert(first_id, first)) {
        return 1;
    }

    const auto* first_definition = catalog.find(first_id);
    if (first_definition == nullptr || catalog.insert(first_id, second) ||
        !catalog.insert(second_id, second)) {
        return 1;
    }

    for (std::uint32_t id = 3; id < 128; ++id) {
        if (!catalog.insert(InstrumentId{id}, second)) {
            return 1;
        }
    }

    if (catalog.find(first_id) != first_definition ||
        first_definition->asset_class != AssetClass::Stock ||
        first_definition->price_scale.decimal_places() != 2) {
        return 1;
    }

    const auto* second_definition = catalog.find(second_id);
    if (second_definition == nullptr || second_definition->asset_class != AssetClass::Future ||
        second_definition->price_scale.decimal_places() != 4 ||
        second_definition->symbol.view() != first_definition->symbol.view()) {
        return 1;
    }

    return 0;
}
