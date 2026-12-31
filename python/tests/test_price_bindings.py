import importlib.util
import os
import sys
import unittest
from pathlib import Path


def load_orvyquant_extension():
    workspace = os.environ["TEST_WORKSPACE"]
    runfiles = Path(os.environ["TEST_SRCDIR"])
    extension_path = runfiles / workspace / "python" / "orvyquant" / "orvyquant.so"
    spec = importlib.util.spec_from_file_location("orvyquant", extension_path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"could not load OrvyQuant extension at {extension_path}")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


orvyquant = load_orvyquant_extension()


class PriceBindingTest(unittest.TestCase):
    ## @brief Verifies exact scales and rejects invalid scale inputs.
    def test_price_scale_boundaries_and_validation(self):
        scale = orvyquant.PriceScale.from_decimal_places(2)

        self.assertEqual(scale.decimal_places, 2)
        self.assertEqual(orvyquant.PriceScale.from_decimal_places(0).decimal_places, 0)
        self.assertEqual(orvyquant.PriceScale.from_decimal_places(18).decimal_places, 18)
        for decimal_places in (-1, 19, 1 << 100):
            with self.subTest(decimal_places=decimal_places):
                with self.assertRaisesRegex(ValueError, "between 0 and 18"):
                    orvyquant.PriceScale.from_decimal_places(decimal_places)
        for decimal_places in (True, 2.0, "2"):
            with self.subTest(decimal_places=decimal_places):
                with self.assertRaises(TypeError):
                    orvyquant.PriceScale.from_decimal_places(decimal_places)

    ## @brief Checks exact decimal parsing, syntax, precision, and integer range.
    def test_decimal_parser_contract(self):
        scale = orvyquant.PriceScale.from_decimal_places(2)

        self.assertEqual(orvyquant.parse_decimal_price("102.05", scale).scaled_units, 10205)
        self.assertEqual(orvyquant.parse_decimal_price("1.2300", scale).scaled_units, 123)
        with self.assertRaisesRegex(ValueError, "invalid decimal price syntax"):
            orvyquant.parse_decimal_price(" 1.25", scale)
        with self.assertRaisesRegex(ValueError, "exceeds the requested scale"):
            orvyquant.parse_decimal_price("1.234", scale)
        integer_scale = orvyquant.PriceScale.from_decimal_places(0)

        with self.assertRaisesRegex(ValueError, "outside the signed 64-bit range"):
            orvyquant.parse_decimal_price("9223372036854775808", integer_scale)

    ## @brief Preserves exact integer prices and rejects direct int64 overflow.
    def test_price_factory_and_repr(self):
        price = orvyquant.Price.from_scaled_units(-7)

        self.assertEqual(repr(price), "Price(scaled_units=-7)")
        with self.assertRaises(OverflowError):
            orvyquant.Price.from_scaled_units(1 << 63)


