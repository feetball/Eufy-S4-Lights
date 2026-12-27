"""HTTP API and web UI."""
from __future__ import annotations

import datetime as dt
import json
import re
from pathlib import Path

from aiohttp import web

from . import __version__, protocol as p
from . import scan as sc
from . import motion, wled
from .light import BaseLight, LightError
from .scheduler import Scheduler, next_events
from .store import Store

WEB_DIR = Path(__file__).parent / "web"
PRESETS = json.loads((Path(__file__).parent / "presets_e22.json").read_text(encoding="utf-8"))


class BadRequest(Exception):
    pass


def clean_lights(value) -> list[list[int]]:
    if not isinstance(value, list) or not value or len(value) > 200:
        raise BadRequest("lights must be a list of 1 to 200 colours")
    out = []
    for color in value:
        if not isinstance(color, list) or len(color) != 5:
            raise BadRequest("each light is [red, green, blue, warm, cool]")
        try:
            channels = [int(c) for c in color]
        except (TypeError, ValueError) as exc:
            raise BadRequest("colour channels must be numbers") from exc
        if any(not 0 <= c <= 255 for c in channels):
            raise BadRequest("colour channels must be 0 to 255")
        out.append(channels)
    return out


def clean_scene(body: dict) -> dict:
    name = str(body.get("name") or "").strip()[:60]
    if not name:
        raise BadRequest("the scene needs a name")
    brightness = body.get("brightness")
    if brightness is not None:
        brightness = max(1, min(100, int(brightness)))
    if body.get("kind") == "preset":
        if body.get("preset") not in PRESETS:
            raise BadRequest("unknown preset")
        return {"name": name, "kind": "preset", "preset": body["preset"], "brightness": brightness}
    effect = body.get("effect", "static")
    if effect not in motion.MOTIONS:
        raise BadRequest("unknown effect")
    return {
        "name": name,
        "kind": "paint",
        "lights": clean_lights(body.get("lights")),
        "effect": effect,
        "speed": max(1, min(p.MAX_SPEED, int(body.get("speed", 5)))),
        "brightness": brightness,
    }


def clean_time(spec, required: bool):
    if spec in (None, "", {}):
        if required:
            raise BadRequest("the schedule needs a start time")
        return None
    kind = spec.get("type")
    if kind == "clock":
        try:
            hour, minute = (int(x) for x in str(spec.get("time")).split(":")[:2])
        except ValueError as exc:
            raise BadRequest("clock times look like 18:30") from exc
        if not (0 <= hour < 24 and 0 <= minute < 60):
            raise BadRequest("clock times look like 18:30")
        return {"type": "clock", "time": f"{hour:02d}:{minute:02d}"}
    if kind in ("sunset", "sunrise"):
        return {"type": kind, "offset": max(-720, min(720, int(spec.get("offset") or 0)))}
    raise BadRequest("times are clock, sunset or sunrise")


def clean_day(value):
    if not value:
        return None
    try:
        month, day = (int(x) for x in str(value).split("-"))
        dt.date(2024, month, day)
    except ValueError as exc:
        raise BadRequest("dates look like 12-25 (month-day)") from exc
    return f"{month:02d}-{day:02d}"


def clean_schedule(body: dict, store: Store) -> dict:
    name = str(body.get("name") or "").strip()[:60]
    if not name:
        raise BadRequest("the schedule needs a name")
    if not store.get("scenes", str(body.get("scene_id"))):
        raise BadRequest("pick a saved scene for the schedule")
    brightness = body.get("brightness")
    return {
        "name": name,
        "enabled": bool(body.get("enabled", True)),
        "scene_id": body["scene_id"],
        "start": clean_time(body.get("start"), True),
        "end": clean_time(body.get("end"), False),
        "days": sorted({int(d) for d in body.get("days") or [] if 0 <= int(d) <= 6}),
        "from": clean_day(body.get("from")),
        "to": clean_day(body.get("to")),
        "brightness": max(1, min(100, int(brightness))) if brightness else None,
    }


