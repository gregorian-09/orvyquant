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
    def test_scale_and_exact_decimal_price(self):
        scale = orvyquant.PriceScale.from_decimal_places(2)

        self.assertEqual(scale.decimal_places, 2)
        self.assertEqual(orvyquant.parse_decimal_price("102.05", scale).scaled_units, 10205)
        self.assertEqual(orvyquant.parse_decimal_price("1.2300", scale).scaled_units, 123)

    def test_price_repr_identifies_scaled_units(self):
        scale = orvyquant.PriceScale.from_decimal_places(0)

        self.assertEqual(repr(orvyquant.parse_decimal_price("-7", scale)), "Price(scaled_units=-7)")

    def test_scale_rejects_invalid_values(self):
        for decimal_places in (-1, 19):
            with self.subTest(decimal_places=decimal_places):
                with self.assertRaisesRegex(ValueError, "between 0 and 18"):
                    orvyquant.PriceScale.from_decimal_places(decimal_places)

    def test_scale_accepts_supported_boundaries(self):
        self.assertEqual(orvyquant.PriceScale.from_decimal_places(0).decimal_places, 0)
        self.assertEqual(orvyquant.PriceScale.from_decimal_places(18).decimal_places, 18)

    def test_scale_rejects_non_integer_values(self):
        for decimal_places in (True, 2.0, "2"):
            with self.subTest(decimal_places=decimal_places):
                with self.assertRaises(TypeError):
                    orvyquant.PriceScale.from_decimal_places(decimal_places)

    def test_decimal_parser_reports_invalid_syntax(self):
        scale = orvyquant.PriceScale.from_decimal_places(2)

        with self.assertRaisesRegex(ValueError, "invalid decimal price syntax"):
            orvyquant.parse_decimal_price(" 1.25", scale)

    def test_decimal_parser_rejects_nonzero_excess_precision(self):
        scale = orvyquant.PriceScale.from_decimal_places(2)

        with self.assertRaisesRegex(ValueError, "exceeds the requested scale"):
            orvyquant.parse_decimal_price("1.234", scale)

    def test_decimal_parser_checks_signed_range(self):
        scale = orvyquant.PriceScale.from_decimal_places(0)

        with self.assertRaisesRegex(ValueError, "outside the signed 64-bit range"):
            orvyquant.parse_decimal_price("9223372036854775808", scale)


if __name__ == "__main__":
    unittest.main()