class ReplayInputBindingTest(unittest.TestCase):
    ## @brief Preserves signed Unix nanoseconds and rejects invalid timestamp inputs.
    def test_timestamp_integer_contract(self):
        timestamp = orvyquant.MarketTimestamp.from_unix_nanoseconds(1_700_000_000_000_000_123)

        self.assertEqual(timestamp.unix_nanoseconds, 1_700_000_000_000_000_123)
        for value in (True, 1.0, "1"):
            with self.subTest(value=value):
                with self.assertRaises(TypeError):
                    orvyquant.MarketTimestamp.from_unix_nanoseconds(value)

        with self.assertRaises(OverflowError):
            orvyquant.MarketTimestamp.from_unix_nanoseconds(1 << 63)

    ## @brief Preserves uint64 quantities and rejects invalid unit values.
    def test_quantity_integer_contract(self):
        quantity = orvyquant.Quantity.from_scaled_units((1 << 64) - 1)

        self.assertEqual(quantity.scaled_units, (1 << 64) - 1)
        for value in (-1, True, 1 << 64):
            with self.subTest(value=value):
                with self.assertRaises((OverflowError, TypeError, ValueError)):
                    orvyquant.Quantity.from_scaled_units(value)

    ## @brief Checks the interval's inclusive start and exclusive end semantics.
    def test_bar_interval_has_inclusive_start_and_exclusive_end(self):
        start = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        end = orvyquant.MarketTimestamp.from_unix_nanoseconds(20)
        interval = orvyquant.BarInterval.from_bounds(start, end)

        self.assertTrue(interval.contains(start))
        self.assertTrue(interval.contains(orvyquant.MarketTimestamp.from_unix_nanoseconds(19)))
        self.assertFalse(interval.contains(end))
        self.assertFalse(
            interval.is_complete_at(orvyquant.MarketTimestamp.from_unix_nanoseconds(19))
        )
        self.assertTrue(interval.is_complete_at(end))
        with self.assertRaises(ValueError):
            orvyquant.BarInterval.from_bounds(end, start)

    ## @brief Checks completed-bar availability and replay look-ahead boundaries.
    def test_bar_event_and_replay_availability(self):
        start = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        end = orvyquant.MarketTimestamp.from_unix_nanoseconds(20)
        interval = orvyquant.BarInterval.from_bounds(start, end)
        bar = orvyquant.OhlcBar(
            orvyquant.Price.from_scaled_units(12),
            orvyquant.Price.from_scaled_units(14),
            orvyquant.Price.from_scaled_units(11),
            orvyquant.Price.from_scaled_units(13),
            orvyquant.Quantity.from_scaled_units(25),
        )

        self.assertTrue(bar.has_consistent_prices())
        event = orvyquant.BarEvent.from_observation(7, interval, end, bar)
        self.assertEqual(event.instrument_id, 7)
        self.assertEqual(event.interval.end.unix_nanoseconds, 20)
        self.assertEqual(event.bar.close.scaled_units, 13)
        replay = orvyquant.ReplayEvent.from_bar_event(event, end)
        self.assertEqual(replay.payload_kind, "bar")
        self.assertEqual(replay.available_at.unix_nanoseconds, 20)
        with self.assertRaises(ValueError):
            orvyquant.BarEvent.from_observation(
                7,
                interval,
                orvyquant.MarketTimestamp.from_unix_nanoseconds(19),
                bar,
            )
        with self.assertRaises(ValueError):
            orvyquant.ReplayEvent.from_bar_event(
                event, orvyquant.MarketTimestamp.from_unix_nanoseconds(19)
            )

    ## @brief Validates market IDs, event access, and source-time availability.
    def test_market_replay_and_bar_open_inputs(self):
        timestamp = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        event = orvyquant.MarketEvent(timestamp, orvyquant.Price.from_scaled_units(123), 9)
        replay = orvyquant.ReplayEvent.from_market_event(event, timestamp)

        self.assertEqual(replay.payload_kind, "market")
        self.assertEqual(replay.market_event().instrument_id, 9)
        self.assertEqual(replay.market_event().price.scaled_units, 123)
        with self.assertRaises(ValueError):
            replay.bar_event()
        with self.assertRaises(ValueError):
            orvyquant.ReplayEvent.from_market_event(
                event, orvyquant.MarketTimestamp.from_unix_nanoseconds(9)
            )
        price = orvyquant.Price.from_scaled_units(123)
        market_event = orvyquant.MarketEvent(timestamp, price, (1 << 32) - 1)
        open_event = orvyquant.BarOpenEvent(timestamp, price, 9)

        self.assertEqual(market_event.instrument_id, (1 << 32) - 1)
        self.assertEqual(open_event.instrument_id, 9)
        self.assertEqual(open_event.starts_at.unix_nanoseconds, 10)
        for instrument_id in (-1, 1 << 32):
            with self.subTest(instrument_id=instrument_id):
                with self.assertRaises(ValueError):
                    orvyquant.MarketEvent(timestamp, price, instrument_id)


if __name__ == "__main__":
    unittest.main()
