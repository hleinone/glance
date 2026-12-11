"""`python -m glance setup`: asks which widgets to show, then only what
those need (the Digitransit key and the stops for departures, home for the
weather and the sun), and writes config.local.toml with a screen of them.
../install.sh runs it on the Pi over ssh; it works the same on any machine.

An existing config.local.toml is kept unless `--reconfigure` is given (the
old one is then kept as config.local.toml.bak), so running the installer
again only updates the code.
"""

from __future__ import annotations

import getpass
import json
import os
import re
import urllib.parse
import urllib.request
from collections.abc import Callable
from dataclasses import dataclass, field
from pathlib import Path

from .sources import hsl

KEY_URL = "https://digitransit.fi/en/developers/"
STOPS_RADIUS_M = 600
MAX_STOP_WIDGETS = 3

NEARBY_QUERY = """
query Nearby($lat: Float!, $lon: Float!, $radius: Int!) {
  stopsByRadius(lat: $lat, lon: $lon, radius: $radius, first: 40) {
    edges { node { distance stop {
      gtfsId code name vehicleMode
      patterns { route { shortName } }
    } } }
  }
}
"""

MODE_WORDS = {
    "en": {"BUS": "buses", "TRAM": "trams", "RAIL": "trains", "SUBWAY": "metro", "FERRY": "ferries"},
    "fi": {"BUS": "bussit", "TRAM": "ratikat", "RAIL": "junat", "SUBWAY": "metro", "FERRY": "lautat"},
}


@dataclass
class Place:
    label: str
    lat: float
    lon: float


@dataclass
class StopGroup:
    """Stops sharing a name and a mode (a station's platforms), shown as one widget."""
    name: str
    mode: str
    refs: list[str] = field(default_factory=list)  # codes as on the sign, or gtfsIds
    distance: int = 0
    routes: set[str] = field(default_factory=set)

    def describe(self) -> str:
        routes = ", ".join(sorted(self.routes, key=_natural))
        return f"{self.name} ({self.mode.lower()}, {self.distance} m) {' '.join(self.refs)}" + (f": {routes}" if routes else "")


def _natural(text: str):
    return [int(p) if p.isdigit() else p for p in re.split(r"(\d+)", text)]


# --- talking to Digitransit ------------------------------------------------

def _get(path: str, params: dict, key: str) -> dict:
    url = "https://api.digitransit.fi/geocoding/v1/" + path + "?" + urllib.parse.urlencode(params)
    return hsl._request(urllib.request.Request(
        url, headers={"User-Agent": hsl.USER_AGENT, "digitransit-subscription-key": key}))


def places(data: dict) -> list[Place]:
    """Places from a geocoding answer, as (label, lat, lon)."""
    found = []
    for feature in data.get("features") or []:
        try:
            lon, lat = feature["geometry"]["coordinates"][:2]
            label = str(feature["properties"]["label"])[:hsl.MAX_TEXT]
            found.append(Place(label, float(lat), float(lon)))
        except (KeyError, TypeError, ValueError):
            continue
    return found


def find_places(text: str, key: str) -> list[Place]:
    return places(_get("search", {"text": text, "size": 5, "lang": "fi"}, key))


def group_stops(data: dict) -> list[StopGroup]:
    """The stops of a stopsByRadius answer, nearest first, one group per name
    and mode."""
    groups: dict[tuple[str, str], StopGroup] = {}
    edges = ((data.get("stopsByRadius") or {}).get("edges")) or []
    for edge in sorted(edges, key=lambda e: ((e.get("node") or {}).get("distance") or 0)):
        node = edge.get("node") or {}
        stop = node.get("stop") or {}
        name, mode = stop.get("name"), stop.get("vehicleMode") or "BUS"
        ref = stop.get("code") or stop.get("gtfsId")
        if not isinstance(name, str) or not isinstance(ref, str) or not isinstance(mode, str):
            continue
        group = groups.setdefault((name, mode), StopGroup(name[:hsl.MAX_TEXT], mode, distance=int(node.get("distance") or 0)))
        if ref not in group.refs:
            group.refs.append(ref)
        for pattern in stop.get("patterns") or []:
            short = ((pattern or {}).get("route") or {}).get("shortName")
            if isinstance(short, str):
                group.routes.add(short)
    return list(groups.values())


