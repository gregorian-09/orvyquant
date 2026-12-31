# Python bindings

The first nanobind module exposes OrvyQuant's exact fixed-point pricing API:
`PriceScale`, `Price`, and `parse_decimal_price`. The scale is always explicit,
and parsing errors become Python `ValueError`s.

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

This is the native extension foundation. Python package and wheel distribution,
strategy callbacks, event batches, and result objects will be added in later
binding work.
