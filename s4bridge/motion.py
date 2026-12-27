"""Motions the bridge drives itself, one still layout after another.

The controller's six built-in motions either slide the colours along the strip
or change every light in place. "Bloom" needs edges that move apart and then
come back together, which none of them can do, so the bridge sends each step
as an ordinary static layout. It therefore only moves while the bridge is
running and connected; when the link drops, the lights hold the last step
until the bridge is back.
"""
from __future__ import annotations

from . import protocol as p

STREAMED = ("bloom",)
MOTIONS = (*p.EFFECTS, *STREAMED)  # everything a layout can be sent with
OFF: p.Color = (0, 0, 0, 0, 0)
# Milliseconds per step for speeds 1-10. Speed 8 is the pace of the shop-front
# lights bloom was modelled on: a full open and close of 10 steps in 1.37 s.
STEP_MS = (860, 661, 509, 391, 301, 232, 178, 137, 105, 81)


def step_ms(speed: int) -> int:
    return STEP_MS[max(1, min(p.MAX_SPEED, int(speed))) - 1]


def _runs(lights: list[p.Color]) -> list[tuple[int, int]]:
    """Stretches of equal colour as (start, end)."""
    out, start = [], 0
    for i in range(1, len(lights) + 1):
        if i == len(lights) or lights[i] != lights[start]:
            out.append((start, i))
            start = i
    return out


def _reach(lights: list[p.Color]) -> tuple[int, int]:
    """How many steps bloom can close and open from the painted layout."""
    runs = _runs(lights)
    close = max(((e - s + 1) // 2 for s, e in runs[::2]), default=0)
    grow = max(((e - s + 1) // 2 for s, e in runs[1::2]), default=0)
    return close, grow


def bloom_steps(lights: list[p.Color]) -> int:
    """Steps in one full open and close."""
    return max(1, 2 * sum(_reach(lights)))


def bloom_frame(lights: list[p.Color], step: int) -> list[p.Color]:
    """The layout at `step`; step 0 is as painted.

    Every other run of colour, beginning with the first, opens from its middle
    over the runs beside it until they meet, then closes to nothing and starts
    again. Both edges of a run move one light per step.
    """
    close, grow = _reach(lights)
    if not close + grow:
        return list(lights)
    at = (step + close) % (2 * (close + grow))
    offset = (at if at <= close + grow else 2 * (close + grow) - at) - close
    runs, out = _runs(lights), list(lights)
    for k in range(0, len(runs), 2):
        start, end = runs[k]
        if offset > 0:
            if k > 0:  # its half of the gap on the left
                gap = start - runs[k - 1][0]
                reach = min(offset, gap // 2)
                out[start - reach:start] = [lights[start]] * reach
            if k + 1 < len(runs):
                gap = runs[k + 1][1] - end
                reach = min(offset, (gap + 1) // 2)
                out[end:end + reach] = [lights[start]] * reach
                if k + 2 == len(runs):  # the strip ends here: open from its end too
                    reach = min(offset, gap // 2)
                    out[len(out) - reach:] = [lights[start]] * reach
        elif offset < 0:
            before = lights[start - 1] if k > 0 else lights[end] if end < len(lights) else OFF
            after = lights[end] if end < len(lights) else before
            left = min(-offset, (end - start + 1) // 2)
            right = min(-offset, (end - start) // 2)
            out[start:start + left] = [before] * left
            out[end - right:end] = [after] * right
    return out