def nearby_stops(lat: float, lon: float, key: str, radius: int = STOPS_RADIUS_M) -> list[StopGroup]:
    data = hsl._post(NEARBY_QUERY, {"lat": lat, "lon": lon, "radius": radius}, key)
    return hsl._unexpected(lambda: group_stops(data))


def search_stops(name: str, key: str) -> list[StopGroup]:
    groups: dict[tuple[str, str], StopGroup] = {}
    for stop in hsl.search(name, key):
        ref = stop.get("code") or stop.get("gtfsId")
        sname, mode = stop.get("name"), stop.get("vehicleMode") or "BUS"
        if not isinstance(ref, str) or not isinstance(sname, str) or not isinstance(mode, str):
            continue
        group = groups.setdefault((sname, mode), StopGroup(sname[:hsl.MAX_TEXT], mode))
        if ref not in group.refs:
            group.refs.append(ref)
        for p in stop.get("patterns") or []:
            short = ((p or {}).get("route") or {}).get("shortName")
            if isinstance(short, str):
                group.routes.add(short)
    return list(groups.values())


# --- the file ----------------------------------------------------------------

@dataclass(frozen=True)
class Choice:
    """A widget the setup offers, and what it needs asked."""
    name: str          # its name in the file
    type: str
    label: str
    location: bool = False   # [location]: the weather, the sun
    digitransit: bool = False  # the key and the stops


CHOICES = (
    Choice("weather", "fmi_weather_now", "Current weather (FMI)", location=True),
    Choice("hours", "fmi_weather_hourly", "Hourly forecast (FMI)", location=True),
    Choice("stops", "hsl_stops", "HSL departures (needs a free Digitransit key)", digitransit=True),
    Choice("spot", "spot_prices", "Electricity spot prices"),
    Choice("sun", "sunrise_sunset", "Sunrise and sunset", location=True),
)
DEFAULT_CHOICES = "1 2 3"


@dataclass
class Answers:
    language: str = "fi"
    widgets: tuple[str, ...] = ()  # Choice names
    key: str = ""
    place: Place | None = None
    stops: list[StopGroup] = field(default_factory=list)


def _toml(value: str) -> str:
    # JSON's string escapes are TOML's basic string escapes.
    return json.dumps(value, ensure_ascii=False)


