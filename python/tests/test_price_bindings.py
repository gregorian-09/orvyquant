import importlib.util
import json
import os
import sys
import unittest
from pathlib import Path

workspace = os.environ["TEST_WORKSPACE"]
runfiles = Path(os.environ["TEST_SRCDIR"])


def load_policy_contracts():
    """Load optional Protocol annotations from Bazel runfiles."""
    contracts_path = runfiles / workspace / "python" / "orvyquant" / "orvyquant_policy_contracts.py"
    spec = importlib.util.spec_from_file_location("orvyquant_policy_contracts", contracts_path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"could not load policy contracts at {contracts_path}")
    contracts = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = contracts
    spec.loader.exec_module(contracts)
    return contracts


policy_contracts = load_policy_contracts()
ExecutionPolicy = policy_contracts.ExecutionPolicy
FillAppliedObserver = policy_contracts.FillAppliedObserver
OrderArrivalExecutionPolicy = policy_contracts.OrderArrivalExecutionPolicy
StopTriggerPolicy = policy_contracts.StopTriggerPolicy
DepthReplenishmentPolicy = policy_contracts.DepthReplenishmentPolicy
MidpointTickLookup = policy_contracts.MidpointTickLookup
MidpointSizeModel = policy_contracts.MidpointSizeModel
ReplayFeedOrderingPolicy = policy_contracts.ReplayFeedOrderingPolicy
RunMetric = policy_contracts.RunMetric
InstrumentLifecycleModel = policy_contracts.InstrumentLifecycleModel
TransactionalCostBasisModel = policy_contracts.TransactionalCostBasisModel
TradeRealizationModel = policy_contracts.TradeRealizationModel
TradeGroupingModel = policy_contracts.TradeGroupingModel
TradeCostAllocationModel = policy_contracts.TradeCostAllocationModel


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
    ## @brief Preserves stop, trailing, and time-in-force details in Python orders.
    def test_order_request_exposes_all_types_and_validity(self):
        expiry = orvyquant.MarketTimestamp.from_unix_nanoseconds(50)
        quantity = orvyquant.Quantity.from_scaled_units(5)
        stop = orvyquant.OrderRequest.stop_market(
            7,
            orvyquant.OrderSide.SELL,
            quantity,
            orvyquant.Price.from_scaled_units(95),
            orvyquant.StopTriggerSource.TRADE_PRICE,
            orvyquant.OrderValidity.good_till_date(expiry),
        )
        self.assertEqual(stop.type, orvyquant.OrderType.STOP_MARKET)
        self.assertEqual(stop.stop_price.scaled_units, 95)
        self.assertEqual(stop.stop_trigger_source, orvyquant.StopTriggerSource.TRADE_PRICE)
        self.assertEqual(stop.time_in_force, orvyquant.TimeInForce.GOOD_TILL_DATE)
        self.assertEqual(stop.expires_at.unix_nanoseconds, 50)

        offset = orvyquant.TrailingStopOffset.percentage(1, 20)
        trailing = orvyquant.OrderRequest.trailing_stop_limit(
            7,
            orvyquant.OrderSide.SELL,
            quantity,
            orvyquant.Price.from_scaled_units(94),
            orvyquant.StopTriggerSource.COMPLETED_BAR_RANGE,
            offset,
            orvyquant.OrderValidity.day(),
        )
        self.assertTrue(trailing.is_trailing)
        self.assertEqual(trailing.trailing_offset.kind, orvyquant.TrailingOffsetKind.PERCENTAGE)
        self.assertEqual(trailing.trailing_offset.numerator, 1)
        self.assertEqual(trailing.trailing_offset.denominator, 20)
        self.assertEqual(trailing.time_in_force, orvyquant.TimeInForce.DAY)
        self.assertTrue(trailing.with_reduce_only().reduce_only)

    ## @brief Routes OCO group declarations and member admissions through C++.
    def test_strategy_creates_oco_group_and_members(self):
        timestamp = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        events = [
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(timestamp, orvyquant.Price.from_scaled_units(100), 7),
                timestamp,
            )
        ]

        class Strategy:
            def __init__(self):
                self.group = None
                self.members = []

            def on_event(self, event, context):
                if event.payload_kind != "bar_open":
                    return
                self.group = context.create_oco_group(
                    orvyquant.OcoGroupDefinition(
                        9,
                        7,
                        orvyquant.OrderSide.BUY,
                        orvyquant.Quantity.from_scaled_units(4),
                    )
                )
                for sequence in (1, 2):
                    request = orvyquant.OrderRequest.limit(
                        7,
                        orvyquant.OrderSide.BUY,
                        orvyquant.Quantity.from_scaled_units(2),
                        orvyquant.Price.from_scaled_units(99 + sequence),
                    )
                    self.members.append(
                        context.submit_oco_member(
                            9, orvyquant.OrderSubmissionId(sequence, 4), request
                        )
                    )

        strategy = Strategy()
        outcome = orvyquant.run_next_bar_open(events, strategy)

        self.assertTrue(outcome.succeeded)
        self.assertTrue(strategy.group.succeeded)
        self.assertEqual(strategy.group.error_kind, "")
        self.assertEqual(len(strategy.members), 2)
        self.assertTrue(all(member.accepted for member in strategy.members))

    ## @brief Admits a target-generated child while preserving target provenance.
    def test_strategy_submits_target_candidate(self):
        first_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        second_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(20)
        events = [
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(first_time, orvyquant.Price.from_scaled_units(100), 7),
                first_time,
            ),
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(second_time, orvyquant.Price.from_scaled_units(101), 7),
                second_time,
            ),
        ]

        class Strategy:
            def __init__(self):
                self.target_admission = None
                self.key = orvyquant.PositionTargetKey(
                    4, orvyquant.TargetOwnerKind.ACCOUNT, 12, 3
                )
                self.profile = orvyquant.ExecutionProfileId(6)

            def on_event(self, event, context):
                if (
                    event.payload_kind != "bar_open"
                    or event.bar_open_event().starts_at.unix_nanoseconds != 10
                ):
                    return
                request = orvyquant.OrderRequest.market(
                    7,
                    orvyquant.OrderSide.BUY,
                    orvyquant.Quantity.from_scaled_units(2),
                )
                candidate = orvyquant.TargetOrderCandidate.make(
                    request, self.profile, self.key, orvyquant.IntentRevision(1)
                )
                self.target_admission = context.submit_target_candidate(
                    candidate,
                    self.profile,
                    orvyquant.OrderSubmissionId(1, 4),
                )

        strategy = Strategy()
        outcome = orvyquant.run_next_bar_open(events, strategy)

        self.assertTrue(outcome.succeeded)
        self.assertIsNotNone(strategy.target_admission)
        self.assertTrue(strategy.target_admission.accepted)
        self.assertTrue(strategy.target_admission.child_linked)
        self.assertEqual(
            strategy.target_admission.child_link_order_id,
            strategy.target_admission.order_id,
        )

    ## @brief Rejects zero and negative persistent target identity components.
    def test_target_identity_rejects_invalid_python_integers(self):
        for producer_id, owner_id, target_id in (
            (0, 1, 1),
            (1, 0, 1),
            (1, 1, 0),
            (-1, 1, 1),
        ):
            with self.subTest(producer_id=producer_id, owner_id=owner_id, target_id=target_id):
                with self.assertRaises(ValueError):
                    orvyquant.PositionTargetKey(
                        producer_id,
                        orvyquant.TargetOwnerKind.ACCOUNT,
                        owner_id,
                        target_id,
                    )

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

    ## @brief Keeps grouped Python order commands on the native batch admission path.
    def test_strategy_submits_grouped_direct_order_intents(self):
        timestamp = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        events = [
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(timestamp, orvyquant.Price.from_scaled_units(100), 7),
                timestamp,
            )
        ]

        class Strategy:
            def __init__(self):
                self.batch = None
                self.conflicted_batch = None

            def on_event(self, event, context):
                if event.payload_kind != "bar_open":
                    return
                timing = orvyquant.IntentTimes.make(context.now, context.now)
                intents = [
                    orvyquant.DirectOrderIntent(
                        orvyquant.OrderSubmissionId(1, 4),
                        timing,
                        orvyquant.OrderRequest.market(
                            7,
                            orvyquant.OrderSide.BUY,
                            orvyquant.Quantity.from_scaled_units(2),
                        ),
                    ),
                    orvyquant.DirectOrderIntent(
                        orvyquant.OrderSubmissionId(2, 4),
                        timing,
                        orvyquant.OrderRequest.market(
                            8,
                            orvyquant.OrderSide.SELL,
                            orvyquant.Quantity.from_scaled_units(3),
                        ),
                    ),
                ]
                self.batch = context.submit_intent_batch(intents)
                conflicted_intents = [
                    orvyquant.DirectOrderIntent(
                        orvyquant.OrderSubmissionId(3, 4), timing, intents[0].request
                    ),
                    orvyquant.DirectOrderIntent(
                        orvyquant.OrderSubmissionId(4, 4), timing, intents[1].request
                    ),
                ]
                self.conflicted_batch = context.submit_intent_batch(
                    conflicted_intents, conflicts=[orvyquant.IntentConflictPair(0, 1)]
                )

        strategy = Strategy()
        outcome = orvyquant.run_next_bar_open(events, strategy)

        self.assertTrue(outcome.succeeded)
        self.assertTrue(strategy.batch["succeeded"])
        self.assertEqual(len(strategy.batch["submissions"]), 2)
        self.assertTrue(
            all(entry["result"].accepted for entry in strategy.batch["submissions"])
        )
        self.assertTrue(strategy.conflicted_batch["succeeded"])
        self.assertEqual(strategy.conflicted_batch["submissions"], [])
        self.assertEqual(
            len(strategy.conflicted_batch["arbitration"]["diagnostics"]), 2
        )

    ## @brief Runs a Python arbitrator before native batch admission and validates its choice.
    def test_strategy_uses_custom_batch_arbitrator(self):
        timestamp = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        events = [
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(timestamp, orvyquant.Price.from_scaled_units(100), 7),
                timestamp,
            )
        ]

        class PickSecond:
            def resolve(self, candidates, conflicts):
                self.candidate_ids = [candidate.source_identity for candidate in candidates]
                self.conflicts = [(pair.first, pair.second) for pair in conflicts]
                return [1]

        class Strategy:
            def __init__(self):
                self.batch = None

            def on_event(self, event, context):
                if event.payload_kind != "bar_open":
                    return
                timing = orvyquant.IntentTimes.make(context.now, context.now)
                intents = [
                    orvyquant.DirectOrderIntent(
                        orvyquant.OrderSubmissionId(11, 4),
                        timing,
                        orvyquant.OrderRequest.market(
                            7,
                            orvyquant.OrderSide.BUY,
                            orvyquant.Quantity.from_scaled_units(2),
                        ),
                    ),
                    orvyquant.DirectOrderIntent(
                        orvyquant.OrderSubmissionId(12, 4),
                        timing,
                        orvyquant.OrderRequest.market(
                            8,
                            orvyquant.OrderSide.SELL,
                            orvyquant.Quantity.from_scaled_units(3),
                        ),
                    ),
                ]
                self.batch = context.submit_intent_batch(
                    intents,
                    conflicts=[orvyquant.IntentConflictPair(0, 1)],
                    arbitrator=PickSecond(),
                )

        strategy = Strategy()
        outcome = orvyquant.run_next_bar_open(events, strategy)

        self.assertTrue(outcome.succeeded)
        self.assertTrue(strategy.batch["succeeded"])
        self.assertEqual(len(strategy.batch["submissions"]), 1)
        self.assertEqual(strategy.batch["submissions"][0]["representative_index"], 1)
        self.assertTrue(strategy.batch["submissions"][0]["result"].accepted)

    ## @brief Converts a raised Python arbitration exception into a typed batch failure.
    def test_strategy_arbitrator_exception_rejects_batch_without_partial_admission(self):
        timestamp = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        events = [
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(timestamp, orvyquant.Price.from_scaled_units(100), 7),
                timestamp,
            )
        ]

        class BrokenArbitrator:
            def resolve(self, candidates, conflicts):
                raise RuntimeError("policy failure")

        class Strategy:
            def __init__(self):
                self.batch = None

            def on_event(self, event, context):
                if event.payload_kind != "bar_open":
                    return
                timing = orvyquant.IntentTimes.make(context.now, context.now)
                intent = orvyquant.DirectOrderIntent(
                    orvyquant.OrderSubmissionId(13, 4),
                    timing,
                    orvyquant.OrderRequest.market(
                        7,
                        orvyquant.OrderSide.BUY,
                        orvyquant.Quantity.from_scaled_units(2),
                    ),
                )
                self.batch = context.submit_intent_batch(
                    [intent], arbitrator=BrokenArbitrator()
                )

        strategy = Strategy()
        outcome = orvyquant.run_next_bar_open(events, strategy)

        self.assertTrue(outcome.succeeded)
        self.assertFalse(strategy.batch["succeeded"])
        self.assertEqual(strategy.batch["error_kind"], "intent_arbitration")
        self.assertEqual(strategy.batch["submissions"], [])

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

    ## @brief Merges feeds lazily by availability and records source positions on ties.
    def test_merged_replay_feed_orders_ties_and_preserves_provenance(self):
        def append_market(feed, available_at, instrument_id):
            timestamp = orvyquant.MarketTimestamp.from_unix_nanoseconds(available_at)
            market = orvyquant.MarketEvent(
                timestamp, orvyquant.Price.from_scaled_units(instrument_id), instrument_id
            )
            feed.append(orvyquant.ReplayEvent.from_market_event(market, timestamp))

        first = orvyquant.ReplayFeed()
        second = orvyquant.ReplayFeed()
        append_market(first, 10, 11)
        append_market(first, 30, 12)
        append_market(second, 20, 21)
        append_market(second, 30, 22)
        tie_calls = []

        def prefer_second(heads):
            tie_calls.append(tuple(heads))
            return 1

        merged = orvyquant.merge_replay_feeds([first, second], prefer_second)
        with self.assertRaisesRegex(ValueError, "cannot be changed"):
            first.append(
                orvyquant.ReplayEvent.from_market_event(
                    orvyquant.MarketEvent(
                        orvyquant.MarketTimestamp.from_unix_nanoseconds(40),
                        orvyquant.Price.from_scaled_units(13),
                        13,
                    ),
                    orvyquant.MarketTimestamp.from_unix_nanoseconds(40),
                )
            )

        class Strategy:
            def __init__(self):
                self.sources = []

            def on_event(self, event, context):
                self.sources.append(context.metadata["source"])

        strategy = Strategy()
        del first, second
        outcome = orvyquant.run_next_bar_open(merged, strategy)

        self.assertTrue(outcome.succeeded)
        self.assertEqual(strategy.sources, [(0, 0), (1, 0), (1, 1), (0, 1)])
        self.assertEqual(tie_calls, [((0, 1), (1, 1))])

    ## @brief Stops replay with a typed merge diagnostic for an invalid tie choice.
    def test_merged_replay_feed_rejects_untied_policy_choice(self):
        def one_event(instrument_id):
            timestamp = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
            market = orvyquant.MarketEvent(
                timestamp, orvyquant.Price.from_scaled_units(instrument_id), instrument_id
            )
            feed = orvyquant.ReplayFeed()
            feed.append(orvyquant.ReplayEvent.from_market_event(market, timestamp))
            return feed

        merged = orvyquant.merge_replay_feeds([one_event(1), one_event(2)], lambda heads: 99)

        class Strategy:
            def __init__(self):
                self.calls = 0

            def on_event(self, event, context):
                self.calls += 1

        strategy = Strategy()
        outcome = orvyquant.run_next_bar_open(merged, strategy)

        self.assertFalse(outcome.succeeded)
        self.assertEqual(outcome.error_kind, "feed_merge")
        self.assertEqual(strategy.calls, 0)

        self.assertIsInstance(lambda heads: heads[0][0], ReplayFeedOrderingPolicy)

    ## @brief Detects a source regression only after its preceding row is delivered.
    def test_merged_replay_feed_rejects_source_time_regression(self):
        def feed_with_times(instrument_id, available_times):
            feed = orvyquant.ReplayFeed()
            for available_at in available_times:
                timestamp = orvyquant.MarketTimestamp.from_unix_nanoseconds(available_at)
                market = orvyquant.MarketEvent(
                    timestamp, orvyquant.Price.from_scaled_units(instrument_id), instrument_id
                )
                feed.append(orvyquant.ReplayEvent.from_market_event(market, timestamp))
            return feed

        merged = orvyquant.merge_replay_feeds(
            [feed_with_times(1, [20, 10]), feed_with_times(2, [15])]
        )

        class Strategy:
            def __init__(self):
                self.sources = []

            def on_event(self, event, context):
                self.sources.append(context.metadata["source"])

        strategy = Strategy()
        outcome = orvyquant.run_next_bar_open(merged, strategy)

        self.assertFalse(outcome.succeeded)
        self.assertEqual(outcome.error_kind, "feed_merge")
        self.assertEqual(strategy.sources, [(1, 0), (0, 0)])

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

    ## @brief Lets Python supply the midpoint tick lookup and shared-size estimate.
    def test_quote_midpoint_policy_accepts_python_tick_and_size_models(self):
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
                    orvyquant.Quantity.from_scaled_units(3),
                ),
            )
            return orvyquant.ReplayEvent.from_quote_event(
                orvyquant.QuoteEvent(top, timestamp, 7), timestamp
            )

        class Strategy:
            def __init__(self):
                self.submission = None
                self.fill = None

            ## @brief Submits at the first quote and observes the later midpoint fill.
            def on_event(self, event, context):
                if event.payload_kind == "quote":
                    observed = event.quote_event()
                    if observed.timestamp.unix_nanoseconds == 10:
                        self.submission = context.submit(
                            orvyquant.OrderSubmissionId(1, 4),
                            orvyquant.OrderRequest.market(
                                7,
                                orvyquant.OrderSide.BUY,
                                orvyquant.Quantity.from_scaled_units(3),
                            ),
                        )
                elif event.payload_kind == "fill":
                    self.fill = event.fill()

        class TickLookup:
            ## @brief Returns the fixed tick selected for the requested instrument.
            def __init__(self):
                self.instruments = []

            def __call__(self, instrument_id):
                self.instruments.append(instrument_id)
                return orvyquant.TickSize.from_increment(
                    orvyquant.Price.from_scaled_units(1)
                )

        class SizeModel:
            ## @brief Caps shared midpoint liquidity at two scaled quantity units.
            def __init__(self):
                self.sizes = []

            def __call__(self, bid, ask):
                self.sizes.append((bid.scaled_units, ask.scaled_units))
                return orvyquant.Quantity.from_scaled_units(2)

        strategy = Strategy()
        tick_lookup = TickLookup()
        size_model = SizeModel()
        self.assertIsInstance(tick_lookup, MidpointTickLookup)
        self.assertIsInstance(size_model, MidpointSizeModel)
        rules = orvyquant.MidpointSizeRules(
            orvyquant.BothMidpointSizes.AVERAGE_DOWN,
            orvyquant.OneMidpointSize.USE_KNOWN,
            orvyquant.NoMidpointSizes.WAIT,
        )
        outcome = orvyquant.run_next_quote_midpoint(
            [quote(first_time), quote(second_time)],
            strategy,
            [],
            orvyquant.MidpointPriceRounding.HALF_UP,
            rules,
            orvyquant.QuoteQualityAction.SKIP_FOR_EXECUTION,
            tick_lookup=tick_lookup,
            size_model=size_model,
        )

        self.assertTrue(outcome.succeeded, outcome.error_kind)
        self.assertTrue(strategy.submission.accepted, strategy.submission.error_kind)
        self.assertEqual(tick_lookup.instruments, [7])
        self.assertEqual(size_model.sizes, [(5, 3)])
        self.assertEqual(strategy.fill.price.scaled_units, 10001)
        self.assertEqual(strategy.fill.quantity.scaled_units, 2)

    ## @brief Propagates a Python midpoint model exception instead of hiding it as no fill.
    def test_quote_midpoint_policy_propagates_python_model_exception(self):
        at = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        later = orvyquant.MarketTimestamp.from_unix_nanoseconds(20)

        def quote(timestamp):
            return orvyquant.ReplayEvent.from_quote_event(
                orvyquant.QuoteEvent(
                    orvyquant.TopOfBook(
                        orvyquant.QuoteSide(
                            orvyquant.Price.from_scaled_units(10000),
                            orvyquant.Quantity.from_scaled_units(1),
                        ),
                        orvyquant.QuoteSide(
                            orvyquant.Price.from_scaled_units(10001),
                            orvyquant.Quantity.from_scaled_units(1),
                        ),
                    ),
                    timestamp,
                    7,
                ),
                timestamp,
            )

        class Strategy:
            ## @brief Submits at the first quote so the next lookup runs the model.
            def on_event(self, event, context):
                if event.available_at.unix_nanoseconds == 10:
                    context.submit(
                        orvyquant.OrderSubmissionId(1, 4),
                        orvyquant.OrderRequest.market(
                            7,
                            orvyquant.OrderSide.BUY,
                            orvyquant.Quantity.from_scaled_units(1),
                        ),
                    )

        def failing_lookup(_instrument_id):
            raise RuntimeError("tick data unavailable")

        rules = orvyquant.MidpointSizeRules(
            orvyquant.BothMidpointSizes.AVERAGE_DOWN,
            orvyquant.OneMidpointSize.USE_KNOWN,
            orvyquant.NoMidpointSizes.WAIT,
        )
        with self.assertRaisesRegex(RuntimeError, "tick data unavailable"):
            orvyquant.run_next_quote_midpoint(
                [quote(at), quote(later)],
                Strategy(),
                [],
                orvyquant.MidpointPriceRounding.HALF_UP,
                rules,
                orvyquant.QuoteQualityAction.SKIP_FOR_EXECUTION,
                tick_lookup=failing_lookup,
            )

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


