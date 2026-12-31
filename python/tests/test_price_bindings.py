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


class StrategyBindingTest(unittest.TestCase):
    ## @brief Runs a Python strategy through the C++ next-bar-open execution path.
    def test_strategy_hooks_submission_and_fill(self):
        first_open = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        second_open = orvyquant.MarketTimestamp.from_unix_nanoseconds(20)
        events = [
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(first_open, orvyquant.Price.from_scaled_units(100), 7),
                first_open,
            ),
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(second_open, orvyquant.Price.from_scaled_units(102), 7),
                second_open,
            ),
        ]

        class Strategy:
            def __init__(self):
                self.phases = []
                self.submission = None
                self.fill = None
                self.report_order = None
                self.retained_context = None
                self.retained_start_context = None
                self.metadata = None
                self.report_timing = None

            def on_start(self, context):
                self.phases.append(context.phase)
                self.retained_start_context = context

            def on_event(self, event, context):
                if (
                    event.payload_kind == "bar_open"
                    and event.bar_open_event().starts_at.unix_nanoseconds == 10
                ):
                    self.retained_context = context
                    self.metadata = context.metadata
                    request = orvyquant.OrderRequest.market(
                        7,
                        orvyquant.OrderSide.BUY,
                        orvyquant.Quantity.from_scaled_units(3),
                    )
                    self.submission = context.submit(
                        orvyquant.OrderSubmissionId(sequence=1, submitter=4), request
                    )
                if event.payload_kind == "fill":
                    self.fill = event.fill()
                    self.report_timing = context.report_delivery_timing
                    self.report_order = context.order(self.fill.order_id)

            def on_finish(self, context):
                self.phases.append(context.phase)

        strategy = Strategy()
        outcome = orvyquant.run_next_bar_open(events, strategy)

        self.assertTrue(outcome.succeeded)
        self.assertEqual(strategy.phases, ["starting", "finishing"])
        self.assertIsNotNone(strategy.submission)
        self.assertTrue(strategy.submission.accepted)
        self.assertEqual(strategy.submission.order_id, 1)
        self.assertEqual(strategy.submission.error_kind, "")
        self.assertEqual(strategy.metadata["processing_sequence"], 0)
        self.assertIsNotNone(strategy.fill)
        self.assertEqual(strategy.fill.executed_at.unix_nanoseconds, 20)
        self.assertEqual(strategy.fill.price.scaled_units, 102)
        self.assertEqual(strategy.fill.quantity.scaled_units, 3)
        self.assertIsNotNone(strategy.report_order)
        self.assertEqual(strategy.report_order.status, orvyquant.OrderStatus.FILLED)
        self.assertEqual(strategy.report_order.filled_quantity.scaled_units, 3)
        self.assertIsNotNone(strategy.report_timing)
        with self.assertRaisesRegex(RuntimeError, "no longer active"):
            _ = strategy.retained_context.now
        with self.assertRaisesRegex(RuntimeError, "no longer active"):
            _ = strategy.retained_start_context.phase

    ## @brief Filters strategy callbacks while replay itself still completes.
    def test_strategy_subscriptions_filter_callback_delivery(self):
        timestamp = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        events = [
            orvyquant.ReplayEvent.from_market_event(
                orvyquant.MarketEvent(timestamp, orvyquant.Price.from_scaled_units(100), 7),
                timestamp,
            ),
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(timestamp, orvyquant.Price.from_scaled_units(101), 7),
                timestamp,
            ),
        ]

        class Strategy:
            def __init__(self):
                self.kinds = []

            def subscriptions(self):
                return orvyquant.StrategySubscriptions.only(
                    [
                        orvyquant.StrategyEventSubscription(
                            orvyquant.StrategyEventKind.BAR_OPEN_EVENT, 7
                        )
                    ]
                )

            def on_event(self, event, context):
                self.kinds.append(event.payload_kind)

        strategy = Strategy()
        outcome = orvyquant.run_next_bar_open(events, strategy)

        self.assertTrue(outcome.succeeded)
        self.assertEqual(strategy.kinds, ["bar_open"])

    ## @brief Keeps Python-provided depth arrays alive while replay copies frames.
    def test_owned_replay_feed_preserves_depth_snapshot_and_updates(self):
        first_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        second_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(20)
        feed = orvyquant.ReplayFeed()
        bids = [
            orvyquant.DepthLevel(
                orvyquant.Price.from_scaled_units(100),
                orvyquant.Quantity.from_scaled_units(5),
            )
        ]
        asks = [
            orvyquant.DepthLevel(
                orvyquant.Price.from_scaled_units(101),
                orvyquant.Quantity.from_scaled_units(7),
            )
        ]
        feed.append_depth_snapshot(first_time, first_time, 7, 3, bids, asks)
        feed.append_depth_updates(
            second_time,
            second_time,
            7,
            3,
            [
                orvyquant.DepthUpdate(
                    orvyquant.BookSide.BID,
                    orvyquant.Price.from_scaled_units(100),
                    orvyquant.Quantity.from_scaled_units(0),
                )
            ],
        )
        for index in range(64):
            timestamp = orvyquant.MarketTimestamp.from_unix_nanoseconds(30 + index)
            feed.append(
                orvyquant.ReplayEvent.from_market_event(
                    orvyquant.MarketEvent(timestamp, orvyquant.Price.from_scaled_units(102), 7),
                    timestamp,
                )
            )

        class Strategy:
            def __init__(self):
                self.frames = []
                self.append_rejected = False
                self.nested_replay_error = None

            def on_event(self, event, context):
                if event.payload_kind == "depth":
                    self.frames.append(event.depth_frame())
                    try:
                        feed.append(event)
                    except ValueError:
                        self.append_rejected = True

                    class NestedStrategy:
                        def on_event(self, nested_event, nested_context):
                            raise AssertionError("a nested replay must not consume the feed")

                    nested = orvyquant.run_next_bar_open(feed, NestedStrategy())
                    self.nested_replay_error = nested.error_kind

        strategy = Strategy()
        outcome = orvyquant.run_next_bar_open(feed, strategy)

        self.assertTrue(outcome.succeeded)
        self.assertEqual(len(feed), 66)
        self.assertEqual(len(strategy.frames), 2)
        self.assertEqual(strategy.frames[0]["instrument_id"], 7)
        self.assertEqual(strategy.frames[0]["book_id"], 3)
        self.assertEqual(strategy.frames[0]["kind"], "snapshot")
        self.assertEqual(strategy.frames[0]["bids"], [(100, 5)])
        self.assertEqual(strategy.frames[0]["asks"], [(101, 7)])
        self.assertEqual(strategy.frames[1]["kind"], "updates")
        self.assertEqual(strategy.frames[1]["updates"], [("bid", 100, 0)])
        self.assertTrue(strategy.append_rejected)
        self.assertEqual(strategy.nested_replay_error, "feed_in_use")

    ## @brief Executes a market order against a fresh standing ask quote.
    def test_quote_touch_policy_executes_at_ask(self):
        first_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        second_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(20)

        def quote(timestamp, ask_price):
            top = orvyquant.TopOfBook(
                orvyquant.QuoteSide(
                    orvyquant.Price.from_scaled_units(ask_price - 1),
                    orvyquant.Quantity.from_scaled_units(5),
                ),
                orvyquant.QuoteSide(
                    orvyquant.Price.from_scaled_units(ask_price),
                    orvyquant.Quantity.from_scaled_units(4),
                ),
            )
            source = orvyquant.QuoteEvent(top, timestamp, 7)
            return orvyquant.ReplayEvent.from_quote_event(source, timestamp)

        events = [quote(first_time, 101), quote(second_time, 102)]

        class Strategy:
            def __init__(self):
                self.submission = None
                self.fill = None

            def on_event(self, event, context):
                if event.payload_kind == "quote":
                    observed = event.quote_event()
                    if observed.timestamp.unix_nanoseconds == 10:
                        request = orvyquant.OrderRequest.market(
                            7,
                            orvyquant.OrderSide.BUY,
                            orvyquant.Quantity.from_scaled_units(3),
                        )
                        self.submission = context.submit(
                            orvyquant.OrderSubmissionId(1, 4), request
                        )
                elif event.payload_kind == "fill":
                    self.fill = event.fill()

        strategy = Strategy()
        outcome = orvyquant.run_next_quote_at_touch(
            events,
            strategy,
            orvyquant.UnknownQuoteSizeRule.WAIT_FOR_KNOWN_SIZE,
            orvyquant.QuoteQualityAction.SKIP_FOR_EXECUTION,
        )

        self.assertTrue(outcome.succeeded)
        self.assertTrue(strategy.submission.accepted)
        self.assertIsNotNone(strategy.fill)
        self.assertEqual(strategy.fill.price.scaled_units, 102)
        self.assertEqual(strategy.fill.quantity.scaled_units, 3)
        self.assertEqual(strategy.fill.executed_at.unix_nanoseconds, 20)

    ## @brief Executes a market order from a reported trade-print opportunity.
    def test_trade_print_policy_executes_at_print_price(self):
        first_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        print_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(20)
        events = [
            orvyquant.ReplayEvent.from_market_event(
                orvyquant.MarketEvent(first_time, orvyquant.Price.from_scaled_units(99), 7),
                first_time,
            ),
            orvyquant.ReplayEvent.from_trade_print_event(
                orvyquant.TradePrintEvent(
                    orvyquant.Trade(
                        orvyquant.Price.from_scaled_units(100),
                        orvyquant.Quantity.from_scaled_units(3),
                    ),
                    print_time,
                    7,
                ),
                print_time,
            ),
        ]

        class Strategy:
            def __init__(self):
                self.submission = None
                self.fill = None

            def on_event(self, event, context):
                if event.payload_kind == "market":
                    request = orvyquant.OrderRequest.market(
                        7,
                        orvyquant.OrderSide.BUY,
                        orvyquant.Quantity.from_scaled_units(3),
                    )
                    self.submission = context.submit(
                        orvyquant.OrderSubmissionId(1, 4), request
                    )
                elif event.payload_kind == "fill":
                    self.fill = event.fill()

        strategy = Strategy()
        outcome = orvyquant.run_next_trade_print(
            events,
            strategy,
            orvyquant.TradePrintLimitRule.TOUCH_OR_BETTER,
            orvyquant.UnknownTradeSizeRule.WAIT_FOR_KNOWN_SIZE,
        )

        self.assertTrue(outcome.succeeded)
        self.assertTrue(strategy.submission.accepted)
        self.assertIsNotNone(strategy.fill)
        self.assertEqual(strategy.fill.price.scaled_units, 100)
        self.assertEqual(strategy.fill.quantity.scaled_units, 3)
        self.assertEqual(strategy.fill.executed_at.unix_nanoseconds, 20)

    ## @brief Applies explicit midpoint tick rounding and shared-size rules.
    def test_quote_midpoint_policy_uses_configured_tick_and_size_rules(self):
        first_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        second_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(20)

        def quote(timestamp):
            top = orvyquant.TopOfBook(
                orvyquant.QuoteSide(
                    orvyquant.Price.from_scaled_units(10000),
                    orvyquant.Quantity.from_scaled_units(5),
                ),
                orvyquant.QuoteSide(
                    orvyquant.Price.from_scaled_units(10001),
                    orvyquant.Quantity.from_scaled_units(5),
                ),
            )
            return orvyquant.ReplayEvent.from_quote_event(
                orvyquant.QuoteEvent(top, timestamp, 7), timestamp
            )

        events = [quote(first_time), quote(second_time)]

        class Strategy:
            def __init__(self):
                self.submission = None
                self.fill = None

            def on_event(self, event, context):
                if event.payload_kind == "quote":
                    observed = event.quote_event()
                    if observed.timestamp.unix_nanoseconds == 10:
                        request = orvyquant.OrderRequest.market(
                            7,
                            orvyquant.OrderSide.BUY,
                            orvyquant.Quantity.from_scaled_units(3),
                        )
                        self.submission = context.submit(
                            orvyquant.OrderSubmissionId(1, 4), request
                        )
                elif event.payload_kind == "fill":
                    self.fill = event.fill()

        rules = orvyquant.MidpointSizeRules(
            orvyquant.BothMidpointSizes.AVERAGE_DOWN,
            orvyquant.OneMidpointSize.USE_KNOWN,
            orvyquant.NoMidpointSizes.WAIT,
        )
        strategy = Strategy()
        outcome = orvyquant.run_next_quote_midpoint(
            events,
            strategy,
            [
                orvyquant.InstrumentTickSize(
                    7,
                    orvyquant.TickSize.from_increment(
                        orvyquant.Price.from_scaled_units(1)
                    ),
                )
            ],
            orvyquant.MidpointPriceRounding.HALF_UP,
            rules,
            orvyquant.QuoteQualityAction.SKIP_FOR_EXECUTION,
        )

        self.assertTrue(outcome.succeeded)
        self.assertTrue(strategy.submission.accepted)
        self.assertIsNotNone(strategy.fill)
        self.assertEqual(strategy.fill.price.scaled_units, 10001)
        self.assertEqual(strategy.fill.quantity.scaled_units, 3)

    ## @brief Rejects missing declared feed capabilities before strategy hooks.
    def test_required_input_capabilities_fail_before_start(self):
        timestamp = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        events = [
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(timestamp, orvyquant.Price.from_scaled_units(101), 7),
                timestamp,
            )
        ]

        class Strategy:
            started = False

            def required_input_capabilities(self):
                required = orvyquant.InstrumentReplayCapabilities(
                    7, [orvyquant.ReplayDataCapability.COMPLETED_BARS]
                )
                return orvyquant.StrategyInputRequirements.for_instruments([required])

            def on_start(self, context):
                self.started = True

            def on_event(self, event, context):
                raise AssertionError("events must not be delivered")

        strategy = Strategy()
        outcome = orvyquant.run_next_bar_open(events, strategy)

        self.assertFalse(outcome.succeeded)
        self.assertEqual(outcome.error_kind, "strategy_input_requirement")
        self.assertFalse(strategy.started)

    ## @brief Keeps Python callback exceptions intact across the C++ replay call.
    def test_strategy_callback_exception_propagates(self):
        timestamp = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        events = [
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(timestamp, orvyquant.Price.from_scaled_units(101), 7),
                timestamp,
            )
        ]

        class Strategy:
            def on_event(self, event, context):
                raise ValueError("strategy failure")

        with self.assertRaisesRegex(ValueError, "strategy failure"):
            orvyquant.run_next_bar_open(events, Strategy())

    ## @brief Routes replacement and cancellation through the order lifecycle contract.
    def test_strategy_replace_then_cancel(self):
        timestamps = [
            orvyquant.MarketTimestamp.from_unix_nanoseconds(value)
            for value in (10, 20, 30, 40)
        ]
        events = [
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(timestamp, orvyquant.Price.from_scaled_units(100), 7),
                timestamp,
            )
            for timestamp in timestamps
        ]

        class Strategy:
            def __init__(self):
                self.initial_submission = None
                self.replacement = None
                self.cancellation = None
                self.order_states = []

            def on_event(self, event, context):
                if event.payload_kind != "bar_open":
                    return
                timestamp = event.bar_open_event().starts_at.unix_nanoseconds
                if timestamp == 10:
                    request = orvyquant.OrderRequest.limit(
                        7,
                        orvyquant.OrderSide.BUY,
                        orvyquant.Quantity.from_scaled_units(4),
                        orvyquant.Price.from_scaled_units(99),
                    )
                    self.initial_submission = context.submit(
                        orvyquant.OrderSubmissionId(1, 4), request
                    )
                if timestamp == 20:
                    request = orvyquant.OrderRequest.limit(
                        7,
                        orvyquant.OrderSide.BUY,
                        orvyquant.Quantity.from_scaled_units(5),
                        orvyquant.Price.from_scaled_units(98),
                    )
                    self.replacement = context.replace(
                        orvyquant.OrderCancelRequestId(1, 4),
                        orvyquant.OrderSubmissionId(2, 4),
                        self.initial_submission.order_id,
                        request,
                    )
                if timestamp == 30:
                    self.cancellation = context.cancel(
                        orvyquant.OrderCancelRequestId(2, 4),
                        self.replacement.replacement_order_id,
                    )
                if timestamp == 40:
                    self.order_states = [
                        context.order(self.initial_submission.order_id).status,
                        context.order(self.replacement.replacement_order_id).status,
                    ]

        strategy = Strategy()
        outcome = orvyquant.run_next_bar_open(events, strategy)

        self.assertTrue(outcome.succeeded)
        self.assertTrue(strategy.initial_submission.accepted)
        self.assertTrue(strategy.replacement.succeeded)
        self.assertEqual(strategy.replacement.replaced_order_id, 1)
        self.assertEqual(strategy.replacement.replacement_order_id, 2)
        self.assertEqual(strategy.replacement.cancellation_result, "canceled")
        self.assertTrue(strategy.cancellation.succeeded)
        self.assertEqual(strategy.cancellation.result_kind, "canceled")
        self.assertEqual(
            strategy.order_states,
            [orvyquant.OrderStatus.CANCELED, orvyquant.OrderStatus.CANCELED],
        )


if __name__ == "__main__":
    unittest.main()
