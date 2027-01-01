# Python bindings

The nanobind module exposes exact fixed-point pricing and normalized replay
inputs. Python strategy objects run through the C++ execution engine with
next-bar-open, fresh L1 quote-at-touch, reported-trade, or L1 midpoint
execution. Midpoint execution requires an explicit per-instrument tick size,
price-rounding rule, and size rule. Replay availability is validated before
dispatch, and integer boundaries are checked before values enter C++.

Inputs include market events, completed bars, bar openings, L1 quotes, and
trade prints. `ReplayFeed` owns its envelopes and copied L2 snapshot/update
storage, so Python-provided depth arrays cannot dangle during replay. The
`run_depth_accounted` entry point routes orders to an instrument-local book,
uses an explicit replenishment rule, and commits each level fill through the
portfolio ledger.

`merge_replay_feeds([feed_a, feed_b, ...], tie_policy=None)` lazily merges
multiple owned feeds by `available_at`. Each source feed must be idle, distinct,
and unmerged; after it becomes a merge source, it is sealed against further
appends. A custom `tie_policy` is called only when current feed heads share the
earliest availability time. It receives `(feed_id, source_row)` pairs, cannot
inspect event payloads, and returns one listed feed ID or `None` to stop with a
typed feed-merge error. The selected source and row are available in
`context.metadata["source"]`, and `declared_feed_order` is the input order.
Per-feed availability regressions are rejected without looking ahead within a
feed beyond its next row.

## User-defined policies

Pass policy objects directly to `run_with_policies`,
`run_with_policies_accounted`, or `run_with_policies_accounted_capture`. There
is no runtime registry, YAML loader, module-name lookup, or policy discovery.
The optional structural type contracts live in
`python/orvyquant/orvyquant_policy_contracts.py` and are exposed by the Bazel
target `//python/orvyquant:orvyquant_policy_contracts`.

The event-matching execution shape is a callable that receives an owned
`ReplayEvent`, `WorkingOrder`, acceptance timestamp, acceptance cutoff, and
engine-issued execution ID. It returns `Fill` or `None`. Quote-arrival
execution uses a separate object with `on_order_arrival(quote, order, now,
execution_id)`. These are distinct native policy shapes; an object that
implements both is rejected so one callback mode is never silently ignored.
Either shape may also implement `on_fill_applied(fill)`. That notification runs
after the native fill and accounting transaction commits. If it raises, the
fill remains committed; uncaptured replay propagates the exception, while
captured replay records an aborted result with the committed prefix.

Other directly injected contracts are:

| Policy | Python callback | Callback result |
| --- | --- | --- |
| Request validation | `validate(request, terms, at)` | Effective `OrderRequest`, or `None` to reject |
| Hard risk | `evaluate(candidate, snapshot)` | `RiskGateDecision.allow()`, `.reject(...)`, or `.reduce_to(...)` |
| Execution capital | `evaluate_execution(snapshot, candidate)` | `CapitalExecutionDecision.accept()`, `.reject()`, or `.reduce_to(...)` |
| Order eligibility | `order_effective_at(decision_ready_at, request)` | Effective `MarketTimestamp` |
| Cancellation eligibility | Optional `cancellation_effective_at(decision_ready_at, request)` | Effective `MarketTimestamp`; otherwise order timing is reused |
| Report delivery | `plan(request)` | `ReportDeliveryPlan`, or `None` to reject scheduling |
| Custom stop trigger | `prepare(order, event, metadata, state)` | `(StopTriggerDecision, next_state)` |
| L2 replenishment | `replenishment_policy(update)` | `Quantity` consumption to retain |
| Midpoint tick lookup | `tick_lookup(instrument_id)` | `TickSize`, or `None` to withhold the quote |
| Midpoint size model | `size_model(bid_size, ask_size)` | `Quantity`, zero to wait, or `None` for uncapped |
| Replay feed tie ordering | `tie_policy(tied_heads)` | One listed feed ID, or `None` to reject the tie |
| Cash preparation | `cash_posting_model(fill, before, after)` | One `CashPosting` |
| Fee preparation | `fee_model(fill, before, after)` | A sequence of `FeePosting`, or `None` |
| Valuation | `valuation_provider(effective_at)` | One complete or explicitly incomplete `EquityObservation` |

