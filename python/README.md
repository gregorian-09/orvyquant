# Python bindings

The nanobind module exposes exact fixed-point pricing and normalized replay
inputs. Python strategy objects can run through the C++ execution engine with
the built-in next-bar-open policy. The scale remains explicit, replay
availability is validated before dispatch, and integer boundaries are checked
before values enter C++.

Strategies implement `on_event(event, context)` and may add `on_start(context)`
and `on_finish(context)`. An event context supports synchronous order
submission, cancellation, replacement, and report-visible order, cash, and
position reads. A context expires
when its callback returns; retaining it is safe, but later access raises
`RuntimeError`. Optional `subscriptions()` and
`required_input_capabilities()` methods use the same filters and preflight
checks as the C++ strategy contract.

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

Ruff checks and formats the Python test sources:

```bash
python -m pip install -r requirements-dev.txt
ruff check python
ruff format --check python
```

This is the native extension foundation. Batch and streaming feed adapters,
additional execution and accounting policies, canonical run-result objects,
and package or wheel distribution remain later binding work.
