"""`python -m glance setup`: the questions follow the widgets chosen, and
every file it can write loads (sizes included) and draws."""

import io
import itertools
import json
import os
import shutil
import stat
import tempfile
import unittest
import urllib.error
from pathlib import Path
from unittest import mock

from glance import config, render, setup
from glance.__main__ import scene
from glance.sources import Sources
from test_glance import isolated_config

ROOT = Path(__file__).resolve().parent.parent

GEOCODING = {"features": [
    {"geometry": {"coordinates": [24.9327, 60.1987]}, "properties": {"label": "Ratapihantie 6, Helsinki"}},
    {"geometry": {"coordinates": [25.0, 60.3]}, "properties": {"label": "Ratapihantie 6, Vantaa"}},
]}

NEARBY = {"data": {"stopsByRadius": {"edges": [
    {"node": {"distance": 180, "stop": {"gtfsId": "HSL:1", "code": "H0664", "name": "Pasilan asema",
                                         "vehicleMode": "TRAM", "patterns": [{"route": {"shortName": "9"}}]}}},
    {"node": {"distance": 120, "stop": {"gtfsId": "HSL:2", "code": "H0665", "name": "Pasilan asema",
                                         "vehicleMode": "TRAM", "patterns": [{"route": {"shortName": "7"}}]}}},
    {"node": {"distance": 150, "stop": {"gtfsId": "HSL:3", "code": "H2100", "name": "Pasilan asema",
                                         "vehicleMode": "BUS", "patterns": [{"route": {"shortName": "59"}}]}}},
    {"node": {"distance": 300, "stop": {"gtfsId": "HSL:4", "code": None, "name": "Pasila",
                                         "vehicleMode": "RAIL", "patterns": []}}},
    {"node": {"distance": 310, "stop": {"name": 5}}},  # not a stop: left out
]}}}


def answers(req, timeout):
    url = req.full_url
    if "/geocoding/" in url:
        return io.BytesIO(json.dumps(GEOCODING).encode())
    if "stopsByRadius" in req.data.decode():
        return io.BytesIO(json.dumps(NEARBY).encode())
    raise AssertionError(f"unexpected request {url}")


def scripted(*replies):
    """An `ask` that gives these replies in turn, and fails the test past them."""
    it = iter(replies)

    def ask(prompt):
        try:
            return next(it)
        except StopIteration:
            raise AssertionError(f"asked more than expected: {prompt!r}") from None
    return ask


def load(test: unittest.TestCase, text: str) -> config.Config:
    """The file as config.local.toml beside the real config.toml."""
    folder = Path(test.enterContext(tempfile.TemporaryDirectory()))
    shutil.copy(ROOT / "config.toml", folder / "config.toml")
    (folder / "config.local.toml").write_text(text, encoding="utf-8")
    with mock.patch.dict(os.environ, {}, clear=True):
        return config.load(folder / "config.toml")


class GroupTest(unittest.TestCase):
    def test_platforms_merge_nearest_first(self):
        groups = setup.group_stops(NEARBY["data"])
        self.assertEqual([(g.name, g.mode, g.refs, g.distance) for g in groups], [
            ("Pasilan asema", "TRAM", ["H0665", "H0664"], 120),
            ("Pasilan asema", "BUS", ["H2100"], 150),
            ("Pasila", "RAIL", ["HSL:4"], 300),
        ])
        self.assertEqual(groups[0].routes, {"7", "9"})

    def test_choices_and_coordinates(self):
        self.assertEqual(setup.parse_choice("1 3,3", 4, 3), [0, 2])
        self.assertIsNone(setup.parse_choice("1 5", 4, 3))
        self.assertIsNone(setup.parse_choice("1 2 3 4", 4, 3))
        self.assertIsNone(setup.parse_choice("x", 4, 3))
        self.assertEqual(setup.parse_coordinates("60.1987, 24.9327"), (60.1987, 24.9327))
        self.assertEqual(setup.parse_coordinates("-33.9 18.4"), (-33.9, 18.4))
        self.assertIsNone(setup.parse_coordinates("Pasila"))
        self.assertIsNone(setup.parse_coordinates("95, 24"))


