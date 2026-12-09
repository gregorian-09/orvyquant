# OrvyQuant

OrvyQuant is a C++23 event-driven backtesting engine. It provides caller-ordered
and scheduled event replay, pluggable execution and fee models, and order, cash,
and position accounting. Users supply the historical events and define the
strategy and model callbacks. Instrument identifiers cover forex, stocks,
options, futures, and other assets.

## Run the demo

Use Bazelisk to select the Bazel version pinned in `.bazelversion`.
The build expects a GCC or Clang toolchain with C++23 library support.

```sh
bazel build //...
bazel run //:demo
```

The demo replays sample forex and stock prices as signed scaled integers and
prints each instrument's decimal scale. The test suite includes an end-to-end
single-stock workflow: a signal from the prior completed bar fills at the exact
next-bar open, with fees and cash and position accounting applied before the
strategy receives the fill report. An order submitted after seeing that open
remains working. Portfolio allocation and valuation, full risk and exit
workflows, and instrument lifecycle models remain in development.

A separate multi-instrument accounting test verifies that distinct positions
can share one currency balance, with each fill's cash movement supplied by the
user's cash-posting model.

For CLion, set `bazel_binary` in the local project view to the absolute path
of `tools/clion-bazel`. The launcher enables CLion's generated aspect
packages only for its sync builds. Ordinary recursive commands exclude those
packages through `.bazelrc`, and Git ignores `.clwb/`.