Risk snapshots are read-only and callback-scoped; retaining one for later use
raises `RuntimeError`. Capital inputs and market/order values are owned copies.
The engine validates decisions and retains authority over IDs, working-order
state, fill application, shared liquidity, reservations, and ledger commits.
Python callbacks for cash and fees are pure, deterministic preparation steps;
they return proposals and must not mutate durable model state. Stateful fee
commit and custom instrument-lifecycle settlement
remain C++ policy responsibilities because their commit phase must satisfy the
native no-throw transaction contract. Python order-eligibility callback errors
are converted to typed replay failures because that native callback is
`noexcept`; other policy callback exceptions propagate through uncaptured
replay.

Custom stop-trigger policies declare one fixed `required_capability` and may
provide `initial_state`. Their `prepare` callback receives owned order and
event values, a `StopTriggerMetadata` value, and a deep copy of the last
committed state. It returns a `StopTriggerDecision` plus the next state.
OrvyQuant validates the decision and applies the native trigger transition
before publishing the new state through a no-throw native move. A triggering
observation cannot also fill the newly activated order. The declared
capability must be present in `feed_capabilities` for the order's instrument;
otherwise admission is rejected before assigning an order ID.

`run_depth_accounted` and its capture form accept an optional
`replenishment_policy(update)` callback. The owned `DepthReplenishmentInput`
reports previous displayed size, prior simulated consumption, and the new
displayed size. Return the amount of consumption to retain; native replay
rejects values greater than prior consumption. A zero-size removal and a new
level insertion bypass the callback. The built-in reset or carry-forward rule
is used when no callback is supplied.

The midpoint run functions accept optional `tick_lookup` and `size_model`
callbacks. When `tick_lookup` is present, pass an empty `tick_sizes` list;
otherwise the fixed table remains the default. A lookup returns a `TickSize`
or `None` to withhold execution on that quote. The size model receives the
optional displayed bid and ask quantities and returns one shared cap, zero to
withhold fills, or `None` for uncapped execution. Python exceptions propagate
from the active policy callback instead of being treated as missing data.

```python
import orvyquant


class MyFillPolicy:
    def __call__(self, event, order, accepted_at, cutoff, execution_id):
        if event.payload_kind != "bar_open":
            return None
        opening = event.bar_open_event()
        return orvyquant.Fill.from_execution(
            execution_id,
            order.id,
            order.request.instrument_id,
            order.request.side,
            opening.price,
            order.open_quantity,
            opening.starts_at,
        )

    def on_fill_applied(self, fill):
        # This hook observes the already committed native fill.
        pass


outcome = orvyquant.run_with_policies_accounted(
    events,
    strategy,
    MyFillPolicy(),
    ledger,
    cash_posting_model,
    fee_model,
    hard_risk_gate=my_risk_gate,
    capital_execution_policy=my_capital_policy,
)
```

Use `run_with_policies_accounted_capture` with the same policy arguments plus
run metadata, an observation schedule, and a valuation provider when the
custom-policy run also needs the canonical `RunResult`, metrics, terminal
summary, and JSON report.

Strategies implement `on_event(event, context)` and may add `on_start(context)`
and `on_finish(context)`. An event context supports synchronous order
submission, grouped direct-order batches, cancellation, replacement, and
report-visible order, cash, and position reads. Batch input preserves source
order; the generic default rejects candidates named by conflict edges, while
selected admissions commit independently. Cash and position values may be
unavailable when the selected replay API has no accounting ledger. A context
expires when its callback returns; retaining it is safe, but later access
raises `RuntimeError`. Optional `subscriptions()` and
`required_input_capabilities()` methods use the same filters and preflight
checks as the C++ strategy contract.

For grouped decisions, build `DirectOrderIntent` values with explicit
`IntentTimes` and submit them at the callback position. Conflict edges use
source indices; OrvyQuant's generic default excludes every candidate on an
edge and returns those decisions in the arbitration diagnostics. Selected
admissions remain individually committed.

An optional `IntentArbitrator` object can replace that generic decision. Its
`resolve(candidates, conflicts)` method returns candidate indices in the input
space. OrvyQuant checks the result for duplicate or out-of-range indices and
rejects selections that include both sides of a declared conflict before any
candidate is admitted. A raised exception or malformed result produces a
typed arbitration failure without partially admitting the batch.

