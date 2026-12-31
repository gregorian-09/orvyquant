#include <nanobind/nanobind.h>
#include <nanobind/stl/optional.h>
#include <nanobind/stl/string.h>

#include <chrono>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

#include "orvyquant/domain/headers/pricing/decimal_price.hpp"
#include "orvyquant/domain/headers/common/quantity.hpp"
#include "orvyquant/domain/headers/market_data/bar_event.hpp"
#include "orvyquant/domain/headers/market_data/bar_open_event.hpp"
#include "orvyquant/domain/headers/market_data/ohlc_bar.hpp"
#include "orvyquant/domain/headers/replay/replay_event.hpp"

namespace nb = nanobind;

namespace {

    /**
     * @brief Validates a Python decimal scale before calling the domain factory.
     * @param decimal_places Integer count of digits after the decimal point.
     * @return A scale in the inclusive range 0 through 18.
     * @throws TypeError If the input is not an integer or is a boolean.
     * @throws ValueError If the input is outside the supported range.
     */
    orvyquant::PriceScale make_price_scale(const nb::handle decimal_places) {
        if (!nb::isinstance<nb::int_>(decimal_places) ||
            nb::isinstance<nb::bool_>(decimal_places)) {
            throw nb::type_error("decimal_places must be an integer, not a boolean");
        }

        const auto places = PyLong_AsLongLong(decimal_places.ptr());
        if (places == -1 && PyErr_Occurred() != nullptr) {
            PyErr_Clear();
            throw nb::value_error("decimal_places must be between 0 and 18");
        }
        if (places < 0 || places > orvyquant::PriceScale::max_decimal_places) {
            throw nb::value_error("decimal_places must be between 0 and 18");
        }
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

    /**
     * @brief Converts a Python integer to signed units without narrowing overflow.
     * @param value Integer input; Python booleans are rejected.
     * @return The signed 64-bit value.
     * @throws TypeError If `value` is a boolean.
     * @throws OverflowError If `value` is outside the signed 64-bit range.
     */
    std::int64_t checked_python_integer(const nb::int_ &value) {
        if (nb::isinstance<nb::bool_>(value)) {
            throw nb::type_error("integer value must not be a boolean");
        }
        const auto units = PyLong_AsLongLong(value.ptr());
        if (units == -1 && PyErr_Occurred() != nullptr) {
            throw nb::python_error();
        }
        return units;
    }

    /**
     * @brief Converts a nonnegative Python integer to unsigned quantity units.
     * @param value Integer input; Python booleans are rejected.
     * @return The unsigned 64-bit value.
     * @throws TypeError If `value` is a boolean.
     * @throws ValueError If `value` is negative.
     * @throws OverflowError If `value` exceeds the unsigned 64-bit range.
     */
    std::uint64_t checked_python_unsigned_integer(const nb::int_ &value) {
        if (nb::isinstance<nb::bool_>(value)) {
            throw nb::type_error("integer value must not be a boolean");
        }
        const nb::int_ zero{0};
        const auto is_negative = PyObject_RichCompareBool(value.ptr(), zero.ptr(), Py_LT);
        if (is_negative < 0) {
            throw nb::python_error();
        }
        if (is_negative > 0) {
            throw nb::value_error("integer value must be nonnegative");
        }
        const auto units = PyLong_AsUnsignedLongLong(value.ptr());
        if (units == std::numeric_limits<std::uint64_t>::max() &&
            PyErr_Occurred() != nullptr) {
            throw nb::python_error();
        }
        return units;
    }

    /// @brief Validates an integer against the `InstrumentId` unsigned 32-bit representation.
    std::uint32_t instrument_id_value(const nb::int_ &value) {
        const auto id = checked_python_unsigned_integer(value);
        if (id > std::numeric_limits<std::uint32_t>::max()) {
            throw nb::value_error("instrument_id must fit an unsigned 32-bit value");
        }
        return static_cast<std::uint32_t>(id);
    }

    /** @brief Interprets signed Unix-epoch nanoseconds as a market timestamp. */
    orvyquant::MarketTimestamp timestamp_from_nanoseconds(const nb::int_ &value) {
        const auto count = checked_python_integer(value);
        return orvyquant::MarketTimestamp{std::chrono::nanoseconds{count}};
    }

    /** @brief Constructs a quantity after validating its full unsigned unit range. */
    orvyquant::Quantity quantity_from_scaled_units(const nb::int_ &value) {
        const auto units = checked_python_unsigned_integer(value);
        const auto quantity = orvyquant::Quantity::from_scaled_units(units);
        if (!quantity) {
            throw nb::value_error("quantity units are outside the unsigned 64-bit range");
        }
        return *quantity;
    }

    /** @brief Returns the signed nanosecond count since the Unix epoch. */
    std::int64_t timestamp_nanoseconds(const orvyquant::MarketTimestamp &timestamp) noexcept {
        return timestamp.time_since_epoch().count();
    }

    /** @brief Uses the domain factory to reject empty or reversed intervals. */
    orvyquant::BarInterval make_bar_interval(const orvyquant::MarketTimestamp &start,
                                             const orvyquant::MarketTimestamp &end) {
        const auto interval = orvyquant::BarInterval::from_bounds(start, end);
        if (!interval) {
            throw nb::value_error("bar interval end must be after its start");
        }
        return *interval;
    }

    /** @brief Creates a completed bar event only when the bar is available at its end. */
    orvyquant::BarEvent make_bar_event(const nb::int_ &instrument_id,
                                       const orvyquant::BarInterval &interval,
                                       const orvyquant::MarketTimestamp &available_at,
                                       const orvyquant::OhlcBar &bar) {
        const auto event = orvyquant::BarEvent::from_observation(
                orvyquant::InstrumentId{instrument_id_value(instrument_id)}, interval,
                available_at, bar);
        if (!event) {
            throw nb::value_error("completed bar is not available by its interval end");
        }
        return *event;
    }

    /** @brief Applies core source-availability validation to a replay payload. */
    orvyquant::ReplayEvent make_replay_event(const orvyquant::ReplayPayload &payload,
                                             const orvyquant::MarketTimestamp available_at) {
        const auto event = orvyquant::ReplayEvent::from_payload(payload, available_at);
        if (!event) {
            throw nb::value_error("replay event is unavailable before its source time");
        }
        return *event;
    }

    /** @brief Parses decimal text using the caller's explicit price scale. */
    orvyquant::Price parse_price(const std::string &text, const orvyquant::PriceScale scale) {
        auto result = orvyquant::parse_decimal_price(std::string_view{text}, scale);
        if (!result) {
            throw nb::value_error(error_message(result.error()));
        }
        return result.value();
    }

} // namespace

/**
 * @brief Registers OrvyQuant's exact pricing, market-data, and replay input values.
 * @note Replay-event constructors retain availability validation to prevent look-ahead.
 */
// NOLINTNEXTLINE
NB_MODULE(orvyquant, module) {
    module.doc() = "Nanobind access to OrvyQuant's exact fixed-point pricing types.";

    nb::class_<orvyquant::PriceScale>(module, "PriceScale")
            .def_static("from_decimal_places", &make_price_scale, nb::arg("decimal_places"))
            .def_prop_ro("decimal_places", &orvyquant::PriceScale::decimal_places);

    nb::class_<orvyquant::Price>(module, "Price")
            .def_static(
                    "from_scaled_units",
                    [](const nb::int_ &units) {
                        const auto signed_units = checked_python_integer(units);
                        const auto price = orvyquant::Price::from_scaled_units(signed_units);
                        if (!price) {
                            throw nb::value_error(
                                    "price units are outside the signed 64-bit range");
                        }
                        return *price;
                    },
                    nb::arg("units"),
                    "Create a price from its signed integer units.")
            .def_prop_ro("scaled_units", &orvyquant::Price::scaled_units)
            .def("__repr__", [](const orvyquant::Price &price) {
                return "Price(scaled_units=" + std::to_string(price.scaled_units()) + ")";
            });

    nb::class_<orvyquant::MarketTimestamp>(module, "MarketTimestamp")
            .def_static("from_unix_nanoseconds", &timestamp_from_nanoseconds,
                        nb::arg("unix_nanoseconds"))
            .def_prop_ro("unix_nanoseconds", &timestamp_nanoseconds);

    nb::class_<orvyquant::Quantity>(module, "Quantity")
            .def_static("from_scaled_units", &quantity_from_scaled_units, nb::arg("units"))
            .def_prop_ro("scaled_units", &orvyquant::Quantity::scaled_units);

    nb::class_<orvyquant::BarInterval>(module, "BarInterval")
            .def_static("from_bounds", &make_bar_interval, nb::arg("start"), nb::arg("end"))
            .def_prop_ro("start", &orvyquant::BarInterval::start)
            .def_prop_ro("end", &orvyquant::BarInterval::end)
            .def("contains", &orvyquant::BarInterval::contains, nb::arg("timestamp"))
            .def("is_complete_at", &orvyquant::BarInterval::is_complete_at,
                 nb::arg("timestamp"));

    nb::class_<orvyquant::OhlcBar>(module, "OhlcBar")
            .def(nb::new_([](const orvyquant::Price &open, const orvyquant::Price &high,
                             const orvyquant::Price &low, const orvyquant::Price &close,
                             const std::optional<orvyquant::Quantity> &volume) {
                     return orvyquant::OhlcBar{.open = open,
                                               .high = high,
                                               .low = low,
                                               .close = close,
                                               .volume = volume};
                 }),
                 nb::arg("open"), nb::arg("high"), nb::arg("low"), nb::arg("close"),
                 nb::arg("volume") = nb::none())
            .def_prop_ro("open", [](const orvyquant::OhlcBar &bar) { return bar.open; })
            .def_prop_ro("high", [](const orvyquant::OhlcBar &bar) { return bar.high; })
            .def_prop_ro("low", [](const orvyquant::OhlcBar &bar) { return bar.low; })
            .def_prop_ro("close", [](const orvyquant::OhlcBar &bar) { return bar.close; })
            .def_prop_ro("volume", [](const orvyquant::OhlcBar &bar) { return bar.volume; })
            .def("has_consistent_prices", &orvyquant::OhlcBar::has_consistent_prices);

    nb::class_<orvyquant::MarketEvent>(module, "MarketEvent")
            .def(nb::new_([](const orvyquant::MarketTimestamp &timestamp,
                             const orvyquant::Price &price, const nb::int_ &instrument_id) {
                     return orvyquant::MarketEvent{
                             .timestamp = timestamp,
                             .price = price,
                             .instrument_id =
                                     orvyquant::InstrumentId{instrument_id_value(instrument_id)}};
                 }),
                 nb::arg("timestamp"), nb::arg("price"), nb::arg("instrument_id"))
            .def_prop_ro("timestamp", [](const orvyquant::MarketEvent &event) {
                return event.timestamp;
            })
            .def_prop_ro("price", [](const orvyquant::MarketEvent &event) { return event.price; })
            .def_prop_ro("instrument_id", [](const orvyquant::MarketEvent &event) {
                return static_cast<std::uint32_t>(event.instrument_id);
            });

    nb::class_<orvyquant::BarEvent>(module, "BarEvent")
            .def_static("from_observation", &make_bar_event, nb::arg("instrument_id"),
                        nb::arg("interval"), nb::arg("available_at"), nb::arg("bar"))
            .def_prop_ro("instrument_id", [](const orvyquant::BarEvent &event) {
                return static_cast<std::uint32_t>(event.instrument_id());
            })
            .def_prop_ro("interval", &orvyquant::BarEvent::interval)
            .def_prop_ro("available_at", &orvyquant::BarEvent::available_at)
            .def_prop_ro("bar", [](const orvyquant::BarEvent &event) { return event.bar(); });

    nb::class_<orvyquant::BarOpenEvent>(module, "BarOpenEvent")
            .def(nb::new_([](const orvyquant::MarketTimestamp &starts_at,
                             const orvyquant::Price &price, const nb::int_ &instrument_id) {
                     return orvyquant::BarOpenEvent{
                             .starts_at = starts_at,
                             .price = price,
                             .instrument_id =
                                     orvyquant::InstrumentId{instrument_id_value(instrument_id)}};
                 }),
                 nb::arg("starts_at"), nb::arg("price"), nb::arg("instrument_id"))
            .def_prop_ro("starts_at", [](const orvyquant::BarOpenEvent &event) {
                return event.starts_at;
            })
            .def_prop_ro("price", [](const orvyquant::BarOpenEvent &event) { return event.price; })
            .def_prop_ro("instrument_id", [](const orvyquant::BarOpenEvent &event) {
                return static_cast<std::uint32_t>(event.instrument_id);
            });

    nb::class_<orvyquant::ReplayEvent>(module, "ReplayEvent")
            .def_static("from_market_event", [](const orvyquant::MarketEvent &event, const orvyquant::MarketTimestamp available_at) {
                            const orvyquant::ReplayPayload payload{event};
                            return make_replay_event(payload, available_at); }, nb::arg("event"), nb::arg("available_at"))
            .def_static("from_bar_event", [](const orvyquant::BarEvent &event, const orvyquant::MarketTimestamp available_at) {
                            const orvyquant::ReplayPayload payload{event};
                            return make_replay_event(payload, available_at); }, nb::arg("event"), nb::arg("available_at"))
            .def_static("from_bar_open_event", [](const orvyquant::BarOpenEvent &event, const orvyquant::MarketTimestamp available_at) {
                            const orvyquant::ReplayPayload payload{event};
                            return make_replay_event(payload, available_at); }, nb::arg("event"), nb::arg("available_at"))
            .def_prop_ro("available_at", &orvyquant::ReplayEvent::available_at)
            .def_prop_ro("payload_kind", [](const orvyquant::ReplayEvent &event) {
                if (std::holds_alternative<orvyquant::MarketEvent>(event.payload())) {
                    return "market";
                }
                if (std::holds_alternative<orvyquant::BarEvent>(event.payload())) {
                    return "bar";
                }
                if (std::holds_alternative<orvyquant::BarOpenEvent>(event.payload())) {
                    return "bar_open";
                }
                return "other"; })
            .def("market_event", [](const orvyquant::ReplayEvent &event) {
                const auto *payload = std::get_if<orvyquant::MarketEvent>(&event.payload());
                if (payload == nullptr) {
                    throw nb::value_error("replay event does not contain a market event");
                }
                return *payload; })
            .def("bar_event", [](const orvyquant::ReplayEvent &event) {
                const auto *payload = std::get_if<orvyquant::BarEvent>(&event.payload());
                if (payload == nullptr) {
                    throw nb::value_error("replay event does not contain a bar event");
                }
                return *payload; })
            .def("bar_open_event", [](const orvyquant::ReplayEvent &event) {
                const auto *payload = std::get_if<orvyquant::BarOpenEvent>(&event.payload());
                if (payload == nullptr) {
                    throw nb::value_error("replay event does not contain a bar-open event");
                }
                return *payload; });

    module.def(
            "parse_decimal_price",
            &parse_price,
            nb::arg("text"),
            nb::arg("scale"),
            "Parse exact decimal text using an explicit instrument price scale.");
}
