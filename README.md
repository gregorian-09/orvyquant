# OrvyQuant

OrvyQuant is a C++23 event-driven backtesting engine skeleton. It streams market
events to a handler in input order. Callers supply the historical event stream
in chronological order. Instrument identifiers cover forex, stocks, options,
futures, and other assets.

## Run the demo

Use Bazelisk to select the Bazel version pinned in `.bazelversion`.
The build expects a GCC or Clang toolchain with C++23 library support.

```sh
bazel build //...
bazel run //:demo
```

The demo replays sample forex and stock prices as signed scaled integers and
prints each instrument's decimal scale. Historical data ingestion, strategies,
order execution, and portfolio accounting are future work.

For CLion, set `bazel_binary` in the local project view to the absolute path
of `tools/clion-bazel`. The launcher enables CLion's generated aspect
packages only for its sync builds. Ordinary recursive commands exclude those
packages through `.bazelrc`, and Git ignores `.clwb/`.