Persistent position targets stay caller-owned. Python can construct a
`PositionTargetKey`, choose an `ExecutionProfileId`, create a
`TargetOrderCandidate` from an explicit order request and revision, then submit
that candidate through `StrategyContext.submit_target_candidate`. The run
checks profile consistency, applies the normal admission path, and returns
whether the accepted child retained its target provenance. Registry updates,
target reconciliation, and candidate generation remain strategy policy.

Python order requests include market, limit, stop-market, stop-limit, and
trailing stop variants. Each factory accepts an explicit validity value, with
good-till-canceled as the default; stop trigger source and trailing offset are
explicit inputs.

`PortfolioLedger` is caller-owned. Accounted replay functions accept a cash
posting callback and a fee callback. Each callback receives the fill and the
working-order state before and after it. The cash callback returns one
`CashPosting`; the fee callback returns zero or more `FeePosting` values (or
`None`). Their `Money` values retain an explicit currency and decimal scale.
Callbacks run during transaction preparation, so they must be deterministic
and must not commit durable Python-side state. The fee adapter's commit phase
is no-throw C++ code; firms that need stateful fee commits should provide that
model in C++.

Each built-in accounted execution path has a result-capture entry point. It
takes run metadata, an observation schedule, and a valuation callback, then
returns an owned `RunResult` with the captured equity path and committed
account facts. The result exposes built-in metrics, a terminal summary, and
schema-versioned JSON. Register instrument scale metadata on the ledger before
replay when the report must preserve price and quantity scales.

```python
ledger = orvyquant.PortfolioLedger()
ledger.open_cash_balance(orvyquant.Money.from_scaled_units(840, 1_000_000, 2))


def cash_posting(fill, order_before, order_after):
    notional = -fill.price.scaled_units * fill.quantity.scaled_units
    amount = orvyquant.Money.from_scaled_units(840, notional, 2)
    return orvyquant.CashPosting.for_execution(
        amount, fill.execution_id, fill.executed_at
    )


def fee_postings(fill, order_before, order_after):
    amount = orvyquant.Money.from_scaled_units(840, 50, 2)
    return [
        orvyquant.FeePosting.for_order(
            amount, fill.executed_at, fill.order_id, 1
        )
    ]


outcome = orvyquant.run_next_bar_open_accounted(
    events, ExampleStrategy(), ledger, cash_posting, fee_postings
)
```

For a canonical result, provide valuation observations at requested times.
The same form is available for quote-touch, reported-trade, midpoint, and
routed depth accounting:

```python
metadata = orvyquant.RunMetadata(
    1,
    "run-001",
    "0.1.0",
    start,
    finish,
    840,
    orvyquant.ResultComponentDescriptor("strategy", "1"),
)
captured = orvyquant.run_next_bar_open_accounted_capture(
    events,
    ExampleStrategy(),
    ledger,
    cash_posting,
    fee_postings,
    valuation_provider,
    metadata,
    orvyquant.ObservationSchedule.every_effective_timestamp(),
)
if captured.captured:
    print(captured.result.terminal_summary())
    metrics = captured.result.calculate_metrics()
    report_json = captured.result.to_json()
```

Python can also evaluate independently defined run metrics against the
captured result. `definition()` returns stable identity, unit, scope, optional
parameters, and optional completeness requirements. `evaluate(view)` returns a
status, a Python-owned value, and optional diagnostics. One metric exception
becomes a `failed` result and does not prevent later metrics from running.

```python
class ReturnCheck:
    def definition(self):
        return {
            "name": "example.return-check",
            "version": "1",
            "unit": {"kind": "ratio"},
            "scope": {"kind": "run"},
            "parameters": [{"name": "gap_rule", "value": "reject"}],
            "requirements": {
                "minimum_observations": 2,
                "accepts_aborted_prefix": False,
                "accepts_observation_gaps": False,
                "requires_accounting_capture": False,
                "requires_no_external_cash_flows": False,
                "requires_complete_capture": True,
            },
        }

    def evaluate(self, view):
        return {"status": "valid", "value": 0.125}


custom_results = captured.result.evaluate_custom_metrics([ReturnCheck()])
report_json = captured.result.to_json(custom_metrics=custom_results)
```

