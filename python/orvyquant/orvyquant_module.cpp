#include <nanobind/nanobind.h>
#include <nanobind/stl/string.h>

#include <cstdint>
#include <string>
#include <string_view>

#include "orvyquant/domain/headers/pricing/decimal_price.hpp"

namespace nb = nanobind;

namespace {

    orvyquant::PriceScale make_price_scale(const nb::handle decimal_places) {
        if (!nb::isinstance<nb::int_>(decimal_places) ||
            nb::isinstance<nb::bool_>(decimal_places)) {
            throw nb::type_error("decimal_places must be an integer, not a boolean");
        }

        const auto places = nb::cast<std::int64_t>(decimal_places);
        const auto scale = orvyquant::PriceScale::from_decimal_places(places);
        if (!scale) {
            throw nb::value_error("decimal_places must be between 0 and 18");
        }
        return *scale;
    }

    const char *error_message(const orvyquant::DecimalPriceError error) noexcept {
        switch (error) {
        case orvyquant::DecimalPriceError::InvalidSyntax:
            return "invalid decimal price syntax";
        case orvyquant::DecimalPriceError::ExcessPrecision:
            return "decimal price exceeds the requested scale";
        case orvyquant::DecimalPriceError::OutOfRange:
            return "decimal price is outside the signed 64-bit range";
        }
        return "unknown decimal price error";
    }

    orvyquant::Price parse_price(const std::string &text, const orvyquant::PriceScale scale) {
        auto result = orvyquant::parse_decimal_price(std::string_view{text}, scale);
        if (!result) {
            throw nb::value_error(error_message(result.error()));
        }
        return result.value();
    }

} // namespace

// The nanobind entrypoint macro emits the required CPython module initialization glue.
// NOLINTNEXTLINE
NB_MODULE(orvyquant, module) {
    module.doc() = "Nanobind access to OrvyQuant's exact fixed-point pricing types.";

    nb::class_<orvyquant::PriceScale>(module, "PriceScale")
            .def_static("from_decimal_places", &make_price_scale, nb::arg("decimal_places"))
            .def_prop_ro("decimal_places", &orvyquant::PriceScale::decimal_places);

    nb::class_<orvyquant::Price>(module, "Price")
            .def_prop_ro("scaled_units", &orvyquant::Price::scaled_units)
            .def("__repr__", [](const orvyquant::Price &price) {
                return "Price(scaled_units=" + std::to_string(price.scaled_units()) + ")";
            });

    module.def(
            "parse_decimal_price",
            &parse_price,
            nb::arg("text"),
            nb::arg("scale"),
            "Parse exact decimal text using an explicit instrument price scale.");
}