def build_app(light: BaseLight, store: Store) -> web.Application:
    async def apply_scene(scene_id: str, brightness: int | None = None) -> None:
        scene = store.get("scenes", scene_id)
        if scene is None:
            raise LightError("That scene no longer exists.")
        level = brightness or scene.get("brightness")
        if scene["kind"] == "preset":
            preset = PRESETS[scene["preset"]]
            await light.raw(int(preset["opcode"], 16), bytes.fromhex(preset["tail"]), level)
        else:
            await light.paint(
                scene["lights"], scene["effect"], scene["speed"],
                store.data["settings"]["palette_limit"], level,
            )

    async def turn_off() -> None:
        await light.set_power(False)

    scheduler = Scheduler(store, apply_scene, turn_off)

    @web.middleware
    async def errors(request, handler):
        try:
            return await handler(request)
        except BadRequest as exc:
            return web.json_response({"error": str(exc)}, status=400)
        except (p.ProtocolError, json.JSONDecodeError, KeyError, TypeError, ValueError) as exc:
            return web.json_response({"error": f"Bad request: {exc}"}, status=400)
        except LightError as exc:
            return web.json_response({"error": str(exc)}, status=502)

    def state_payload() -> dict:
        return {**light.snapshot(), "version": __version__,
                "effects": list(motion.MOTIONS), "schedule_log": scheduler.log}

    async def index(_request):
        return web.FileResponse(WEB_DIR / "index.html")

    async def get_state(_request):
        return web.json_response(state_payload())

    async def post_refresh(_request):
        await light.refresh()
        return web.json_response(state_payload())

    async def post_power(request):
        await light.set_power(bool((await request.json())["on"]))
        return web.json_response(state_payload())

    async def post_brightness(request):
        await light.set_brightness(int((await request.json())["value"]))
        return web.json_response(state_payload())

    async def post_paint(request):
        body = await request.json()
        effect = body.get("effect", "static")
        if effect not in motion.MOTIONS:
            raise BadRequest("unknown effect")
        await light.paint(
            clean_lights(body.get("lights")), effect, int(body.get("speed", 5)),
            store.data["settings"]["palette_limit"],
        )
        return web.json_response(state_payload())

    async def get_wled(_request):
        return web.json_response(wled.catalog())

    async def post_wled_render(request):
        # Lays the effect out for this strip. Nothing is sent to the lights:
        # the page shows the result and paints it like any other layout.
        body = await request.json()
        try:
            size = body.get("size")
            out = wled.render(
                str(body.get("effect")), int(light.snapshot().get("segments") or 144), body.get("colors"),
                body.get("palette") or None, None if size is None else int(size), int(body.get("seed") or 0),
                store.data["settings"]["palette_limit"],
            )
        except (ValueError, TypeError) as exc:
            raise BadRequest(str(exc)) from exc
        return web.json_response(out)

    async def get_presets(_request):
        return web.json_response(sorted(PRESETS))

    async def post_preset(request):
        name = (await request.json()).get("name")
        if name not in PRESETS:
            raise BadRequest("unknown preset")
        preset = PRESETS[name]
        await light.raw(int(preset["opcode"], 16), bytes.fromhex(preset["tail"]))
        return web.json_response(state_payload())

    # scenes --------------------------------------------------------------
    async def get_scenes(_request):
        return web.json_response(store.items("scenes"))

    async def post_scene(request):
        return web.json_response(store.add("scenes", clean_scene(await request.json())))

    async def put_scene(request):
        item = store.replace("scenes", request.match_info["id"], clean_scene(await request.json()))
        if item is None:
            raise web.HTTPNotFound()
        return web.json_response(item)

    async def delete_scene(request):
        scene_id = request.match_info["id"]
        used = [s["name"] for s in store.items("schedules") if s["scene_id"] == scene_id]
        if used:
            raise BadRequest(f"Used by schedule “{used[0]}”. Delete or change that schedule first.")
        store.remove("scenes", scene_id)
        return web.json_response({"ok": True})

    async def post_scene_apply(request):
        await apply_scene(request.match_info["id"])
        return web.json_response(state_payload())

    # schedules -----------------------------------------------------------
    def with_next(schedule: dict) -> dict:
        return {**schedule, "next": next_events(schedule, store.data["settings"], dt.datetime.now())}

    async def get_schedules(_request):
        return web.json_response([with_next(s) for s in store.items("schedules")])

    async def post_schedule(request):
        item = store.add("schedules", clean_schedule(await request.json(), store))
        return web.json_response(with_next(item))

    async def put_schedule(request):
        item = store.replace(
            "schedules", request.match_info["id"], clean_schedule(await request.json(), store)
        )
        if item is None:
            raise web.HTTPNotFound()
        return web.json_response(with_next(item))

    async def delete_schedule(request):
        store.remove("schedules", request.match_info["id"])
        return web.json_response({"ok": True})

    # bluetooth -----------------------------------------------------------
    def target() -> dict:
        return {"name": light.want_name, "address": light.want_address,
                "saved": store.data["settings"].get("target") is not None}

    async def post_connect(_request):
        await light.reconnect()
        return web.json_response(state_payload())

    async def post_disconnect(_request):
        await light.disconnect()
        return web.json_response(state_payload())

    async def post_forget(_request):
        removed = await light.forget()
        return web.json_response({**state_payload(), "removed": removed})

    async def post_reset_adapter(_request):
        await light.reset_adapter()
        info = sc.MOCK_ADAPTERS if light.mock else await sc.adapters()
        return web.json_response({**state_payload(), **info})

    async def put_target(request):
        body = await request.json()
        if body.get("default"):
            store.data["settings"]["target"] = None
            name, address = light.default_target
        else:
            name = str(body.get("name") or "").strip()[:40] or None
            address = str(body.get("address") or "").strip().upper() or None
            if address and not re.fullmatch(r"[0-9A-F]{2}(:[0-9A-F]{2}){5}", address):
                raise BadRequest("addresses look like F4:9D:8A:F9:D8:2F")
            if not (name or address):
                raise BadRequest("give a controller name or address")
            store.data["settings"]["target"] = {"name": name, "address": address}
        store.save()
        await light.set_target(name, address)
        return web.json_response({**state_payload(), "target": target()})

    async def get_bluetooth(_request):
        info = sc.MOCK_ADAPTERS if light.mock else await sc.adapters()
        return web.json_response({**info, "target": target()})

    async def post_scan(request):
        body = await request.json() if request.can_read_body else {}
        result = await light.scan(sc.clamp_seconds(body.get("seconds", 15)))
        return web.json_response({**result, "target": target()})

    # settings ------------------------------------------------------------
    async def get_settings(_request):
        return web.json_response(store.data["settings"])

    async def put_settings(request):
        body = await request.json()
        settings = store.data["settings"]
        for key in ("latitude", "longitude"):
            if key in body:
                value = body[key]
                settings[key] = None if value in (None, "") else float(value)
        if settings["latitude"] is not None and not -90 <= settings["latitude"] <= 90:
            raise BadRequest("latitude is between -90 and 90")
        if settings["longitude"] is not None and not -180 <= settings["longitude"] <= 180:
            raise BadRequest("longitude is between -180 and 180")
        if "palette_limit" in body:
            settings["palette_limit"] = max(1, min(p.MAX_PALETTE, int(body["palette_limit"])))
        store.save()
        return web.json_response(settings)

    app = web.Application(middlewares=[errors], client_max_size=2 * 1024 * 1024)
    app.add_routes([
        web.get("/", index),
        web.get("/api/state", get_state),
        web.post("/api/refresh", post_refresh),
        web.post("/api/power", post_power),
        web.post("/api/brightness", post_brightness),
        web.post("/api/paint", post_paint),
        web.get("/api/wled", get_wled),
        web.post("/api/wled/render", post_wled_render),
        web.get("/api/presets", get_presets),
        web.post("/api/presets/apply", post_preset),
        web.get("/api/scenes", get_scenes),
        web.post("/api/scenes", post_scene),
        web.put("/api/scenes/{id}", put_scene),
        web.delete("/api/scenes/{id}", delete_scene),
        web.post("/api/scenes/{id}/apply", post_scene_apply),
        web.get("/api/schedules", get_schedules),
        web.post("/api/schedules", post_schedule),
        web.put("/api/schedules/{id}", put_schedule),
        web.delete("/api/schedules/{id}", delete_schedule),
        web.get("/api/bluetooth", get_bluetooth),
        web.post("/api/scan", post_scan),
        web.post("/api/bluetooth/connect", post_connect),
        web.post("/api/bluetooth/disconnect", post_disconnect),
        web.post("/api/bluetooth/forget", post_forget),
        web.post("/api/bluetooth/reset-adapter", post_reset_adapter),
        web.put("/api/bluetooth/target", put_target),
        web.get("/api/settings", get_settings),
        web.put("/api/settings", put_settings),
    ])

    async def on_startup(_app):
        saved = store.data["settings"].get("target")
        if saved and not light.mock:
            light.want_name, light.want_address = saved.get("name"), saved.get("address")
        await light.start()
        scheduler.start()

    async def on_cleanup(_app):
        await scheduler.stop()
        await light.stop()

    app.on_startup.append(on_startup)
    app.on_cleanup.append(on_cleanup)
    app["scheduler"] = scheduler
    return app