class FileTest(unittest.TestCase):
    def test_every_choice_of_widgets_loads_and_draws(self):
        groups = setup.group_stops(NEARBY["data"])
        names = [c.name for c in setup.CHOICES]
        for n in range(1, len(names) + 1):
            for widgets in itertools.combinations(names, n):
                for count in (range(1, 4) if "stops" in widgets else [0]):
                    with self.subTest(widgets=widgets, stops=count):
                        a = setup.Answers("en", widgets, "key" if count else "",
                                          setup.Place("x", 60.2, 24.9), groups[:count])
                        cfg = load(self, setup.config_text(a))
                        self.assertEqual(len(cfg.widgets), len(widgets) - (1 if count else 0) + count)
                        cfg = isolated_config(self, **{k: getattr(cfg, k) for k in ("widgets", "screens", "decks", "wake_schedule")})
                        sc = scene(cfg, Sources.make(cfg))
                        render.render(cfg, sc, None, cfg.deck_at(sc.now))

    def test_names_quoted_and_shared_names_told_apart(self):
        groups = setup.group_stops(NEARBY["data"])
        groups[0].name = groups[1].name = 'Asema "A"'
        a = setup.Answers("fi", ("stops",), 'k"ey', None, groups[:3])
        cfg = load(self, setup.config_text(a))
        self.assertEqual(cfg.source_settings.transit.key, 'k"ey')
        self.assertEqual(cfg.widgets["stops1"].name, 'Asema "A", ratikat')
        self.assertEqual(cfg.widgets["stops2"].name, 'Asema "A", bussit')
        self.assertEqual(cfg.widgets["stops3"].name, "")
        self.assertEqual(cfg.widgets["stops1"].ids, ("H0665", "H0664"))
        self.assertEqual(cfg.widgets["stops3"].ids, ("HSL:4",))

    def test_written_for_the_owner_only_and_the_old_one_kept(self):
        folder = Path(self.enterContext(tempfile.TemporaryDirectory()))
        path = folder / "config.local.toml"
        path.write_text("old")
        setup.write_config(path, "new")
        self.assertEqual(path.read_text(), "new")
        self.assertEqual((folder / "config.local.toml.bak").read_text(), "old")
        self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o600)


class QuestionsTest(unittest.TestCase):
    def setUp(self):
        self.folder = Path(self.enterContext(tempfile.TemporaryDirectory()))
        shutil.copy(ROOT / "config.toml", self.folder / "config.toml")
        self.path = self.folder / "config.local.toml"
        self.said = []

    def test_no_key_or_place_asked_for_spot_prices_alone(self):
        with mock.patch("glance.upstream._open", side_effect=AssertionError("no fetch expected")):
            setup.run(self.path, scripted("en", "4"), scripted(), self.said.append)
        text = self.path.read_text()
        self.assertNotIn("[digitransit]", text)
        self.assertNotIn("[location]", text)
        cfg = load(self, text)
        self.assertEqual(list(cfg.widgets), ["spot"])

    def test_weather_without_departures_asks_coordinates(self):
        with mock.patch("glance.upstream._open", side_effect=AssertionError("no fetch expected")):
            setup.run(self.path, scripted("", "1 2 5", "Pasila", "60.1987, 24.9327"), scripted(), self.said.append)
        cfg = load(self, self.path.read_text())
        self.assertEqual((cfg.lat, cfg.lon, cfg.language), (60.1987, 24.9327, "fi"))
        self.assertIsNone(cfg.source_settings.transit.key)
        self.assertTrue(any("Two numbers" in s for s in self.said))

    def test_departures_ask_key_address_and_stops(self):
        with mock.patch("glance.upstream._open", side_effect=answers):
            setup.run(self.path, scripted("en", "", "Ratapihantie 6", "2", "9", "1 2"),
                      scripted("", "the-key"), self.said.append)
        cfg = load(self, self.path.read_text())
        self.assertEqual(cfg.source_settings.transit.key, "the-key")
        self.assertEqual((cfg.lat, cfg.lon), (60.3, 25.0))
        self.assertEqual([w.ids for n, w in cfg.widgets.items() if n.startswith("stops")],
                         [("H0665", "H0664"), ("H2100",)])

    def test_a_key_refused_is_asked_again(self):
        refused = urllib.error.HTTPError("https://api.digitransit.fi/", 401, "Unauthorized", {}, io.BytesIO(b""))
        with mock.patch("glance.upstream._open", side_effect=[refused, io.BytesIO(json.dumps(GEOCODING).encode())]):
            self.assertEqual(setup.ask_key(scripted("bad", "good"), self.said.append), "good")
        self.assertTrue(any("check the Digitransit key" in s for s in self.said))

    def test_an_existing_file_is_kept(self):
        self.path.write_text("mine")
        with mock.patch("builtins.input", side_effect=AssertionError("nothing to ask")), \
                mock.patch("builtins.print"):
            setup.main(self.path, reconfigure=False)
        self.assertEqual(self.path.read_text(), "mine")

    def test_stopped_setup_writes_nothing(self):
        with mock.patch("builtins.input", side_effect=EOFError), mock.patch("builtins.print"), \
                self.assertRaises(SystemExit):
            setup.main(self.path, reconfigure=True)
        self.assertFalse(self.path.exists())


if __name__ == "__main__":
    unittest.main()
