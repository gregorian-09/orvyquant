"""Structural typing contracts for Python policies passed directly to OrvyQuant.

These protocols are optional development-time annotations. The native extension
validates the callback shape when a run starts, so policy lookup does not use a
registry, YAML, imports by name, or runtime plugin discovery.
"""

from __future__ import annotations

from typing import Any, Protocol, Sequence, runtime_checkable


@runtime_checkable
class ExecutionPolicy(Protocol):
    """Propose a fill from one replay observation and working order."""

    def __call__(
        self,
        event: Any,
        order: Any,
        accepted_at: Any,
        cutoff: Any,
        execution_id: int,
    ) -> Any | None: ...


@runtime_checkable
class OrderArrivalExecutionPolicy(Protocol):
    """Propose a fill from the standing quote visible at order arrival."""

    def on_order_arrival(
        self, quote: Any, order: Any, now: Any, execution_id: int
    ) -> Any | None: ...


@runtime_checkable
class StopTriggerPolicy(Protocol):
    """Stage custom stop-trigger state and return its next immutable value.

    ``required_capability`` is a fixed input requirement for this adapter.
    ``prepare`` receives a deep copy of the previously committed state and
    returns ``(decision, next_state)``. OrvyQuant publishes the next state only
    after the native trigger transition has been accepted.
    """

    required_capability: Any

    def prepare(
        self, order: Any, event: Any, metadata: Any, state: Any
    ) -> tuple[Any, Any]: ...


@runtime_checkable
class DepthReplenishmentPolicy(Protocol):
    """Return retained simulated consumption after an absolute level update."""

    def __call__(self, update: Any) -> Any: ...


@runtime_checkable
class MidpointTickLookup(Protocol):
    """Resolve an instrument's fixed midpoint tick, or return ``None``."""

    def __call__(self, instrument_id: int) -> Any | None: ...


@runtime_checkable
class MidpointSizeModel(Protocol):
    """Return a shared quantity cap, zero to wait, or ``None`` for uncapped."""

    def __call__(self, bid: Any | None, ask: Any | None) -> Any | None: ...


@runtime_checkable
class ReplayFeedOrderingPolicy(Protocol):
    """Choose a feed ID among heads tied at the earliest availability time.

    ``tied_heads`` contains ``(feed_id, source_row)`` pairs and never exposes
    event payloads. Return one listed feed ID, or ``None`` to stop replay with
    an ambiguous-feed-order diagnostic.
    """

    def __call__(self, tied_heads: Sequence[tuple[int, int]]) -> int | None: ...


@runtime_checkable
class IntentArbitrator(Protocol):
    """Select compatible candidate indices from one preflighted order batch.

    ``resolve`` receives immutable risk candidates and declared conflict pairs.
    It returns selected indices in the original candidate space. Native code
    validates bounds, uniqueness, and conflict compatibility before admission.
    Exceptions become a typed arbitration failure; they do not partially admit
    candidates.
    """

    def resolve(self, candidates: Sequence[Any], conflicts: Sequence[Any]) -> Sequence[int]: ...


@runtime_checkable
class InstrumentLifecycleModel(Protocol):
    """Stage one custom lifecycle proposal and its next model state.

    ``prepare`` receives the normalized lifecycle event, an immutable mapping
    of point-in-time instrument terms, a read-only cash/position snapshot, and
    a deep copy of the previously committed state. It returns
    ``(InstrumentLifecycleProposal, next_state)``. OrvyQuant commits ledger,
    order cancellations, and the state transition atomically; a failed native
    transaction does not publish ``next_state``.
    """

    initial_state: Any

    def prepare(
        self, event: Any, terms: Any, ledger: Any, state: Any
    ) -> tuple[Any, Any]: ...


@runtime_checkable
class TransactionalCostBasisModel(Protocol):
    """Compute the next cost-basis state for one committed fill.

    ``prepare`` receives an immutable fill/scale input and a deep copy of the
    previously committed state. It returns the proposed next state. The
    native ledger publishes that state with a no-throw swap only after the
    fill and its cash/fee postings commit; rejected fills leave model state
    unchanged.
    """

    initial_state: Any

    def prepare(self, input: Any, state: Any) -> Any: ...


@runtime_checkable
class TradeRealizationModel(Protocol):
    """Allocate family-specific realized P&L from committed run facts."""

    def realize(self, run: Any) -> Any: ...


@runtime_checkable
class TradeGroupingModel(Protocol):
    """Group immutable position transitions and realization allocations into cycles."""

    def group(self, run: Any, realizations: Any) -> Any: ...


@runtime_checkable
class TradeCostAllocationModel(Protocol):
    """Attribute committed fee postings to the grouped trade cycles."""

    def allocate(self, run: Any, outcomes: Any) -> Any: ...


@runtime_checkable
class RunMetric(Protocol):
    """Evaluate one independently identified metric against an immutable run.

    ``definition`` returns a mapping with ``name``, ``version``, ``unit``, and
    ``scope``. Unit and scope are mappings using the stable lowercase values
    documented by :meth:`RunResult.evaluate_custom_metrics`; ``parameters``
    and ``requirements`` are optional mappings or sequences. ``evaluate``
    returns a mapping with a lowercase ``status``, a Python-owned ``value``,
    and optional diagnostic mappings. A failure in one metric is isolated from
    the remaining metrics.
    """

    def definition(self) -> Any: ...

    def evaluate(self, view: Any) -> Any: ...


@runtime_checkable
class FillAppliedObserver(Protocol):
    """Observe a committed fill after native execution and accounting finish."""

    def on_fill_applied(self, fill: Any) -> None: ...


@runtime_checkable
class OrderValidationPolicy(Protocol):
    """Return an effective request, or ``None`` to reject admission."""

    def validate(self, request: Any, terms: Any | None, at: Any) -> Any | None: ...


@runtime_checkable
class HardRiskGate(Protocol):
    """Return a typed allow, reject, or quantity-reduction decision."""

    def evaluate(self, candidate: Any, snapshot: Any) -> Any: ...


@runtime_checkable
class ExecutionCapitalPolicy(Protocol):
    """Accept, reject, or reduce a proposed fill against cash and reserves."""

    def evaluate_execution(self, snapshot: Any, candidate: Any) -> Any: ...


@runtime_checkable
class OrderEligibilityPolicy(Protocol):
    """Return when a new order becomes effective; ``None`` is invalid."""

    def order_effective_at(self, decision_ready_at: Any, request: Any) -> Any | None: ...


@runtime_checkable
class CancellationEligibilityPolicy(Protocol):
    """Optionally return when a cancellation becomes effective."""

    def cancellation_effective_at(
        self, decision_ready_at: Any, request: Any
    ) -> Any | None: ...


@runtime_checkable
class ReportDeliveryPolicy(Protocol):
    """Return a typed delivery plan, or ``None`` to reject report scheduling."""

    def plan(self, request: Any) -> Any | None: ...


@runtime_checkable
class CashPostingModel(Protocol):
    """Prepare one cash posting from a fill and its order transition."""

    def __call__(self, fill: Any, order_before: Any, order_after: Any) -> Any: ...


@runtime_checkable
class FeeModel(Protocol):
    """Prepare zero or more fee postings without committing external state."""

    def __call__(
        self, fill: Any, order_before: Any, order_after: Any
    ) -> list[Any] | tuple[Any, ...] | None: ...


@runtime_checkable
class ValuationProvider(Protocol):
    """Provide one owned equity observation at the requested effective time."""

    def __call__(self, effective_at: Any) -> Any: ...
