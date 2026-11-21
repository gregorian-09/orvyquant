"""Instrument identifiers and events shared by the backtest loop."""

from dataclasses import dataclass
from datetime import datetime
from decimal import Decimal
from enum import Enum


class AssetClass(Enum):
    FOREX = "forex"
    STOCK = "stock"
    OPTION = "option"
    FUTURE = "future"
    OTHER = "other"


@dataclass(frozen=True)
class Instrument:
    symbol: str
    asset_class: AssetClass


@dataclass(frozen=True)
class Event:
    timestamp: datetime


@dataclass(frozen=True)
class MarketEvent(Event):
    instrument: Instrument
    price: Decimal
