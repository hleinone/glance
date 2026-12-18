"""The device's battery level, as it reports it with each image request.

The device sends its battery voltage (`?battery_mv=3950`), not a percentage,
so the conversion lives here and can be tuned without reflashing.

Calibration: a full battery reads below the curve's 4.20 V on a real device
(the cell settles after charging, and the ESP32's ADC through a halving
divider reads a few tens of mV low), so readings are shifted by the difference
between the curve's full and what this device reads when full. That reading is
learned from the device's own charges (`FullLearner`), unless the config sets
it (`[battery] full_mv`); until a charge has been seen, the reTerminal the
curve was measured on stands in (`BASELINE_FULL_MV`).

Every report is appended to a CSV log (time, mV), from which the curve below
was fitted; the last line also restores the level after a restart.
"""

from __future__ import annotations

import logging
import statistics
import threading
from datetime import datetime, timedelta
from pathlib import Path

log = logging.getLogger(__name__)

# Measured on the reTerminal E1001 (2026-12-18), from cache/battery.csv over a
# full discharge: the percentage is the share of its wakes still to come when
# the reading (a running median of 61) first fell to that voltage. A wake cost
# about the same on busy and quiet days, so wakes stand in for charge. Its
# readings were shifted by 80 mV so that full (BASELINE_FULL_MV) is this
# curve's 4200. The low end holds more than a generic LiPo curve's: 15 % is
# left at 3585 on this curve, and 0 is where the device stopped waking.
_CURVE = [
    (4200, 100), (4140, 95), (4095, 90), (4070, 85), (4035, 80), (3980, 75),
    (3970, 70), (3950, 65), (3935, 60), (3900, 55), (3850, 50), (3785, 45),
    (3735, 40), (3705, 35), (3675, 30), (3650, 25), (3620, 20), (3585, 15),
    (3525, 10), (3470, 5), (3380, 0),
]

LOW_PERCENT = 15  # at or below: warning badge in the status bar
PLAUSIBLE_MV = range(2500, 5001)  # anything else is a bad reading
MAX_AGE = timedelta(hours=2)  # older reports aren't shown
LOG_MIN_INTERVAL = timedelta(seconds=30)  # between lines in the CSV log

CURVE_FULL_MV = _CURVE[0][0]
# What the reTerminal the curve was measured on read when full (settled after
# its charges, as FullLearner finds it).
BASELINE_FULL_MV = 4120


def percent(mv: int, full_mv: int = CURVE_FULL_MV) -> int:
    """Battery percentage for a voltage, interpolated on the measured curve.

    full_mv: what this device reads for a full battery; the reading is shifted
    so that it maps to the curve's 100 %.
    """
    mv += CURVE_FULL_MV - full_mv
    if mv >= _CURVE[0][0]:
        return 100
    for (hi_mv, hi_pct), (lo_mv, lo_pct) in zip(_CURVE, _CURVE[1:]):
        if mv >= lo_mv:
            return round(lo_pct + (hi_pct - lo_pct) * (mv - lo_mv) / (hi_mv - lo_mv))
    return 0


class FullLearner:
    """Learns what the device reads when full from its readings, in order.

    A charge shows as a reading CHARGE_RISE_MV or more above the one before.
    While on USB the reading stays high (a charging cell); taken off, it falls
    UNPLUG_DROP_MV or more below the highest. The full reading is the median
    of the readings SETTLE_FROM to SETTLE_TO after that, once it has settled.

    A partial charge settles lower: one more than MAX_STEP_DOWN_MV below the
    current full reading is ignored, so only charges to full count, while a
    cell that slowly reads less still moves it. Values outside FULL_RANGE
    (far from any reTerminal, or false reports) are ignored too.
    """

    CHARGE_RISE_MV = 60
    UNPLUG_DROP_MV = 25
    SETTLE_FROM = timedelta(minutes=30)
    SETTLE_TO = timedelta(hours=2)
    MIN_READINGS = 5
    MAX_STEP_DOWN_MV = 40
    FULL_RANGE = range(BASELINE_FULL_MV - 150, BASELINE_FULL_MV + 151)

    def __init__(self, full_mv: int | None = None) -> None:
        self.full_mv = full_mv  # learned so far, or None
        self._previous: int | None = None
        self._peak: int | None = None  # highest since a charge began, while it is followed
        self._unplugged: datetime | None = None
        self._settled: list[int] = []

    def feed(self, at: datetime, mv: int) -> bool:
        """Take the next reading; True if it changed the full reading."""
        previous, self._previous = self._previous, mv
        if previous is not None and mv - previous >= self.CHARGE_RISE_MV:
            self._peak, self._unplugged, self._settled = mv, None, []
            return False
        if self._peak is None:
            return False
        if self._unplugged is None:
            if mv > self._peak:
                self._peak = mv
            elif self._peak - mv >= self.UNPLUG_DROP_MV:
                self._unplugged = at
            return False
        age = at - self._unplugged
        if age < self.SETTLE_FROM:
            return False
        if age <= self.SETTLE_TO:
            self._settled.append(mv)
            return False
        self._peak = None
        if len(self._settled) < self.MIN_READINGS:
            return False
        full = round(statistics.median(self._settled))
        current = self.full_mv if self.full_mv is not None else BASELINE_FULL_MV
        if full not in self.FULL_RANGE or full < current - self.MAX_STEP_DOWN_MV or full == self.full_mv:
            return False
        self.full_mv = full
        return True


