"""Run a small backtest event stream with sample prices."""

from datetime import datetime, timezone
from decimal import Decimal

from orvyquant.engine import replay
from orvyquant.events import AssetClass, Event, Instrument, MarketEvent


def show_event(event: Event) -> None:
    if isinstance(event, MarketEvent):
        print(f"{event.timestamp.isoformat()} {event.instrument.symbol} {event.price}")


def main() -> None:
    timestamp = datetime(2025, 1, 2, 15, 0, tzinfo=timezone.utc)
    events = (
        MarketEvent(timestamp, Instrument("EUR/USD", AssetClass.FOREX), Decimal("1.0350")),
        MarketEvent(timestamp, Instrument("AAPL", AssetClass.STOCK), Decimal("243.85")),
    )
    replay(events, show_event)


if __name__ == "__main__":
    main()
