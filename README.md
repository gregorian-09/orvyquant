# OrvyQuant

OrvyQuant is an event-driven backtesting engine skeleton. It streams market
events to a handler in input order. Callers supply the historical event stream
in chronological order. Instrument identifiers cover forex, stocks, options,
futures, and other assets.

## Run the demo

Use Bazelisk to select the Bazel version pinned in `.bazelversion`.

```sh
bazel build //...
bazel run //:demo
```

The demo replays sample forex and stock prices. Historical data ingestion,
strategies, order execution, and portfolio accounting are future work.