def grid(widgets: tuple[str, ...], stop_count: int) -> str:
    """The screen, 6 columns wide: a row of the weather, the hours and the sun,
    the stops side by side below (two rows, or one with the spot prices
    under them), the spot prices across the bottom."""
    rows = []
    top = [w for w in ("weather", "hours", "sun") if w in widgets]
    if top:
        width = {"weather": 2, "sun": 1}
        fill = "hours" if "hours" in top else top[0]
        spans = {w: width.get(w, 0) for w in top}
        spans[fill] = 6 - sum(v for w, v in spans.items() if w != fill)
        rows.append(" ".join(" ".join([w] * spans[w]) for w in top))
    if stop_count:
        names = [f"stops{i + 1}" for i in range(stop_count)]
        row = " ".join(" ".join([n] * (6 // stop_count)) for n in names)
        rows += [row] * (1 if top and "spot" in widgets else 2)
    if "spot" in widgets:
        rows.append(" ".join(["spot"] * 6))
    return "\n".join(rows)


def config_text(answers: Answers) -> str:
    """config.local.toml for these answers, with the example's wake schedule."""
    stops = answers.stops[:MAX_STOP_WIDGETS] if "stops" in answers.widgets else []
    widgets = tuple(w for w in answers.widgets if w != "stops")
    lines = [
        "# Written by `python -m glance setup` (install.sh). Edit freely: config.toml",
        "# documents every setting. Running the installer again keeps this file.",
        "",
        f"language = {_toml(answers.language)}",
        "",
    ]
    if answers.key:
        lines += ["[digitransit]", f"key = {_toml(answers.key)}", ""]
    if answers.place:
        lines += ["[location]", f"lat = {answers.place.lat:.4f}", f"lon = {answers.place.lon:.4f}", ""]
    lines += ["[screens.home]", f'grid = """\n{grid(widgets, len(stops))}\n"""', ""]
    types = {c.name: c.type for c in CHOICES}
    for name in widgets:
        lines += [f"[widgets.{name}]", f"type = {_toml(types[name])}", ""]
    shared = {g.name for g in stops if sum(1 for o in stops if o.name == g.name) > 1}
    for i, group in enumerate(stops, 1):
        lines += [f"[widgets.stops{i}]", 'type = "hsl_stops"']
        if group.name in shared:
            word = MODE_WORDS[answers.language].get(group.mode, group.mode.lower())
            lines.append(f"name = {_toml(f'{group.name}, {word}')}")
        codes = [r for r in group.refs if not hsl.is_gtfs_id(r)]
        ids = [r for r in group.refs if hsl.is_gtfs_id(r)]
        if codes:
            lines.append(f"codes = [{', '.join(_toml(c) for c in codes)}]")
        if ids:
            lines.append(f"ids = [{', '.join(_toml(i) for i in ids)}]")
        lines.append("")
    lines += [
        "[schedule]",
        "wake_interval_minutes = 5    # when no rule matches",
        "",
        "[[schedule.rules]]           # weekday mornings: every minute",
        'days = "weekdays"',
        'from = "07:00"',
        'to = "09:00"',
        "every = 1",
        "",
        "[[schedule.rules]]           # nights: every 15 minutes",
        'days = "all"',
        'from = "23:00"',
        'to = "06:00"',
        "every = 15",
        "",
    ]
    return "\n".join(lines)


def write_config(path: Path, text: str) -> None:
    """Mode 600 from the start: it holds the key."""
    tmp = path.with_name(path.name + ".tmp")
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        f.write(text)
    os.chmod(tmp, 0o600)
    if path.exists():
        os.replace(path, path.with_name(path.name + ".bak"))
    os.replace(tmp, path)


# --- the questions --------------------------------------------------------------

COORDINATES = re.compile(r"^\s*(-?\d{1,2}(?:\.\d+)?)\s*[,\s]\s*(-?\d{1,3}(?:\.\d+)?)\s*$")


def parse_coordinates(text: str) -> tuple[float, float] | None:
    m = COORDINATES.match(text)
    if not m:
        return None
    lat, lon = float(m[1]), float(m[2])
    return (lat, lon) if -90 <= lat <= 90 and -180 <= lon <= 180 else None


def parse_choice(text: str, count: int, most: int) -> list[int] | None:
    """'1 3' or '1,3' -> [0, 2]; None if it isn't such a list (or too long)."""
    parts = [p for p in re.split(r"[\s,]+", text.strip()) if p]
    if not parts or len(parts) > most or not all(p.isdigit() and 1 <= int(p) <= count for p in parts):
        return None
    picked = []
    for p in parts:
        if int(p) - 1 not in picked:
            picked.append(int(p) - 1)
    return picked


Ask = Callable[[str], str]
Say = Callable[[str], None]


def ask_widgets(ask: Ask, say: Say) -> tuple[str, ...]:
    say("Widgets on the screen:")
    for i, c in enumerate(CHOICES, 1):
        say(f"  {i}. {c.label}")
    while True:
        picked = parse_choice(ask(f"Which ones? [{DEFAULT_CHOICES}]: ") or DEFAULT_CHOICES, len(CHOICES), len(CHOICES))
        if picked:
            return tuple(c.name for i, c in enumerate(CHOICES) if i in picked)
        say("  Numbers from the list, e.g. \"1 2 3\".")


def ask_key(secret: Ask, say: Say) -> str:
    while True:
        key = secret(f"Digitransit API key (free, from {KEY_URL}): ").strip()
        if not key:
            continue
        try:
            find_places("Pasila", key)
            return key
        except hsl.HSLError as e:
            say(f"  That didn't work: {e}. Try again.")


def ask_place(ask: Ask, say: Say, key: str) -> Place:
    """With a key, an address is looked up; without one, coordinates only."""
    question = ("Home address, for the weather and the sun (or \"lat, lon\"): " if key else
                "Home coordinates, for the weather and the sun, as \"lat, lon\" (e.g. 60.1987, 24.9327): ")
    while True:
        text = ask(question).strip()
        if not text:
            continue
        coords = parse_coordinates(text)
        if coords:
            return Place(text, *coords)
        if not key:
            say("  Two numbers, e.g. \"60.1987, 24.9327\" (a map site shows them for a point you click).")
            continue
        try:
            found = find_places(text, key)
        except hsl.HSLError as e:
            say(f"  The search failed: {e}")
            continue
        if not found:
            say("  Nothing found; try with the town, e.g. \"Ratapihantie 6, Helsinki\".")
            continue
        for i, p in enumerate(found, 1):
            say(f"  {i}. {p.label}")
        choice = parse_choice(ask("Which one? [1]: ") or "1", len(found), 1)
        if choice:
            return found[choice[0]]


def ask_stops(ask: Ask, say: Say, key: str, place: Place | None) -> list[StopGroup]:
    groups: list[StopGroup] = []
    heading = ""
    if place:
        try:
            groups = nearby_stops(place.lat, place.lon, key)
            heading = f"Stops within {STOPS_RADIUS_M} m, nearest first:"
        except hsl.HSLError as e:
            say(f"  Couldn't list the nearby stops: {e}")
    while True:
        if groups:
            say(heading or "Stops found:")
            for i, g in enumerate(groups, 1):
                say(f"  {i:2}. {g.describe()}")
            text = ask(f"Pick up to {MAX_STOP_WIDGETS} by number (e.g. \"1 3\"), or \"/name\" to search by name: ").strip()
        else:
            text = "/" + ask("Search stops by name (e.g. \"Pasila\"): ").strip()
        if text.startswith("/"):
            if not text[1:].strip():
                continue
            try:
                groups, heading = search_stops(text[1:].strip(), key), ""
            except hsl.HSLError as e:
                say(f"  The search failed: {e}")
                continue
            if not groups:
                say("  No stops by that name.")
            continue
        picked = parse_choice(text, len(groups), MAX_STOP_WIDGETS)
        if picked is None:
            say(f"  Numbers from the list, at most {MAX_STOP_WIDGETS}.")
            continue
        return [groups[i] for i in picked]


def run(path: Path, ask: Ask, secret: Ask, say: Say) -> None:
    say("Glance setup: the server's settings, written to " + str(path))
    a = Answers()
    a.language = ""
    while a.language not in ("fi", "en"):
        a.language = ask("Language on the screen, fi or en [fi]: ").strip().lower() or "fi"
    a.widgets = ask_widgets(ask, say)
    chosen = [c for c in CHOICES if c.name in a.widgets]
    if any(c.digitransit for c in chosen):
        a.key = ask_key(secret, say)
    if any(c.location for c in chosen):
        a.place = ask_place(ask, say, a.key)
    if "stops" in a.widgets:
        a.stops = ask_stops(ask, say, a.key, a.place)
    write_config(path, config_text(a))
    say(f"Wrote {path}. config.toml in the same folder documents what else can be set.")


def main(path: Path, reconfigure: bool) -> None:
    if path.exists() and not reconfigure:
        print(f"Keeping {path} as it is (--reconfigure asks everything again).")
        return
    try:
        run(path, input, getpass.getpass, print)
    except (EOFError, KeyboardInterrupt):
        raise SystemExit("\nSetup stopped; nothing was written.")