The result list preserves the declared metric name/version, unit, scope,
parameters, status, value, and diagnostics. Values included in JSON must be
JSON-compatible; `to_json()` without that argument remains the canonical native
report. The run view is read-only by contract and exposes the same retained run
object used by `calculate_metrics`, `terminal_summary`, and `to_json`.

Python callers can inspect balances, positions, and committed trades after the
run, including when a later replay operation fails. For depth replay,
`run_depth_accounted` accepts a Python `book_router(order)` returning a book ID
or `None`, plus `DepthReplenishmentRule.RESET` or
`DepthReplenishmentRule.CARRY_FORWARD`.

```python
import orvyquant


class ExampleStrategy:
    def __init__(self):
        self.submitted = False

    def on_start(self, context):
        print(context.phase)  # "starting"

    def on_event(self, event, context):
        if event.payload_kind == "bar_open":
            opening = event.bar_open_event()
            if opening.instrument_id == 7 and not self.submitted:
                request = orvyquant.OrderRequest.market(
                    7,
                    orvyquant.OrderSide.BUY,
                    orvyquant.Quantity.from_scaled_units(10),
                )
                receipt = context.submit(orvyquant.OrderSubmissionId(1, 4), request)
                if not receipt.accepted:
                    print(receipt.error_kind)
                else:
                    self.submitted = True

    def on_finish(self, context):
        print(context.phase)  # "finishing"


# `events` is a sequence of normalized `ReplayEvent` values.
outcome = orvyquant.run_next_bar_open(events, ExampleStrategy())
```

Callback exceptions propagate as Python exceptions. Engine failures return a
`ReplayOutcome`; order commands return `SubmissionOutcome`, `CancelOutcome`, or
`ReplaceOutcome` values that retain the command result and coarse error family.

Build the extension and run its Python tests with Bazel:

```bash
bazel build //python/orvyquant:orvyquant_python
bazel test //:python_binding_test --jobs=1 --cache_test_results=no
```

Build a wheel for the active platform and a selected CPython minor version
(3.12 through 3.14):

```bash
bazel build //python/orvyquant:orvyquant_wheel --jobs=1 \
  --@rules_python//python/config_settings:python_version=3.12
```

Use the matching Python version flag for each wheel. Builds on native macOS
and Windows hosts produce their corresponding platform wheels. Native Linux
builds use a host-specific `linux_*` tag. For portable glibc Linux wheels,
build inside a manylinux 2.28 environment and set the matching platform tag:

```bash
bazel build //python/orvyquant:orvyquant_wheel --jobs=1 \
  --@rules_python//python/config_settings:python_version=3.12 \
  --define=ORVYQUANT_WHEEL_PLATFORM=manylinux_2_28_x86_64
```

The wheel target is configured for CPython 3.12–3.14 on x86_64 and arm64
Linux, x86_64 and arm64 macOS, and x86_64 Windows. Python 3.12 and 3.14 wheels
were built and imported locally. Python 3.15 is currently unsupported by the
pinned `rules_python` 1.7.0 toolchain, which resolves it to prerelease headers
that fail in nanobind.
Support for Python 3.15 requires a toolchain update and a passing build.
These are version-specific CPython ABI wheels; PyPy and free-threaded CPython
wheels are not included. Linux wheels use `manylinux_2_28` only when explicitly
selected and built in the corresponding manylinux environment. Alpine's musl
ABI needs separate `musllinux` wheels.

Ruff checks and formats the Python test sources:

```bash
python -m pip install -r requirements-dev.txt
ruff check python
ruff format --check python
```

Strategy, normalized input, built-in execution, L2 routing, ledger accounting,
grouped direct-order commands, and canonical result capture for every built-in
accounted execution policy are in place. Python user-defined execution, risk,
and fee-commit policies remain composed in C++; Python cash and fee callbacks
cover transaction preparation only. Event-batch callback delivery and
callback-performance measurement remain separate work. The GitHub Actions
wheel workflow builds and import-smoke-tests CPython 3.12–3.14 wheels on the
documented native operating systems and architectures, plus manylinux 2.28
Linux wheels. Publishing release artifacts remains separate work.