class AccountingBindingTest(unittest.TestCase):
    ## @brief Runs one fill through Python cash/fee callbacks and the native ledger.
    def test_accounted_replay_posts_cash_fee_and_position(self):
        first_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        fill_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(20)
        events = [
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(first_time, orvyquant.Price.from_scaled_units(10_200), 7),
                first_time,
            ),
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(fill_time, orvyquant.Price.from_scaled_units(10_200), 7),
                fill_time,
            ),
        ]

        class Strategy:
            ## @brief Submits one market order before the later opening event.
            def on_event(self, event, context):
                if (
                    event.payload_kind == "bar_open"
                    and event.bar_open_event().starts_at.unix_nanoseconds == 10
                ):
                    request = orvyquant.OrderRequest.market(
                        7,
                        orvyquant.OrderSide.BUY,
                        orvyquant.Quantity.from_scaled_units(3),
                    )
                    context.submit(orvyquant.OrderSubmissionId(1, 4), request)

        ledger = orvyquant.PortfolioLedger()
        opening_cash = orvyquant.Money.from_scaled_units(840, 1_000_000, 2)
        self.assertTrue(ledger.open_cash_balance(opening_cash))
        self.assertFalse(ledger.open_cash_balance(opening_cash))

        def cash_posting_model(fill, _before, _after):
            notional = -fill.price.scaled_units * fill.quantity.scaled_units
            amount = orvyquant.Money.from_scaled_units(840, notional, 2)
            return orvyquant.CashPosting.for_execution(
                amount, fill.execution_id, fill.executed_at
            )

        def fee_model(fill, _before, _after):
            fee = orvyquant.Money.from_scaled_units(840, 50, 2)
            return [
                orvyquant.FeePosting.for_order(
                    fee, fill.executed_at, fill.order_id, 1
                )
            ]

        outcome = orvyquant.run_next_bar_open_accounted(
            events, Strategy(), ledger, cash_posting_model, fee_model
        )

        self.assertTrue(outcome.succeeded)
        self.assertEqual(outcome.error_kind, "")
        balance = ledger.cash(840)
        self.assertIsNotNone(balance)
        self.assertEqual(balance.scaled_units, 969_350)
        positions = ledger.positions()
        self.assertEqual(len(positions), 1)
        self.assertEqual(positions[0].instrument_id, 7)
        self.assertEqual(positions[0].quantity.scaled_units, 3)
        trades = ledger.posted_trades()
        self.assertEqual(len(trades), 1)
        self.assertEqual(trades[0].fill.price.scaled_units, 10_200)
        self.assertEqual(trades[0].cash_posting.amount.scaled_units, -30_600)
        self.assertEqual(len(trades[0].fees), 1)
        self.assertEqual(trades[0].fees[0].amount.scaled_units, 50)

    ## @brief Commits custom lifecycle postings and model state only after ledger success.
    def test_custom_lifecycle_model_stages_state_and_posts_atomically(self):
        known_at = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        effective_at = orvyquant.MarketTimestamp.from_unix_nanoseconds(20)
        due_at = orvyquant.MarketTimestamp.from_unix_nanoseconds(30)
        envelope = orvyquant.LifecycleEventEnvelope(
            orvyquant.LifecycleEventKey("adapter", "firm", "dist-1", 1),
            7,
            orvyquant.LifecycleRevisionAction.ORIGINAL,
            [7],
            known_at,
            effective_at,
        )
        lifecycle_event = orvyquant.InstrumentLifecycleEvent.custom(
            envelope,
            orvyquant.CustomLifecycleEvent("firm.distribution", "amount=5.00"),
        )
        feed = orvyquant.ReplayFeed()
        handle = feed.append_lifecycle_event(lifecycle_event)
        self.assertEqual(feed.append_lifecycle_event(lifecycle_event), handle)
        self.assertEqual(len(feed), 2)

        ledger = orvyquant.PortfolioLedger()
        opening = orvyquant.Money.from_scaled_units(840, 1_000, 2)
        self.assertTrue(ledger.open_cash_balance(opening))
        self.assertTrue(
            ledger.register_custom_terms(
                7, 840, 2, 1, 0, "firm.instrument", "unit=share", known_at, known_at
            )
        )
        states_seen = []

        class LifecycleModel:
            initial_state = 0

            ## @brief Proposes a dividend receivable and an optional settled-cash adjustment.
            def prepare(self, event, terms, account, state):
                self.assert_custom_event(event, terms, account)
                states_seen.append(state)
                postings = orvyquant.LifecyclePostingPlan()
                postings.create_receivable(
                    event.envelope.key,
                    orvyquant.Money.from_scaled_units(840, 500, 2),
                    due_at,
                )
                postings.add_cash(orvyquant.Money.from_scaled_units(840, 25, 2))
                return orvyquant.InstrumentLifecycleProposal(postings), state + 1

            ## @brief Checks that replay supplies normalized terms and a read-only account copy.
            @staticmethod
            def assert_custom_event(event, terms, account):
                assert event.payload_kind == "custom"
                assert event.custom_payload.family_key == "firm.distribution"
                assert terms["family_key"] == "firm.instrument"
                assert account["cash"][0][0] == 840

        model = LifecycleModel()
        self.assertIsInstance(model, InstrumentLifecycleModel)

        class Strategy:
            ## @brief Accepts lifecycle replay callbacks without submitting orders.
            def on_event(self, _event, _context):
                return None

        outcome = orvyquant.run_with_policies_accounted(
            feed,
            Strategy(),
            lambda _event, _order, _accepted_at, _cutoff, _execution_id: None,
            ledger,
            lambda _fill, _before, _after: None,
            lambda _fill, _before, _after: [],
            lifecycle_model=model,
        )

        self.assertTrue(outcome.succeeded, outcome.error_kind)
        self.assertEqual(states_seen, [0])
        self.assertEqual(ledger.cash(840).scaled_units, 1_025)

    ## @brief Keeps proposed Python model state private when native lifecycle posting fails.
    def test_custom_lifecycle_model_does_not_commit_state_after_rejection(self):
        timestamp = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        envelope = orvyquant.LifecycleEventEnvelope(
            orvyquant.LifecycleEventKey("adapter", "firm", "bad-cash", 1),
            7,
            orvyquant.LifecycleRevisionAction.ORIGINAL,
            [7],
            timestamp,
            timestamp,
        )
        feed = orvyquant.ReplayFeed()
        feed.append_lifecycle_event(
            orvyquant.InstrumentLifecycleEvent.custom(
                envelope, orvyquant.CustomLifecycleEvent("firm.custom", "cash=missing")
            )
        )
        ledger = orvyquant.PortfolioLedger()
        self.assertTrue(ledger.register_custom_terms(7, 840, 2, 1, 0, "firm.instrument", "", timestamp, timestamp))
        states_seen = []

        class LifecycleModel:
            initial_state = 0

            ## @brief Stages a posting into an unopened currency balance.
            def prepare(self, _event, _terms, _account, state):
                states_seen.append(state)
                postings = orvyquant.LifecyclePostingPlan()
                postings.add_cash(orvyquant.Money.from_scaled_units(978, 1, 2))
                return orvyquant.InstrumentLifecycleProposal(postings), state + 1

        class Strategy:
            ## @brief Accepts lifecycle replay callbacks without submitting orders.
            def on_event(self, _event, _context):
                return None

        outcome = orvyquant.run_with_policies_accounted(
            feed,
            Strategy(),
            lambda _event, _order, _accepted_at, _cutoff, _execution_id: None,
            ledger,
            lambda _fill, _before, _after: None,
            lambda _fill, _before, _after: [],
            lifecycle_model=LifecycleModel(),
        )

        self.assertFalse(outcome.succeeded)
        self.assertEqual(outcome.error_kind, "instrument_lifecycle")
        self.assertEqual(states_seen, [0])
        self.assertIsNone(ledger.cash(978))

    ## @brief Publishes Python cost-basis state only with a successful ledger fill.
    def test_transactional_cost_basis_model_commits_with_ledger(self):
        timestamp = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        ledger = orvyquant.PortfolioLedger()
        self.assertTrue(ledger.open_cash_balance(
            orvyquant.Money.from_scaled_units(840, 100, 2)
        ))
        prepared_ids = []

        class BasisModel:
            initial_state = ()

            ## @brief Returns the next immutable model state for the proposed fill.
            def prepare(self, cost_input, state):
                prepared_ids.append(cost_input.fill.execution_id)
                return (*state, cost_input.fill.execution_id)

        model = orvyquant.TransactionalCostBasisModelAdapter(BasisModel())
        fill = orvyquant.Fill.from_execution(
            501,
            601,
            7,
            orvyquant.OrderSide.BUY,
            orvyquant.Price.from_scaled_units(10_000),
            orvyquant.Quantity.from_scaled_units(10),
            timestamp,
        )
        cost_input = orvyquant.CostBasisInput(
            fill, 840, orvyquant.PriceScale.from_decimal_places(2), 0
        )
        unaffordable = orvyquant.CashPosting.for_execution(
            orvyquant.Money.from_scaled_units(978, -1_000, 2), 501, timestamp
        )
        rejected = ledger.apply_trade_with_cost_basis(model, cost_input, unaffordable)
        self.assertFalse(rejected.succeeded)
        self.assertEqual(model.state, ())
        unchanged_cash = ledger.cash(840)
        self.assertIsNotNone(unchanged_cash)
        self.assertEqual(unchanged_cash.scaled_units, 100)

        affordable_fill = orvyquant.Fill.from_execution(
            501,
            601,
            7,
            orvyquant.OrderSide.BUY,
            orvyquant.Price.from_scaled_units(100),
            orvyquant.Quantity.from_scaled_units(1),
            timestamp,
        )
        affordable_input = orvyquant.CostBasisInput(
            affordable_fill, 840, orvyquant.PriceScale.from_decimal_places(2), 0
        )
        affordable_posting = orvyquant.CashPosting.for_execution(
            orvyquant.Money.from_scaled_units(840, -100, 2), 501, timestamp
        )
        committed = ledger.apply_trade_with_cost_basis(
            model, affordable_input, affordable_posting
        )
        self.assertTrue(committed.succeeded, committed.error_kind)
        self.assertEqual(model.state, (501,))
        self.assertEqual(prepared_ids, [501, 501])

        retried = ledger.apply_trade_with_cost_basis(
            model, affordable_input, affordable_posting
        )
        self.assertTrue(retried.succeeded, retried.error_kind)
        self.assertEqual(prepared_ids, [501, 501])
        self.assertEqual(model.state, (501,))

    ## @brief Runs user-defined fill, admission, risk, capital, timing, and report policies.
    def test_custom_policy_bundle_runs_through_native_accounting(self):
        first_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        fill_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(20)
        events = [
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(first_time, orvyquant.Price.from_scaled_units(100), 7),
                first_time,
            ),
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(fill_time, orvyquant.Price.from_scaled_units(100), 7),
                fill_time,
            ),
        ]

        class Strategy:
            def __init__(self):
                self.receipt = None
                self.retained_event = None

            ## @brief Places one order before the custom execution policy's later event.
            def on_event(self, event, context):
                if event.available_at.unix_nanoseconds == 10:
                    self.retained_event = event
                if event.available_at.unix_nanoseconds == 10:
                    request = orvyquant.OrderRequest.market(
                        7,
                        orvyquant.OrderSide.BUY,
                        orvyquant.Quantity.from_scaled_units(3),
                    )
                    self.receipt = context.submit(orvyquant.OrderSubmissionId(1, 4), request)

        class FillPolicy:
            def __init__(self):
                self.applied = []
                self.proposals = 0
                self.retained = None

            ## @brief Proposes a fill only from the later event delivered by replay.
            def __call__(self, event, order, accepted_at, cutoff, execution_id):
                self.proposals += 1
                self.retained = (event, order, accepted_at, cutoff)
                if event.available_at.unix_nanoseconds != 20:
                    return None
                return orvyquant.Fill.from_execution(
                    execution_id,
                    order.id,
                    order.request.instrument_id,
                    order.request.side,
                    event.bar_open_event().price,
                    order.open_quantity,
                    event.available_at,
                )

            ## @brief Records the post-commit notification from the native engine.
            def on_fill_applied(self, fill):
                self.applied.append(fill)

        class Validator:
            ## @brief Accepts the unchanged request with point-in-time instrument terms.
            def validate(self, request, terms, _at):
                self.instrument_id = terms.instrument_id if terms is not None else None
                self.retained_terms = terms
                return request

        class RiskGate:
            ## @brief Reads cash and caps admitted size through a typed risk decision.
            def evaluate(self, _candidate, snapshot):
                self.retained_snapshot = snapshot
                self.cash_before = snapshot.cash(840).scaled_units
                return orvyquant.RiskGateDecision.reduce_to(
                    orvyquant.Quantity.from_scaled_units(2),
                    orvyquant.RiskDiagnostic.make(1, 1),
                )

        class CapitalPolicy:
            ## @brief Accepts the proposed trade while inspecting its owned snapshot.
            def evaluate_execution(self, snapshot, candidate):
                self.retained_snapshot = snapshot
                self.retained_candidate = candidate
                self.as_of = snapshot.as_of.unix_nanoseconds
                self.quantity = candidate.fill.quantity.scaled_units
                return orvyquant.CapitalExecutionDecision.accept()

        class Eligibility:
            ## @brief Makes order and cancellation effectiveness explicit at decision time.
            def order_effective_at(self, decision_ready_at, _request):
                return decision_ready_at

        class Delivery:
            ## @brief Uses a recorded zero-delay route for generated reports.
            def plan(self, _request):
                return orvyquant.ReportDeliveryPlan(0, profile_id=1, profile_version=1)

        fill_policy = FillPolicy()
        self.assertIsInstance(fill_policy, ExecutionPolicy)
        self.assertIsInstance(fill_policy, FillAppliedObserver)
        strategy = Strategy()
        validator = Validator()
        risk_gate = RiskGate()
        capital_policy = CapitalPolicy()
        ledger = orvyquant.PortfolioLedger()
        self.assertTrue(ledger.open_cash_balance(orvyquant.Money.from_scaled_units(840, 1_000, 0)))
        self.assertTrue(
            ledger.register_scale_metadata(
                7,
                840,
                0,
                1,
                0,
                first_time,
                first_time,
            )
        )

        cash_inputs = []
        fee_inputs = []

        def cash_posting(fill, before, after):
            cash_inputs.append((fill, before, after))
            amount = orvyquant.Money.from_scaled_units(
                840, -fill.price.scaled_units * fill.quantity.scaled_units, 0
            )
            return orvyquant.CashPosting.for_execution(
                amount, fill.execution_id, fill.executed_at
            )

        def fee_posting(fill, before, after):
            fee_inputs.append((fill, before, after))
            return []

        def valuation_provider(effective_at):
            amount = ledger.cash(840)
            component = orvyquant.EquityObservationComponent(
                orvyquant.EquityComponentKind.CASH, 840, None, amount, amount
            )
            return orvyquant.EquityObservation(
                effective_at,
                orvyquant.EquityObservationStatus.COMPLETE,
                amount,
                [component],
            )

        metadata = orvyquant.RunMetadata(
            1,
            "python-custom-policies-1",
            "0.1.0",
            first_time,
            fill_time,
            840,
            orvyquant.ResultComponentDescriptor("python-policy-test", "1"),
        )
        captured = orvyquant.run_with_policies_accounted_capture(
            events,
            strategy,
            fill_policy,
            ledger,
            cash_posting,
            fee_posting,
            valuation_provider,
            metadata,
            orvyquant.ObservationSchedule.every_effective_timestamp(),
            order_validation_policy=validator,
            hard_risk_gate=risk_gate,
            capital_execution_policy=capital_policy,
            order_eligibility=Eligibility(),
            report_delivery=Delivery(),
        )

        self.assertTrue(captured.captured, captured.error_kind)
        self.assertEqual(captured.result.completion, "completed")
        self.assertIsNotNone(strategy.receipt)
        self.assertTrue(strategy.receipt.accepted, strategy.receipt.error_kind)
        self.assertGreaterEqual(fill_policy.proposals, 1)
        self.assertEqual(len(fill_policy.applied), 1)
        self.assertEqual(validator.instrument_id, 7)
        self.assertEqual(validator.retained_terms.instrument_id, 7)
        self.assertEqual(risk_gate.cash_before, 1_000)
        with self.assertRaisesRegex(RuntimeError, "no longer active"):
            risk_gate.retained_snapshot.cash(840)
        self.assertEqual(capital_policy.as_of, 20)
        self.assertEqual(capital_policy.quantity, 2)
        self.assertEqual(capital_policy.retained_candidate.fill.quantity.scaled_units, 2)
        self.assertEqual(capital_policy.retained_snapshot.as_of.unix_nanoseconds, 20)
        self.assertEqual(strategy.retained_event.available_at.unix_nanoseconds, 10)
        self.assertEqual(fill_policy.retained[0].available_at.unix_nanoseconds, 20)
        self.assertEqual(fill_policy.retained[1].id, strategy.receipt.order_id)
        self.assertEqual(fill_policy.retained[2].unix_nanoseconds, 10)
        self.assertTrue(fill_policy.retained[3].includes(strategy.receipt.order_id))
        self.assertEqual(cash_inputs[0][0].quantity.scaled_units, 2)
        self.assertEqual(cash_inputs[0][1].open_quantity.scaled_units, 2)
        self.assertEqual(cash_inputs[0][2].status, orvyquant.OrderStatus.FILLED)
        self.assertEqual(fee_inputs[0][0].execution_id, cash_inputs[0][0].execution_id)
        self.assertEqual(ledger.cash(840).scaled_units, 800)
        self.assertEqual(ledger.positions()[0].quantity.scaled_units, 2)
        self.assertEqual(len(ledger.posted_trades()), 1)
        self.assertEqual(captured.result.observation_count, 2)
        facts = json.loads(captured.result.to_json())["accounting"]["facts"]
        self.assertEqual(len(facts["executions"]), 1)

    ## @brief Dispatches quote-arrival callbacks through their distinct native policy shape.
    def test_custom_order_arrival_policy_uses_standing_quote(self):
        quote_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        decision_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(20)
        ask = orvyquant.QuoteSide(
            orvyquant.Price.from_scaled_units(101),
            orvyquant.Quantity.from_scaled_units(4),
        )
        bid = orvyquant.QuoteSide(
            orvyquant.Price.from_scaled_units(100),
            orvyquant.Quantity.from_scaled_units(5),
        )
        quote = orvyquant.QuoteEvent(
            orvyquant.TopOfBook(bid, ask), quote_time, 7
        )
        events = [
            orvyquant.ReplayEvent.from_quote_event(quote, quote_time),
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(
                    decision_time, orvyquant.Price.from_scaled_units(100), 7
                ),
                decision_time,
            ),
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(
                    orvyquant.MarketTimestamp.from_unix_nanoseconds(30),
                    orvyquant.Price.from_scaled_units(100),
                    7,
                ),
                orvyquant.MarketTimestamp.from_unix_nanoseconds(30),
            ),
        ]

        class Strategy:
            ## @brief Submits after the quote has entered the standing cache.
            def on_event(self, event, context):
                if event.available_at.unix_nanoseconds == 20:
                    request = orvyquant.OrderRequest.market(
                        7, orvyquant.OrderSide.BUY, orvyquant.Quantity.from_scaled_units(2)
                    )
                    self.receipt = context.submit(
                        orvyquant.OrderSubmissionId(1, 4), request
                    )

        class ArrivalPolicy:
            def __init__(self):
                self.arrivals = []
                self.retained_quote = None
                self.retained_order = None

            ## @brief Fills from the visible ask and never receives generic event matching.
            def on_order_arrival(self, quote_event, order, now, execution_id):
                self.retained_quote = quote_event
                self.retained_order = order
                self.arrivals.append((quote_event.timestamp.unix_nanoseconds, now.unix_nanoseconds))
                return orvyquant.Fill.from_execution(
                    execution_id,
                    order.id,
                    order.request.instrument_id,
                    order.request.side,
                    quote_event.top_of_book.ask.price,
                    order.open_quantity,
                    now,
                )

        strategy = Strategy()
        policy = ArrivalPolicy()
        self.assertIsInstance(policy, OrderArrivalExecutionPolicy)
        outcome = orvyquant.run_with_policies(events, strategy, policy)

        self.assertTrue(outcome.succeeded, outcome.error_kind)
        self.assertIsNotNone(strategy.receipt)
        self.assertTrue(strategy.receipt.accepted, strategy.receipt.error_kind)
        self.assertTrue(strategy.receipt.accepted)
        self.assertEqual(policy.arrivals, [(10, 20)])
        self.assertEqual(policy.retained_quote.timestamp.unix_nanoseconds, 10)
        self.assertEqual(policy.retained_order.id, strategy.receipt.order_id)

    ## @brief Stages Python trigger state and prevents a stop using its trigger event to fill.
    def test_custom_stop_trigger_policy_stages_state_before_later_fill(self):
        event_times = (10, 20, 30, 40)
        events = [
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(
                    orvyquant.MarketTimestamp.from_unix_nanoseconds(event_time),
                    orvyquant.Price.from_scaled_units(100 - event_time // 10),
                    7,
                ),
                orvyquant.MarketTimestamp.from_unix_nanoseconds(event_time),
            )
            for event_time in event_times
        ]

        class Strategy:
            ## @brief Submits one custom-trigger stop before later observations arrive.
            def on_event(self, event, context):
                if event.available_at.unix_nanoseconds != 10:
                    return
                self.receipt = context.submit(
                    orvyquant.OrderSubmissionId(1, 4),
                    orvyquant.OrderRequest.stop_market(
                        7,
                        orvyquant.OrderSide.BUY,
                        orvyquant.Quantity.from_scaled_units(1),
                        orvyquant.Price.from_scaled_units(95),
                        orvyquant.StopTriggerSource.CUSTOM,
                    ),
                )

        class StopPolicy:
            required_capability = orvyquant.ReplayDataCapability.BAR_OPEN_EVENTS
            initial_state = 0

            def __init__(self):
                self.seen_states = []
                self.sequences = []

            ## @brief Triggers at the third event and stages a new counter each time.
            def prepare(self, order, event, metadata, state):
                self.seen_states.append(state)
                self.sequences.append(metadata.processing_sequence)
                if event.available_at.unix_nanoseconds == 30:
                    decision = orvyquant.StopTriggerDecision.triggered_by(
                        event.bar_open_event().price,
                        orvyquant.Price.from_scaled_units(97),
                    )
                else:
                    decision = orvyquant.StopTriggerDecision.no_trigger()
                return decision, state + 1

        class FillPolicy:
            ## @brief Fills only after activation, never on the triggering observation.
            def __call__(self, event, order, _accepted_at, _cutoff, execution_id):
                if event.available_at.unix_nanoseconds != 40:
                    return None
                return orvyquant.Fill.from_execution(
                    execution_id,
                    order.id,
                    order.request.instrument_id,
                    order.request.side,
                    event.bar_open_event().price,
                    order.open_quantity,
                    event.available_at,
                )

        strategy = Strategy()
        trigger_policy = StopPolicy()
        self.assertIsInstance(trigger_policy, StopTriggerPolicy)
        self.assertFalse(orvyquant.StopTriggerDecision.no_trigger().should_trigger)
        outcome = orvyquant.run_with_policies(
            events,
            strategy,
            FillPolicy(),
            stop_trigger_policy=trigger_policy,
            feed_capabilities=[
                orvyquant.InstrumentReplayCapabilities(
                    7, [orvyquant.ReplayDataCapability.BAR_OPEN_EVENTS]
                )
            ],
        )

        self.assertTrue(outcome.succeeded, outcome.error_kind)
        self.assertTrue(strategy.receipt.accepted, strategy.receipt.error_kind)
        self.assertEqual(trigger_policy.seen_states, [0, 1])
        self.assertEqual(trigger_policy.sequences, sorted(trigger_policy.sequences))

    ## @brief Rejects a custom stop when its required Python trigger policy is absent.
    def test_custom_stop_trigger_without_policy_returns_typed_failure(self):
        at = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        later = orvyquant.MarketTimestamp.from_unix_nanoseconds(20)
        events = [
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(at, orvyquant.Price.from_scaled_units(100), 7), at
            ),
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(later, orvyquant.Price.from_scaled_units(99), 7), later
            ),
        ]

        class Strategy:
            ## @brief Submits a custom stop that cannot be evaluated without a policy.
            def on_event(self, event, context):
                if event.available_at.unix_nanoseconds == 10:
                    request = orvyquant.OrderRequest.stop_market(
                        7,
                        orvyquant.OrderSide.BUY,
                        orvyquant.Quantity.from_scaled_units(1),
                        orvyquant.Price.from_scaled_units(95),
                        orvyquant.StopTriggerSource.CUSTOM,
                    )
                    self.receipt = context.submit(orvyquant.OrderSubmissionId(1, 4), request)

        class FillPolicy:
            ## @brief No fill is proposed in the absence of stop-trigger support.
            def __call__(self, _event, _order, _accepted_at, _cutoff, _execution_id):
                return None

        strategy = Strategy()
        outcome = orvyquant.run_with_policies(events, strategy, FillPolicy())

        self.assertTrue(outcome.succeeded, outcome.error_kind)
        self.assertFalse(strategy.receipt.accepted)
        self.assertEqual(strategy.receipt.error_kind, "missing_trigger_capability")

    ## @brief Keeps a committed fill when its post-commit Python hook raises.
    def test_custom_fill_hook_failure_keeps_committed_accounting(self):
        first_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        fill_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(20)
        events = [
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(first_time, orvyquant.Price.from_scaled_units(100), 7),
                first_time,
            ),
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(fill_time, orvyquant.Price.from_scaled_units(100), 7),
                fill_time,
            ),
        ]

        class Strategy:
            ## @brief Places an order that the later event can fill.
            def on_event(self, event, context):
                if event.available_at.unix_nanoseconds == 10:
                    request = orvyquant.OrderRequest.market(
                        7, orvyquant.OrderSide.BUY, orvyquant.Quantity.from_scaled_units(1)
                    )
                    context.submit(orvyquant.OrderSubmissionId(1, 4), request)

        class FillPolicy:
            ## @brief Proposes a one-unit execution at the current event's price.
            def __call__(self, event, order, _accepted_at, _cutoff, execution_id):
                if event.available_at.unix_nanoseconds != 20:
                    return None
                return orvyquant.Fill.from_execution(
                    execution_id,
                    order.id,
                    order.request.instrument_id,
                    order.request.side,
                    event.bar_open_event().price,
                    order.open_quantity,
                    event.available_at,
                )

            ## @brief Raises only after the engine has committed the proposed fill.
            def on_fill_applied(self, _fill):
                raise RuntimeError("observer failed after commit")

        ledger = orvyquant.PortfolioLedger()
        self.assertTrue(ledger.open_cash_balance(orvyquant.Money.from_scaled_units(840, 1_000, 0)))
        self.assertTrue(
            ledger.register_scale_metadata(
                7,
                840,
                0,
                1,
                0,
                first_time,
                first_time,
            )
        )

        def cash_posting(fill, _before, _after):
            amount = orvyquant.Money.from_scaled_units(840, -100, 0)
            return orvyquant.CashPosting.for_execution(
                amount, fill.execution_id, fill.executed_at
            )

        with self.assertRaisesRegex(RuntimeError, "observer failed after commit"):
            orvyquant.run_with_policies_accounted(
                events,
                Strategy(),
                FillPolicy(),
                ledger,
                cash_posting,
                lambda _fill, _before, _after: [],
            )

        self.assertEqual(ledger.cash(840).scaled_units, 900)
        self.assertEqual(ledger.positions()[0].quantity.scaled_units, 1)
        self.assertEqual(len(ledger.posted_trades()), 1)

    ## @brief Creates a contingent bracket with explicit limit exits through Python.
    def test_strategy_creates_bracket_with_explicit_limit_exits(self):
        first_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        fill_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(20)
        events = [
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(first_time, orvyquant.Price.from_scaled_units(100), 7),
                first_time,
            ),
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(fill_time, orvyquant.Price.from_scaled_units(101), 7),
                fill_time,
            ),
        ]

        class Strategy:
            def __init__(self):
                self.parent = None
                self.bracket = None

            def on_event(self, event, context):
                if (
                    event.payload_kind != "bar_open"
                    or event.bar_open_event().starts_at.unix_nanoseconds != 10
                ):
                    return
                quantity = orvyquant.Quantity.from_scaled_units(2)
                parent_request = orvyquant.OrderRequest.market(
                    7, orvyquant.OrderSide.BUY, quantity
                )
                self.parent = context.submit(orvyquant.OrderSubmissionId(1, 4), parent_request)
                take_profit = orvyquant.OrderRequest.limit(
                    7,
                    orvyquant.OrderSide.SELL,
                    quantity,
                    orvyquant.Price.from_scaled_units(110),
                ).with_reduce_only()
                stop_loss = orvyquant.OrderRequest.limit(
                    7,
                    orvyquant.OrderSide.SELL,
                    quantity,
                    orvyquant.Price.from_scaled_units(90),
                ).with_reduce_only()
                self.bracket = context.create_bracket(
                    orvyquant.BracketDefinition(
                        5,
                        self.parent.order_id,
                        orvyquant.OrderSubmissionId(2, 4),
                        take_profit,
                        orvyquant.OrderSubmissionId(3, 4),
                        stop_loss,
                    )
                )

        strategy = Strategy()
        ledger = orvyquant.PortfolioLedger()
        self.assertTrue(
            ledger.open_cash_balance(orvyquant.Money.from_scaled_units(840, 1_000_000, 2))
        )

        def cash_posting_model(fill, _before, _after):
            return orvyquant.CashPosting.for_execution(
                orvyquant.Money.from_scaled_units(840, 0, 2),
                fill.execution_id,
                fill.executed_at,
            )

        outcome = orvyquant.run_next_bar_open_accounted(
            events, strategy, ledger, cash_posting_model, lambda _fill, _before, _after: []
        )

        self.assertTrue(outcome.succeeded)
        self.assertTrue(strategy.parent.accepted)
        self.assertTrue(strategy.bracket.succeeded, strategy.bracket.error_kind)

    ## @brief Rejects non-callable accounting policies before replay mutates a ledger.
    def test_accounted_replay_requires_callable_models(self):
        timestamp = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        events = [
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(timestamp, orvyquant.Price.from_scaled_units(100), 7),
                timestamp,
            )
        ]
        ledger = orvyquant.PortfolioLedger()
        opening_cash = orvyquant.Money.from_scaled_units(840, 1_000, 2)
        self.assertTrue(ledger.open_cash_balance(opening_cash))

        class NotCallable:
            ## @brief Represents an invalid user-provided accounting policy.
            pass

        with self.assertRaisesRegex(TypeError, "cash_posting_model must be callable"):
            orvyquant.run_next_bar_open_accounted(
                events, object(), ledger, NotCallable(), lambda *_: []
            )

        balance = ledger.cash(840)
        self.assertIsNotNone(balance)
        self.assertEqual(balance.scaled_units, 1_000)
        self.assertEqual(ledger.posted_trades(), [])

    ## @brief Sweeps a selected L2 level and posts its fill through the same ledger.
    def test_depth_replay_routes_and_accounts_visible_levels(self):
        snapshot_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        order_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(20)
        feed = orvyquant.ReplayFeed()
        feed.append_depth_snapshot(
            snapshot_time,
            snapshot_time,
            7,
            3,
            [
                orvyquant.DepthLevel(
                    orvyquant.Price.from_scaled_units(10_100),
                    orvyquant.Quantity.from_scaled_units(5),
                )
            ],
            [
                orvyquant.DepthLevel(
                    orvyquant.Price.from_scaled_units(10_200),
                    orvyquant.Quantity.from_scaled_units(4),
                )
            ],
        )
        feed.append(
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(order_time, orvyquant.Price.from_scaled_units(10_150), 7),
                order_time,
            )
        )

        class Strategy:
            ## @brief Places a buy after the snapshot has become visible to replay.
            def on_event(self, event, context):
                if event.payload_kind == "bar_open":
                    request = orvyquant.OrderRequest.market(
                        7,
                        orvyquant.OrderSide.BUY,
                        orvyquant.Quantity.from_scaled_units(3),
                    )
                    context.submit(orvyquant.OrderSubmissionId(1, 4), request)

        ledger = orvyquant.PortfolioLedger()
        self.assertTrue(
            ledger.open_cash_balance(orvyquant.Money.from_scaled_units(840, 1_000_000, 2))
        )
        def cash_posting_model(fill, _before, _after):
            amount = orvyquant.Money.from_scaled_units(
                840, -fill.price.scaled_units * fill.quantity.scaled_units, 2
            )
            return orvyquant.CashPosting.for_execution(
                amount, fill.execution_id, fill.executed_at
            )

        outcome = orvyquant.run_depth_accounted(
            feed,
            Strategy(),
            ledger,
            lambda _order: 3,
            cash_posting_model,
            lambda _fill, _before, _after: [],
            orvyquant.DepthReplenishmentRule.RESET,
            orvyquant.QuoteQualityAction.STOP_REPLAY,
        )

        self.assertTrue(outcome.succeeded)
        self.assertEqual(len(ledger.posted_trades()), 1)
        trade = ledger.posted_trades()[0]
        self.assertEqual(trade.fill.price.scaled_units, 10_200)
        self.assertEqual(trade.fill.quantity.scaled_units, 3)
        self.assertEqual(trade.fill.executed_at.unix_nanoseconds, 20)
        self.assertEqual(ledger.cash(840).scaled_units, 969_400)

    ## @brief Lets a Python replenishment policy retain only part of consumed L2 size.
    def test_depth_replenishment_policy_receives_owned_update_values(self):
        snapshot_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        first_order_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(20)
        update_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(30)
        second_order_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(40)
        price = orvyquant.Price.from_scaled_units(10_200)
        feed = orvyquant.ReplayFeed()
        feed.append_depth_snapshot(
            snapshot_time,
            snapshot_time,
            7,
            3,
            [orvyquant.DepthLevel(orvyquant.Price.from_scaled_units(10_100),
                                 orvyquant.Quantity.from_scaled_units(5))],
            [orvyquant.DepthLevel(price, orvyquant.Quantity.from_scaled_units(2))],
        )
        feed.append(
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(first_order_time, price, 7), first_order_time
            )
        )
        feed.append_depth_updates(
            update_time,
            update_time,
            7,
            3,
            [
                orvyquant.DepthUpdate(
                    orvyquant.BookSide.ASK, price, orvyquant.Quantity.from_scaled_units(4)
                )
            ],
        )
        feed.append(
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(second_order_time, price, 7), second_order_time
            )
        )

        class Strategy:
            ## @brief Submits one buy before and one after the displayed-size update.
            def on_event(self, event, context):
                at = event.available_at.unix_nanoseconds
                if at == 20:
                    quantity = 2
                    key = 1
                elif at == 40:
                    quantity = 3
                    key = 2
                else:
                    return
                context.submit(
                    orvyquant.OrderSubmissionId(key, 4),
                    orvyquant.OrderRequest.market(
                        7, orvyquant.OrderSide.BUY,
                        orvyquant.Quantity.from_scaled_units(quantity),
                    ),
                )

        class Replenishment:
            ## @brief Retains one consumed unit when a level is refreshed.
            def __init__(self):
                self.inputs = []

            def __call__(self, update):
                self.inputs.append(
                    (
                        update.previous_displayed.scaled_units,
                        update.consumed.scaled_units,
                        update.updated_displayed.scaled_units,
                    )
                )
                return orvyquant.Quantity.from_scaled_units(1)

        ledger = orvyquant.PortfolioLedger()
        self.assertTrue(
            ledger.open_cash_balance(orvyquant.Money.from_scaled_units(840, 1_000_000, 2))
        )

        def cash_posting_model(fill, _before, _after):
            amount = orvyquant.Money.from_scaled_units(
                840, -fill.price.scaled_units * fill.quantity.scaled_units, 2
            )
            return orvyquant.CashPosting.for_execution(
                amount, fill.execution_id, fill.executed_at
            )

        replenishment = Replenishment()
        self.assertIsInstance(replenishment, DepthReplenishmentPolicy)
        outcome = orvyquant.run_depth_accounted(
            feed,
            Strategy(),
            ledger,
            lambda _order: 3,
            cash_posting_model,
            lambda _fill, _before, _after: [],
            orvyquant.DepthReplenishmentRule.RESET,
            orvyquant.QuoteQualityAction.STOP_REPLAY,
            replenishment_policy=replenishment,
        )

        self.assertTrue(outcome.succeeded, outcome.error_kind)
        self.assertEqual(replenishment.inputs, [(2, 2, 4)])
        self.assertEqual(
            [trade.fill.quantity.scaled_units for trade in ledger.posted_trades()], [2, 3]
        )

    ## @brief Captures a canonical result with opening equity, metrics, and JSON.
    def test_accounted_capture_exposes_result_metrics_and_report(self):
        first_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        fill_time = orvyquant.MarketTimestamp.from_unix_nanoseconds(20)
        events = [
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(first_time, orvyquant.Price.from_scaled_units(10_200), 7),
                first_time,
            ),
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(fill_time, orvyquant.Price.from_scaled_units(10_200), 7),
                fill_time,
            ),
        ]

        class Strategy:
            ## @brief Submits one order before its later bar-open execution.
            def on_event(self, event, context):
                if (
                    event.payload_kind == "bar_open"
                    and event.bar_open_event().starts_at.unix_nanoseconds == 10
                ):
                    request = orvyquant.OrderRequest.market(
                        7,
                        orvyquant.OrderSide.BUY,
                        orvyquant.Quantity.from_scaled_units(3),
                    )
                    context.submit(orvyquant.OrderSubmissionId(1, 4), request)

        ledger = orvyquant.PortfolioLedger()
        self.assertTrue(
            ledger.register_scale_metadata(7, 840, 2, 1, 0, first_time, first_time)
        )
        self.assertTrue(
            ledger.open_cash_balance(orvyquant.Money.from_scaled_units(840, 1_000_000, 2))
        )

        def cash_posting_model(fill, _before, _after):
            amount = orvyquant.Money.from_scaled_units(
                840, -fill.price.scaled_units * fill.quantity.scaled_units, 2
            )
            return orvyquant.CashPosting.for_execution(
                amount, fill.execution_id, fill.executed_at
            )

        def valuation_provider(effective_at):
            amount = ledger.cash(840)
            component = orvyquant.EquityObservationComponent(
                orvyquant.EquityComponentKind.CASH, 840, None, amount, amount
            )
            return orvyquant.EquityObservation(
                effective_at,
                orvyquant.EquityObservationStatus.COMPLETE,
                amount,
                [component],
            )

        metadata = orvyquant.RunMetadata(
            1,
            "python-capture-1",
            "0.1.0",
            first_time,
            fill_time,
            840,
            orvyquant.ResultComponentDescriptor("python-strategy", "1"),
        )
        captured = orvyquant.run_next_bar_open_accounted_capture(
            events,
            Strategy(),
            ledger,
            cash_posting_model,
            lambda _fill, _before, _after: [],
            valuation_provider,
            metadata,
            orvyquant.ObservationSchedule.every_effective_timestamp(),
        )

        self.assertTrue(captured.captured)
        self.assertEqual(captured.error_kind, "")
        self.assertIsNotNone(captured.result)
        result = captured.result
        self.assertEqual(result.completion, "completed")
        self.assertEqual(result.capture_status, "complete")
        self.assertEqual(result.accounting_capture_status, "complete")
        self.assertEqual(result.metadata.run_id, "python-capture-1")
        self.assertEqual(
            result.metadata.observation_schedule.name,
            "orvyquant.every-effective-timestamp",
        )
        self.assertEqual(result.initial_equity.reporting_equity.scaled_units, 1_000_000)
        self.assertEqual(result.observation_count, 2)
        self.assertEqual(result.observations[0].effective_at.unix_nanoseconds, 10)
        self.assertEqual(result.observations[0].reporting_equity.scaled_units, 1_000_000)
        self.assertEqual(result.observations[1].effective_at.unix_nanoseconds, 20)
        self.assertEqual(result.observations[1].reporting_equity.scaled_units, 969_400)
        metrics = result.calculate_metrics()
        self.assertEqual(metrics["starting_equity"]["status"], "valid")
        self.assertEqual(metrics["ending_equity"]["value"].scaled_units, 969_400)
        self.assertEqual(metrics["equity_change"]["value"].scaled_units, -30_600)

        callback_order = []

        class RealizationModel:
            ## @brief Supplies no family allocations while retaining native position grouping.
            def realize(self, run):
                callback_order.append(("realize", run.metadata.run_id))
                return orvyquant.TradeRealizationSeries()

        class GroupingModel:
            ## @brief Confirms the run and returns a structurally empty custom grouping.
            def group(self, run, realizations):
                callback_order.append(("group", run.metadata.run_id, realizations.is_consistent()))
                return orvyquant.TradeOutcomeSeries()

        class CostAllocationModel:
            ## @brief Returns an explicit no-cost allocation for the captured facts.
            def allocate(self, run, outcomes):
                callback_order.append(("allocate", run.metadata.run_id, outcomes.is_consistent()))
                return orvyquant.TradeCostAllocationSeries("python.no-cost", "1")

        realization_model = RealizationModel()
        grouping_model = GroupingModel()
        cost_model = CostAllocationModel()
        self.assertIsInstance(realization_model, TradeRealizationModel)
        self.assertIsInstance(grouping_model, TradeGroupingModel)
        self.assertIsInstance(cost_model, TradeCostAllocationModel)
        analysis = result.analyze_trade_outcomes(
            realization_model, grouping_model, cost_model
        )
        self.assertTrue(analysis.succeeded, analysis.error_kind)
        self.assertEqual(analysis.result.statistics.open_cycle_count, 0)
        self.assertEqual(
            callback_order,
            [
                ("realize", "python-capture-1"),
                ("group", "python-capture-1", True),
                ("allocate", "python-capture-1", True),
            ],
        )

        class InvalidRealizationModel:
            ## @brief Returns duplicate coverage rows so native grouping rejects the output.
            def realize(self, _run):
                series = orvyquant.TradeRealizationSeries()
                row = orvyquant.TradeRealizationCoverage(
                    7,
                    "python.realization",
                    "1",
                    orvyquant.TradeRealizationStatus.UNSUPPORTED,
                )
                series.coverage = [row, row]
                return series

        rejected_analysis = result.analyze_trade_outcomes(InvalidRealizationModel())
        self.assertFalse(rejected_analysis.succeeded)
        self.assertEqual(rejected_analysis.stage, "grouping")

        class CustomReturnMetric:
            ## @brief Declares a run-level ratio metric requiring two complete samples.
            def definition(self):
                return {
                    "name": "python.return-check",
                    "version": "1",
                    "unit": {"kind": "ratio"},
                    "scope": {"kind": "run"},
                    "parameters": [{"name": "sample_rule", "value": "all"}],
                    "requirements": {"minimum_observations": 2},
                }

            ## @brief Reads the immutable run and returns a Python-owned metric value.
            def evaluate(self, view):
                self.observations = view.observation_count
                report = json.loads(view.to_json())
                self.execution_count = len(report["accounting"]["facts"]["executions"])
                return {"status": "valid", "value": 0.25}

        class FailingMetric:
            ## @brief Declares an independent diagnostic-only test metric.
            def definition(self):
                return {
                    "name": "python.failing-check",
                    "version": "1",
                    "unit": {"kind": "count"},
                    "scope": {"kind": "run"},
                }

            ## @brief Raises to verify one metric failure does not stop its peers.
            def evaluate(self, _view):
                raise RuntimeError("custom metric failure")

        class InsufficientMetric:
            ## @brief Declares a metric that needs more samples than this run has.
            def definition(self):
                return {
                    "name": "python.insufficient-check",
                    "version": "1",
                    "unit": {"kind": "count"},
                    "scope": {"kind": "run"},
                    "requirements": {"minimum_observations": 3},
                }

            ## @brief Fails the test if completeness preflight calls evaluation.
            def evaluate(self, _view):
                raise AssertionError("insufficient metric must not be evaluated")

        class InvalidDefinitionMetric:
            ## @brief Declares an invalid instrument scope without an instrument ID.
            def definition(self):
                return {
                    "name": "python.invalid-scope",
                    "version": "1",
                    "unit": {"kind": "ratio"},
                    "scope": {"kind": "instrument"},
                }

            ## @brief Fails the test if native definition validation is bypassed.
            def evaluate(self, _view):
                raise AssertionError("invalid metric definition must not be evaluated")

        custom_metric = CustomReturnMetric()
        self.assertIsInstance(custom_metric, RunMetric)
        custom_results = result.evaluate_custom_metrics(
            [custom_metric, FailingMetric(), InsufficientMetric(), InvalidDefinitionMetric()]
        )
        self.assertEqual(custom_metric.observations, 2)
        self.assertEqual(custom_metric.execution_count, 1)
        self.assertEqual(custom_results[0]["name"], "python.return-check")
        self.assertEqual(custom_results[0]["parameters"][0]["value"], "all")
        self.assertEqual(custom_results[0]["status"], "valid")
        self.assertEqual(custom_results[0]["value"], 0.25)
        self.assertEqual(custom_results[1]["status"], "failed")
        self.assertEqual(custom_results[1]["diagnostics"][0]["code"], "metric-exception")
        self.assertEqual(custom_results[2]["status"], "insufficient_input")
        self.assertEqual(custom_results[2]["diagnostics"][0]["code"], "observation-count")
        self.assertEqual(custom_results[3]["status"], "failed")
        self.assertEqual(
            custom_results[3]["diagnostics"][0]["code"], "invalid-metric-definition"
        )

        native_returns = result.calculate_return_series()
        self.assertTrue(native_returns["succeeded"], native_returns["error_kind"])
        self.assertTrue(native_returns["series"].is_consistent())
        self.assertEqual(native_returns["series"].status, orvyquant.MetricStatus.VALID)
        native_experiment = orvyquant.ExperimentSelection(
            "native-search", "1", result, [7]
        )
        native_trial = native_experiment.add_trial("native", "config-a", result)
        self.assertTrue(native_trial["recorded"])
        self.assertTrue(native_trial["eligible"])
        native_experiment.mark_search_history_complete()
        insufficient_dsr = native_experiment.calculate_deflated_sharpe(
            "native", 0.0, 2, 3.0, "declared-grid-search-count"
        )
        self.assertTrue(insufficient_dsr["succeeded"], insufficient_dsr["error_kind"])
        self.assertEqual(insufficient_dsr["probability"]["status"], "insufficient_input")
        insufficient_pbo = native_experiment.calculate_pbo(
            4,
            orvyquant.CscvSelectionMetric.MEAN_RETURN,
            orvyquant.CscvRankTieRule.MIDRANK,
            100,
        )
        self.assertFalse(insufficient_pbo["succeeded"])
        self.assertEqual(insufficient_pbo["error_kind"], "insufficient_trials")

        def make_return_series(simple_returns):
            ## @brief Builds a scale-explicit four-period series with three flow cuts.
            boundary_times = [
                orvyquant.MarketTimestamp.from_unix_nanoseconds(12),
                orvyquant.MarketTimestamp.from_unix_nanoseconds(14),
                orvyquant.MarketTimestamp.from_unix_nanoseconds(16),
            ]

            def money(units):
                return orvyquant.Money.from_scaled_units(840, units, 2)

            def observation(at, units):
                amount = money(units)
                component = orvyquant.EquityObservationComponent(
                    orvyquant.EquityComponentKind.CASH,
                    840,
                    None,
                    amount,
                    amount,
                )
                return orvyquant.EquityObservation(
                    at,
                    orvyquant.EquityObservationStatus.COMPLETE,
                    amount,
                    [component],
                )

            start_units = [1_000_000]
            end_units = []
            flow_boundaries = []
            for period_index, simple_return in enumerate(simple_returns):
                finish_units = round(start_units[period_index] * (1.0 + simple_return))
                end_units.append(finish_units)
                if period_index < len(boundary_times):
                    next_start_units = finish_units + 2_000
                    boundary_time = boundary_times[period_index]
                    flow_boundaries.append(
                        orvyquant.PortfolioFlowBoundary(
                            boundary_time,
                            observation(boundary_time, finish_units),
                            observation(boundary_time, next_start_units),
                        )
                    )
                    start_units.append(next_start_units)

            start_times = [first_time, *boundary_times]
            end_times = [*boundary_times, fill_time]
            periods = []
            for period_index, simple_return in enumerate(simple_returns):
                start_kind = (
                    orvyquant.PortfolioReturnPointKind.OPENING_EQUITY
                    if period_index == 0
                    else orvyquant.PortfolioReturnPointKind.POST_FLOW_BOUNDARY
                )
                end_kind = (
                    orvyquant.PortfolioReturnPointKind.PRE_FLOW_BOUNDARY
                    if period_index < len(boundary_times)
                    else orvyquant.PortfolioReturnPointKind.SCHEDULED_OBSERVATION
                )
                periods.append(
                    orvyquant.PortfolioReturnPeriod(
                        start_times[period_index],
                        end_times[period_index],
                        money(start_units[period_index]),
                        money(end_units[period_index]),
                        simple_return,
                        orvyquant.PortfolioReturnPointSource(
                            start_kind, max(0, period_index - 1)
                        ),
                        orvyquant.PortfolioReturnPointSource(
                            end_kind,
                            period_index
                            if period_index < len(boundary_times)
                            else 1,
                        ),
                    )
                )
            return orvyquant.PortfolioReturnSeries(
                "python.flow-adjusted-return",
                "1",
                result.metadata.run_id,
                result.observation_count,
                result.metadata.observation_schedule,
                840,
                orvyquant.MetricStatus.VALID,
                periods,
                flow_boundaries,
            )

        returns_a = make_return_series([0.01, 0.035, -0.02, 0.045])
        returns_b = make_return_series([0.04, 0.01, 0.03, -0.002])
        self.assertTrue(returns_a.is_consistent())
        self.assertTrue(returns_b.is_consistent())
        experiment = orvyquant.ExperimentSelection("python-search", "1", result, [7])
        trial_a = experiment.add_trial("trial-a", "config-a", result, returns_a)
        trial_b = experiment.add_trial("trial-b", "config-b", result, returns_b)
        self.assertTrue(trial_a["recorded"])
        self.assertTrue(trial_a["eligible"])
        self.assertTrue(trial_b["recorded"])
        self.assertTrue(trial_b["eligible"])
        self.assertTrue(experiment.is_consistent())
        self.assertEqual(experiment.attempt_count, 2)
        self.assertEqual(experiment.trial_ids, ["trial-a", "trial-b"])
        experiment.mark_search_history_complete()
        dsr = experiment.calculate_deflated_sharpe(
            "trial-a", 0.0, 2, 3.0, "declared-grid-search-count"
        )
        self.assertTrue(dsr["succeeded"], dsr["error_kind"])
        self.assertEqual(dsr["probability"]["status"], "valid")
        self.assertIsNotNone(dsr["probability"]["value"])
        pbo = experiment.calculate_pbo(
            4,
            orvyquant.CscvSelectionMetric.MEAN_RETURN,
            orvyquant.CscvRankTieRule.MIDRANK,
            100,
        )
        self.assertTrue(pbo["succeeded"], pbo["error_kind"])
        self.assertEqual(pbo["probability"]["status"], "valid")
        self.assertEqual(pbo["trial_count"], 2)
        self.assertEqual(pbo["partition_count"], 6)
        self.assertEqual(len(pbo["rank_logits"]), 6)
        excluded_trial = experiment.record_ineligible(
            "pruned", "config-c", orvyquant.ExperimentTrialStatus.EXCLUDED, "dominated"
        )
        self.assertTrue(excluded_trial["recorded"])
        duplicate_trial = experiment.record_ineligible(
            "pruned", "config-d", orvyquant.ExperimentTrialStatus.EXCLUDED, "duplicate"
        )
        self.assertFalse(duplicate_trial["recorded"])
        self.assertTrue(experiment.is_consistent())

        custom_report = json.loads(result.to_json(custom_results))
        self.assertEqual(
            custom_report["python_custom_metrics"][0]["name"], "python.return-check"
        )

        self.assertIn("python-capture-1", result.terminal_summary())
        report = json.loads(result.to_json())
        self.assertEqual(report["run"]["run_id"], "python-capture-1")
        self.assertEqual(report["outcome"]["completion"], "completed")

        interval_schedule = orvyquant.ObservationSchedule.interval(5, first_time)
        self.assertIsNotNone(interval_schedule)
        with self.assertRaisesRegex(ValueError, "must be positive"):
            orvyquant.ObservationSchedule.interval(0, first_time)

    ## @brief Verifies every built-in accounted policy can capture a run result.
    def test_accounted_capture_supports_each_builtin_policy(self):
        start = orvyquant.MarketTimestamp.from_unix_nanoseconds(10)
        finish = orvyquant.MarketTimestamp.from_unix_nanoseconds(20)
        events = []
        ledger = orvyquant.PortfolioLedger()
        self.assertTrue(
            ledger.open_cash_balance(orvyquant.Money.from_scaled_units(840, 1_000_000, 2))
        )
        self.assertTrue(ledger.register_scale_metadata(7, 840, 2, 1, 0, start, start))

        class Strategy:
            ## @brief Accepts any delivered event for an empty replay fixture.
            def on_event(self, _event, _context):
                pass

        def valuation_provider(effective_at):
            amount = ledger.cash(840)
            component = orvyquant.EquityObservationComponent(
                orvyquant.EquityComponentKind.CASH, 840, None, amount, amount
            )
            return orvyquant.EquityObservation(
                effective_at,
                orvyquant.EquityObservationStatus.COMPLETE,
                amount,
                [component],
            )

        def metadata(run_id):
            return orvyquant.RunMetadata(
                1,
                run_id,
                "0.1.0",
                start,
                finish,
                840,
                orvyquant.ResultComponentDescriptor("python-strategy", "1"),
            )

        def cash_posting_model(_fill, _before, _after):
            return orvyquant.CashPosting.for_execution(
                orvyquant.Money.from_scaled_units(840, 0, 2), 1, finish
            )

        def fee_model(_fill, _before, _after):
            return []

        rules = orvyquant.MidpointSizeRules(
            orvyquant.BothMidpointSizes.AVERAGE_DOWN,
            orvyquant.OneMidpointSize.USE_KNOWN,
            orvyquant.NoMidpointSizes.WAIT,
        )
        tick_sizes = [
            orvyquant.InstrumentTickSize(
                7,
                orvyquant.TickSize.from_increment(
                    orvyquant.Price.from_scaled_units(1)
                ),
            )
        ]
        depth_feed = orvyquant.ReplayFeed()
        depth_feed.append_depth_snapshot(
            start,
            start,
            7,
            3,
            [
                orvyquant.DepthLevel(
                    orvyquant.Price.from_scaled_units(10_100),
                    orvyquant.Quantity.from_scaled_units(5),
                )
            ],
            [
                orvyquant.DepthLevel(
                    orvyquant.Price.from_scaled_units(10_200),
                    orvyquant.Quantity.from_scaled_units(4),
                )
            ],
        )
        depth_feed.append(
            orvyquant.ReplayEvent.from_bar_open_event(
                orvyquant.BarOpenEvent(finish, orvyquant.Price.from_scaled_units(10_150), 7),
                finish,
            )
        )

        class DepthStrategy:
            ## @brief Submits an order after an earlier depth snapshot was delivered.
            def on_event(self, event, context):
                if event.payload_kind == "bar_open":
                    request = orvyquant.OrderRequest.market(
                        7,
                        orvyquant.OrderSide.BUY,
                        orvyquant.Quantity.from_scaled_units(3),
                    )
                    context.submit(orvyquant.OrderSubmissionId(1, 4), request)

        captured_results = [
            orvyquant.run_next_quote_at_touch_accounted_capture(
                events,
                Strategy(),
                ledger,
                cash_posting_model,
                fee_model,
                valuation_provider,
                metadata("quote-touch-capture"),
                orvyquant.ObservationSchedule.final_only(),
                orvyquant.UnknownQuoteSizeRule.WAIT_FOR_KNOWN_SIZE,
                orvyquant.QuoteQualityAction.SKIP_FOR_EXECUTION,
            ),
            orvyquant.run_next_trade_print_accounted_capture(
                orvyquant.ReplayFeed(),
                Strategy(),
                ledger,
                cash_posting_model,
                fee_model,
                valuation_provider,
                metadata("trade-print-capture"),
                orvyquant.ObservationSchedule.final_only(),
                orvyquant.TradePrintLimitRule.TOUCH_OR_BETTER,
                orvyquant.UnknownTradeSizeRule.WAIT_FOR_KNOWN_SIZE,
            ),
            orvyquant.run_next_quote_midpoint_accounted_capture(
                events,
                Strategy(),
                ledger,
                cash_posting_model,
                fee_model,
                valuation_provider,
                metadata("midpoint-capture"),
                orvyquant.ObservationSchedule.final_only(),
                tick_sizes,
                orvyquant.MidpointPriceRounding.HALF_UP,
                rules,
                orvyquant.QuoteQualityAction.SKIP_FOR_EXECUTION,
            ),
            orvyquant.run_depth_accounted_capture(
                depth_feed,
                DepthStrategy(),
                ledger,
                lambda _order: 3,
                cash_posting_model,
                fee_model,
                valuation_provider,
                metadata("depth-capture"),
                orvyquant.ObservationSchedule.final_only(),
                orvyquant.DepthReplenishmentRule.RESET,
                orvyquant.QuoteQualityAction.SKIP_FOR_EXECUTION,
            ),
        ]

        for index, outcome in enumerate(captured_results):
            with self.subTest(index=index):
                self.assertTrue(outcome.captured, outcome.error_kind)
                self.assertIsNotNone(outcome.result)
                self.assertEqual(outcome.result.completion, "completed")
                self.assertEqual(outcome.result.observation_count, 1)
                self.assertEqual(
                    outcome.result.observations[0].effective_at.unix_nanoseconds, 20
                )
        depth_report = json.loads(captured_results[3].result.to_json())
        self.assertEqual(depth_report["activity"]["accepted_orders"], 1)
        self.assertEqual(
            depth_report["accounting"]["facts"]["orders"][0]["order"]["status"],
            "filled",
        )
        self.assertEqual(
            depth_report["accounting"]["facts"]["executions"][0]["fill"]["quantity"][
                "scaled_units"
            ],
            3,
        )


if __name__ == "__main__":
    unittest.main()
