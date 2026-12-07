"""Runs schedules on the bridge: a scene on at one time, lights off at another.

A schedule:
    {"name", "enabled", "scene_id",
     "start": {"type": "clock", "time": "18:00"} | {"type": "sunset"|"sunrise", "offset": minutes},
     "end":   same shape, or null to leave the lights on,
     "days":  [0..6] with Monday = 0 (empty = every day),
     "from":  "MM-DD" or null, "to": "MM-DD" or null,   # yearly window, may wrap New Year
     "brightness": 1-100 or null}
"""
from __future__ import annotations

import asyncio
import datetime as dt
import logging

log = logging.getLogger("s4bridge.scheduler")
TICK_SECONDS = 20


def sun_time(kind: str, day: dt.date, latitude: float, longitude: float) -> dt.datetime | None:
    from astral import Observer
    from astral.sun import sun

    tz = dt.datetime.now().astimezone().tzinfo
    try:
        return sun(Observer(latitude, longitude), date=day, tzinfo=tz)[kind].replace(tzinfo=None)
    except ValueError:  # polar day/night
        return None


def resolve(spec: dict | None, day: dt.date, settings: dict) -> dt.datetime | None:
    if not spec:
        return None
    if spec.get("type") == "clock":
        hour, minute = (int(part) for part in spec["time"].split(":")[:2])
        return dt.datetime.combine(day, dt.time(hour, minute))
    if spec.get("type") in ("sunset", "sunrise"):
        lat, lon = settings.get("latitude"), settings.get("longitude")
        if lat is None or lon is None:
            return None
        base = sun_time(spec["type"], day, float(lat), float(lon))
        return base + dt.timedelta(minutes=int(spec.get("offset") or 0)) if base else None
    return None


def in_window(day: dt.date, start: str | None, end: str | None) -> bool:
    if not start or not end:
        return True
    key = (day.month, day.day)
    a = tuple(int(x) for x in start.split("-"))
    b = tuple(int(x) for x in end.split("-"))
    return a <= key <= b if a <= b else key >= a or key <= b


def events(schedule: dict, day: dt.date, settings: dict) -> list[tuple[dt.datetime, str]]:
    """Start/end moments of the run that begins on `day`."""
    days = schedule.get("days") or []
    if days and day.weekday() not in days:
        return []
    if not in_window(day, schedule.get("from"), schedule.get("to")):
        return []
    start = resolve(schedule.get("start"), day, settings)
    if start is None:
        return []
    out = [(start, "start")]
    end = resolve(schedule.get("end"), day, settings)
    if end is not None:
        if end <= start:
            end = resolve(schedule.get("end"), day + dt.timedelta(days=1), settings) or end + dt.timedelta(days=1)
        out.append((end, "end"))
    return out


def due(schedules: list[dict], settings: dict, after: dt.datetime, until: dt.datetime):
    """(moment, schedule, kind) for everything in (after, until], oldest first."""
    hits = []
    for schedule in schedules:
        if not schedule.get("enabled", True):
            continue
        for offset in (1, 0):
            day = until.date() - dt.timedelta(days=offset)
            for moment, kind in events(schedule, day, settings):
                if after < moment <= until:
                    hits.append((moment, schedule, kind))
    return sorted(hits, key=lambda hit: hit[0])


def next_events(schedule: dict, settings: dict, now: dt.datetime) -> dict:
    upcoming = {}
    for offset in range(-1, 8):
        for moment, kind in events(schedule, now.date() + dt.timedelta(days=offset), settings):
            if moment > now and kind not in upcoming:
                upcoming[kind] = moment.isoformat(timespec="minutes")
    return upcoming


class Scheduler:
    def __init__(self, store, apply_scene, turn_off) -> None:
        self.store = store
        self.apply_scene = apply_scene
        self.turn_off = turn_off
        self.task: asyncio.Task | None = None
        self.log: list[dict] = []

    def start(self) -> None:
        self.task = asyncio.create_task(self._run())

    async def stop(self) -> None:
        if self.task:
            self.task.cancel()
            try:
                await self.task
            except asyncio.CancelledError:
                pass

    async def _run(self) -> None:
        last = dt.datetime.now()
        while True:
            await asyncio.sleep(TICK_SECONDS)
            now = dt.datetime.now()
            # After a long sleep (suspended machine) do not replay a whole day.
            window_start = max(last, now - dt.timedelta(minutes=10))
            for moment, schedule, kind in due(
                self.store.items("schedules"), self.store.data["settings"], window_start, now
            ):
                await self._fire(schedule, kind)
            last = now

    async def _fire(self, schedule: dict, kind: str) -> None:
        entry = {"at": dt.datetime.now().isoformat(timespec="seconds"),
                 "schedule": schedule.get("name"), "kind": kind, "ok": True}
        try:
            if kind == "start":
                await self.apply_scene(schedule["scene_id"], schedule.get("brightness"))
            else:
                await self.turn_off()
        except Exception as exc:
            entry.update(ok=False, error=str(exc))
            log.warning("schedule %s %s failed: %s", schedule.get("name"), kind, exc)
        self.log = (self.log + [entry])[-30:]
