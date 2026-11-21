"""Replay an ordered stream of events and dispatch each to a handler."""

from collections.abc import Callable, Iterable

from orvyquant.events import Event


def replay(events: Iterable[Event], handle_event: Callable[[Event], None]) -> None:
    """Dispatch events in input order, preserving ties between timestamps."""
    for event in events:
        handle_event(event)
