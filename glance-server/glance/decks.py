"""Decks of screens, and which screen is showing.

A deck is an ordered list of screens with a starting screen. The schedule
picks the deck by time of day; the device's buttons move through it.

The device keeps track of the screen it shows (2026-12-18): every request
names the deck and the position it wants (?deck=<id>&screen=<n>), and every
answer says which it got (X-Glance-Deck, X-Glance-Position). Asking for a
screen, rather than for a step, can be retried without stepping twice, adds up
several presses into one request and survives a server restart. A request for
another deck than the one the schedule shows now (or for none) gets the
deck's starting screen: a switch of decks starts over.
"""

from __future__ import annotations

import threading
import zlib
from dataclasses import dataclass
@dataclass(frozen=True)
class Deck:
    name: str
    screens: tuple[str, ...]
    start: str

    @property
    def id(self) -> str:
        """Names the deck to the device: 8 hex digits from its name and screens,
        so a deck whose screens change starts over, and any name fits a URL."""
        return f"{zlib.crc32(chr(0).join((self.name, *self.screens)).encode()):08x}"

    def position(self, deck_id: str | None, screen: int | None) -> int:
        """The position a request for (deck, screen) gets: that screen if it
        names this deck and one of its screens, else the starting screen."""
        if deck_id == self.id and screen is not None and screen < len(self.screens):
            return screen
        return self.screens.index(self.start)

    def neighbours(self, screen: str) -> tuple[str, ...]:
        """The screens a button press goes to from `screen` (previous, next)."""
        i, n = self.screens.index(screen), len(self.screens)
        return tuple(dict.fromkeys(s for s in (self.screens[(i - 1) % n], self.screens[(i + 1) % n]) if s != screen))


class Showing:
    """The screen last sent to the device, for drawing its next wake ahead.
    Only a guess: the device's own request decides what it gets."""

    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._deck: str | None = None
        self._screen: str | None = None

    def record(self, deck: Deck, screen: str) -> None:
        with self._lock:
            self._deck, self._screen = deck.id, screen

    def peek(self, deck: Deck) -> str:
        """The screen `deck` will show at the device's next wake: the one it
        was sent last, or the start of a deck it isn't showing yet."""
        with self._lock:
            if self._deck == deck.id and self._screen in deck.screens:
                return self._screen
            return deck.start

    def is_showing(self, deck: Deck, screen: str) -> bool:
        with self._lock:
            return self._deck == deck.id and self._screen == screen