class Battery:
    """The latest report from the device (thread-safe), optionally logged to CSV.

    full_mv: what this device reads when full, from the config; None to learn
    it from the device's charges, kept in learned_path (by default beside the
    log). With no learned value yet, the whole log is read once to find one.
    """

    def __init__(self, full_mv: int | None = None, log_path: Path | None = None,
                 learned_path: Path | None = None) -> None:
        self._lock = threading.Lock()
        self._report: tuple[int, datetime] | None = None
        self._logged_at: datetime | None = None
        self.fixed_full_mv = full_mv
        self.log_path = log_path
        self.learned_path = learned_path or (log_path.with_name("battery-full.txt") if log_path else None)
        self._learner = FullLearner()
        if log_path:
            self._report = _last_logged(log_path)
        if full_mv is None and self.learned_path:
            self._learner.full_mv = _read_learned(self.learned_path)
            if self._learner.full_mv is None and log_path and _learn_from_log(self._learner, log_path):
                self._save_learned()

    @property
    def full_mv(self) -> int:
        """What this device reads when full: as configured, learned, or the baseline."""
        if self.fixed_full_mv is not None:
            return self.fixed_full_mv
        learned = self._learner.full_mv
        return learned if learned is not None else BASELINE_FULL_MV

    def _save_learned(self) -> None:
        if not self.learned_path:
            return
        try:
            self.learned_path.parent.mkdir(parents=True, exist_ok=True)
            self.learned_path.write_text(f"{self._learner.full_mv}\n")
        except OSError as e:
            log.warning("could not save the learned full battery reading: %s", e)

    def report(self, mv_text: str | None, at: datetime) -> None:
        """Record a `battery_mv` query value; ignores missing or implausible ones."""
        try:
            mv = int(mv_text or "")
        except ValueError:
            return
        if mv in PLAUSIBLE_MV:
            with self._lock:
                self._report = (mv, at)
                # The device reports at most once a minute (plus button
                # presses). Anything faster isn't the device, and must not be
                # able to fill the disk: such reports aren't logged.
                if self._logged_at and abs(at - self._logged_at) < LOG_MIN_INTERVAL:
                    return
                self._logged_at = at
                if self._learner.feed(at, mv):
                    log.info("battery reads %d mV when full (learned from a charge)", self._learner.full_mv)
                    if self.fixed_full_mv is None:
                        self._save_learned()
                if self.log_path:
                    try:
                        self.log_path.parent.mkdir(parents=True, exist_ok=True)
                        new = not self.log_path.exists()
                        with open(self.log_path, "a") as f:
                            if new:
                                f.write("time,mv\n")
                            f.write(f"{at.isoformat(timespec='seconds')},{mv}\n")
                    except OSError as e:
                        log.warning("could not log battery reading: %s", e)

    def level(self, now: datetime) -> int | None:
        """Percentage from a recent report, or None if there is none."""
        with self._lock:
            report = self._report
            full_mv = self.full_mv
        if report is None or now - report[1] > MAX_AGE:
            return None
        return percent(report[0], full_mv)


def _last_logged(path: Path) -> tuple[int, datetime] | None:
    """The last (mV, time) in the log, if any."""
    try:
        with open(path, "rb") as f:
            f.seek(0, 2)
            f.seek(max(0, f.tell() - 200))
            last = f.read().decode("utf-8", "replace").strip().splitlines()[-1]
        time_text, mv_text = last.split(",")
        return int(mv_text), datetime.fromisoformat(time_text)
    except (OSError, ValueError, IndexError):
        return None


def _read_learned(path: Path) -> int | None:
    """A learned full reading saved earlier, if there is a plausible one."""
    try:
        mv = int(path.read_text().strip())
    except (OSError, ValueError):
        return None
    return mv if mv in FullLearner.FULL_RANGE else None


def _learn_from_log(learner: FullLearner, path: Path) -> bool:
    """Feed the whole log to the learner; True if it learned a full reading."""
    learned = False
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            for line in f:
                try:
                    time_text, mv_text = line.strip().split(",")
                    at, mv = datetime.fromisoformat(time_text), int(mv_text)
                except ValueError:
                    continue  # the header, or a damaged line
                if mv in PLAUSIBLE_MV and at.tzinfo is not None:  # as the server writes it
                    learned |= learner.feed(at, mv)
    except OSError as e:
        log.warning("could not read the battery log: %s", e)
    return learned
