"""Effects in the style of WLED, built from what the S4 controller can do.

WLED redraws every LED many times a second. The S4 cannot be driven like
that: it takes one layout (a colour per light, at most 50 different colours)
and runs one of six built-in motions over it by itself. So each effect here
is a recipe: a layout plus the motion that comes closest to the WLED effect of
the same name. The result is an ordinary paint, so it can be saved as a scene
and put on a schedule, and it keeps running with the bridge switched off. The
exception is Bloom, whose motion the bridge sends step by step (see motion.py).

Effects WLED draws frame by frame with no fixed pattern (fire, fireworks,
bouncing balls, ripple and the like) have no counterpart and are left out.
"""
from __future__ import annotations

import colorsys
import math
import random

from . import protocol as p

Color = tuple[int, int, int, int, int]  # red, green, blue, warm white, cool white
OFF: Color = (0, 0, 0, 0, 0)
WHITE: Color = (0, 0, 0, 160, 160)
STEPS = 46  # shades in a blend; leaves room under the 50-colour limit


def rgb(r: int, g: int, b: int) -> Color:
    return (r, g, b, 0, 0)


def mix(a: Color, b: Color, t: float) -> Color:
    t = max(0.0, min(1.0, t))
    return tuple(round(x + (y - x) * t) for x, y in zip(a, b))


def dim(color: Color, level: float) -> Color:
    return mix(OFF, color, level)


def snap(t: float, steps: int = STEPS) -> float:
    """Round a 0-1 position to one of `steps` values, to keep the colour count down."""
    return round(t * steps) / steps


def hue(t: float) -> Color:
    r, g, b = colorsys.hsv_to_rgb(t % 1.0, 1.0, 1.0)
    return rgb(round(r * 255), round(g * 255), round(b * 255))


# Colour sets after WLED's palettes (approximate stops, evenly spaced).
PALETTES: dict[str, tuple[str, list[Color]]] = {
    "rainbow": ("Rainbow", [hue(i / 12) for i in range(12)]),
    "party": ("Party", [rgb(85, 0, 171), rgb(132, 0, 124), rgb(181, 0, 75), rgb(229, 0, 27), rgb(232, 23, 0),
                        rgb(184, 71, 0), rgb(171, 119, 0), rgb(171, 171, 0), rgb(171, 85, 0), rgb(221, 34, 0),
                        rgb(242, 0, 14), rgb(194, 0, 62), rgb(143, 0, 113), rgb(95, 0, 161), rgb(47, 0, 208),
                        rgb(0, 7, 249)]),
    "ocean": ("Ocean", [rgb(25, 25, 112), rgb(0, 0, 139), rgb(0, 0, 205), rgb(46, 139, 87), rgb(0, 128, 128),
                        rgb(95, 158, 160), rgb(0, 0, 255), rgb(0, 139, 139), rgb(100, 149, 237),
                        rgb(127, 255, 212), rgb(0, 255, 255), rgb(135, 206, 250)]),
    "forest": ("Forest", [rgb(0, 100, 0), rgb(85, 107, 47), rgb(34, 139, 34), rgb(0, 128, 0), rgb(46, 139, 87),
                          rgb(107, 142, 35), rgb(50, 205, 50), rgb(154, 205, 50), rgb(144, 238, 144),
                          rgb(124, 252, 0), rgb(102, 205, 170), rgb(34, 139, 34)]),
    "lava": ("Lava", [rgb(0, 0, 0), rgb(128, 0, 0), rgb(139, 0, 0), rgb(178, 0, 0), rgb(255, 0, 0),
                      rgb(255, 80, 0), rgb(255, 165, 0), rgb(255, 255, 255), rgb(255, 165, 0), rgb(255, 0, 0),
                      rgb(139, 0, 0)]),
    "fire": ("Fire", [rgb(40, 0, 0), rgb(120, 0, 0), rgb(200, 20, 0), rgb(255, 70, 0), rgb(255, 140, 0),
                      rgb(255, 200, 30), rgb(255, 140, 0), rgb(200, 20, 0)]),
    "sunset": ("Sunset", [rgb(120, 0, 0), rgb(179, 22, 0), rgb(255, 104, 0), rgb(167, 22, 18), rgb(100, 0, 103),
                          rgb(16, 0, 130), rgb(0, 0, 160)]),
    "icefire": ("Icefire", [rgb(0, 0, 0), rgb(0, 9, 45), rgb(0, 38, 255), rgb(3, 100, 255), rgb(23, 199, 255),
                            rgb(100, 235, 255), rgb(255, 255, 255)]),
    "cloud": ("Cloud", [rgb(0, 0, 255), rgb(0, 0, 139), rgb(0, 0, 139), rgb(0, 0, 255), rgb(135, 206, 235),
                        rgb(255, 255, 255), rgb(173, 216, 230), rgb(135, 206, 235)]),
    "pastel": ("Pastel", [rgb(255, 150, 170), rgb(255, 200, 140), rgb(250, 240, 150), rgb(160, 235, 170),
                          rgb(150, 215, 245), rgb(190, 165, 245)]),
    "sherbet": ("Sherbet", [rgb(255, 33, 4), rgb(255, 68, 25), rgb(255, 7, 25), rgb(255, 82, 103),
                            rgb(255, 255, 242), rgb(42, 255, 22), rgb(87, 255, 65)]),
    "aurora": ("Aurora", [rgb(1, 5, 45), rgb(0, 200, 23), rgb(0, 255, 0), rgb(0, 243, 45), rgb(0, 135, 7),
                          rgb(1, 5, 45), rgb(90, 0, 160)]),
    "c9": ("C9 Christmas", [rgb(184, 4, 0), rgb(144, 44, 2), rgb(4, 96, 2), rgb(7, 7, 88), (0, 0, 0, 170, 40)]),
    "christmas": ("Red, green, white", [rgb(255, 0, 0), rgb(0, 160, 0), (0, 0, 0, 200, 60)]),
    "halloween": ("Halloween", [rgb(255, 70, 0), rgb(110, 0, 180), rgb(0, 190, 0), rgb(255, 70, 0)]),
    "redblue": ("Red and blue", [rgb(255, 0, 0), rgb(120, 0, 120), rgb(0, 0, 255), rgb(120, 0, 120)]),
    "usa": ("Red, white, blue", [rgb(255, 0, 0), (0, 0, 0, 120, 200), rgb(0, 0, 255)]),
}


class Ctx:
    """What a recipe gets: the strip length and the user's choices."""

    def __init__(self, n: int, colors: list[Color], palette: str | None, size: int, seed: int) -> None:
        self.n = n
        self.c1, self.c2, self.c3 = colors
        self.size = max(1, min(100, size))
        self.rng = random.Random(seed)
        self.stops = PALETTES[palette][1] if palette in PALETTES else [c for c in colors if c != OFF] or [self.c1]

    def scaled(self, low: int, high: int) -> int:
        """The size slider (1-100) as a whole number between low and high."""
        return max(low, min(high, round(low + (high - low) * (self.size - 1) / 99)))

    def pal(self, t: float) -> Color:
        """The palette as a smooth band; t runs 0-1 and wraps round."""
        stops = self.stops
        x = (t % 1.0) * len(stops)
        i = int(x) % len(stops)
        return mix(stops[i], stops[(i + 1) % len(stops)], x - int(x))

    def step(self, k: int) -> Color:
        """The palette as separate colours, one after another."""
        return self.stops[k % len(self.stops)]

    def repeat(self, unit: list[Color]) -> list[Color]:
        return [unit[i % len(unit)] for i in range(self.n)]


# ------------------------------------------------------------------ recipes
def solid(c: Ctx):
    return [c.c1] * c.n


def blocks(c: Ctx):  # two colours in alternating runs
    run = c.scaled(1, 24)
    return c.repeat([c.c1] * run + [c.c2] * run)


def bloom(c: Ctx):  # colour 1 in runs of about 4 in 10; the motion opens and closes them
    half = c.scaled(2, 20)
    run = 2 * (half // 2)
    return c.repeat([c.c1] * run + [c.c2] * (2 * half - run))


def tri_blocks(c: Ctx):
    run = c.scaled(1, 24)
    return c.repeat([c.c1] * run + [c.c2] * run + [c.c3] * run)


def halves(c: Ctx):
    return [c.c1 if i < c.n // 2 else c.c2 for i in range(c.n)]


def theater(c: Ctx):
    gap = c.scaled(2, 8)
    return c.repeat([c.c1] + [c.c2] * gap)


def theater_rainbow(c: Ctx):
    gap = c.scaled(2, 8)
    return [hue(snap(i / c.n)) if i % (gap + 1) == 0 else OFF for i in range(c.n)]


def running(c: Ctx):  # a sine wave between two colours
    wave = c.scaled(4, 48)
    return [mix(c.c2, c.c1, snap(0.5 - 0.5 * math.cos(2 * math.pi * i / wave), 12)) for i in range(c.n)]


def saw(c: Ctx):
    wave = c.scaled(4, 48)
    return [mix(c.c2, c.c1, snap((i % wave) / max(1, wave - 1), 16)) for i in range(c.n)]


def chase(c: Ctx):  # short runs of colour 1 travelling over colour 2
    run = c.scaled(1, 16)
    return c.repeat([c.c1] * run + [c.c2] * (run * 3))


def chase_rainbow(c: Ctx):
    run = c.scaled(1, 16)
    return [c.c1 if i % (run * 4) < run else hue(snap(i / c.n, 36)) for i in range(c.n)]


def chase_flash(c: Ctx):  # white flashes riding over the colour
    run = c.scaled(1, 12)
    return c.repeat([WHITE] * run + [c.c1] * (run * 5))


def rainbow(c: Ctx):
    turns = c.scaled(1, 6)
    return [hue(snap(i * turns / c.n)) for i in range(c.n)]


def colorloop(c: Ctx):  # WLED fades the whole strip through the wheel; here in wide bands
    bands = c.scaled(3, 12)
    return [hue(int(i * bands / c.n) / bands) for i in range(c.n)]


def gradient(c: Ctx):
    waves = c.scaled(1, 6)
    return [mix(c.c1, c.c2, snap(0.5 - 0.5 * math.cos(2 * math.pi * i * waves / c.n), 40)) for i in range(c.n)]


def loading(c: Ctx):  # a bar that fades in along its length
    bar = c.scaled(8, c.n)
    return [dim(c.c1, snap((i % bar) / max(1, bar - 1), 40)) for i in range(c.n)]


def comets(c: Ctx, count: int):
    """`count` bright heads, each with a tail fading out behind it (towards light 1)."""
    spacing = c.n / count
    tail = max(3, min(int(spacing) - 1, c.scaled(4, 40)))
    out = [OFF] * c.n
    for k in range(count):
        head = int((k + 1) * spacing) - 1
        for back in range(tail):
            if head - back >= 0:
                out[head - back] = dim(c.c1, snap((1 - back / tail) ** 2, 30))
    return out


def meteor(c: Ctx):
    return comets(c, 1)


def multi_comet(c: Ctx):
    return comets(c, c.scaled(2, 8))


def lighthouse(c: Ctx):  # one beam going round
    width = c.scaled(3, 40)
    return [c.c1 if i < width else c.c2 for i in range(c.n)]


def two_dots(c: Ctx):
    width = c.scaled(1, 12)
    half = c.n // 2
    return [c.c1 if i < width else c.c2 if half <= i < half + width else c.c3 for i in range(c.n)]


def traffic(c: Ctx):
    run = c.scaled(1, 6)
    unit = [rgb(255, 0, 0)] * run + [rgb(255, 120, 0)] * run + [rgb(0, 255, 0)] * run + [OFF] * (run * 2)
    return c.repeat(unit)


def colorful(c: Ctx):  # the palette as hard blocks
    run = c.scaled(1, 16)
    return [c.step(i // run) for i in range(c.n)]


def palette_flow(c: Ctx):  # the palette as a smooth band
    turns = c.scaled(1, 5)
    return [c.pal(snap(i * turns / c.n)) for i in range(c.n)]


def colorwaves(c: Ctx):  # palette band with slow swells of brightness
    turns = c.scaled(1, 4)
    out = []
    for i in range(c.n):
        swell = 0.55 + 0.45 * math.sin(2 * math.pi * i * (turns * 2 + 1) / c.n)
        out.append(dim(c.pal(snap(i * turns / c.n, 12)), snap(swell, 3)))
    return out


def pride(c: Ctx):  # rainbow with a rolling shimmer of brightness
    turns = c.scaled(1, 4)
    out = []
    for i in range(c.n):
        swell = 0.6 + 0.4 * math.sin(2 * math.pi * i * 5 / c.n)
        out.append(dim(hue(snap(i * turns / c.n, 12)), snap(swell, 3)))
    return out


def bpm(c: Ctx):  # palette in bars with a bright leading edge
    bar = c.scaled(4, 24)
    return [dim(c.step(i // bar), snap(0.25 + 0.75 * ((i % bar) + 1) / bar, 6)) for i in range(c.n)]


def scattered(c: Ctx, share: float) -> list[bool]:
    """True for a random `share` of the lights, never two in a row when sparse."""
    want = max(1, round(c.n * share))
    picked: set[int] = set()
    spots = list(range(c.n))
    c.rng.shuffle(spots)
    for i in spots:
        if len(picked) >= want:
            break
        if share <= 0.34 and (i - 1 in picked or i + 1 in picked):
            continue
        picked.add(i)
    return [i in picked for i in range(c.n)]


def twinkle(c: Ctx):
    lit = scattered(c, c.scaled(5, 50) / 100)
    return [c.c1 if on else c.c2 for on in lit]


def color_twinkles(c: Ctx):
    lit = scattered(c, c.scaled(8, 60) / 100)
    return [c.step(c.rng.randrange(len(c.stops))) if on else OFF for on in lit]


def fairy(c: Ctx):  # warm fairy lights, some brighter than others
    gap = c.scaled(1, 6)
    warm = (0, 0, 0, 255, 0)
    return [dim(warm, c.rng.choice((0.35, 0.6, 1.0))) if i % (gap + 1) == 0 else OFF for i in range(c.n)]


def sparkle(c: Ctx):  # white sparks on the colour
    lit = scattered(c, c.scaled(3, 30) / 100)
    return [WHITE if on else c.c1 for on in lit]


def glitter(c: Ctx):  # white sparks on the palette band
    lit = scattered(c, c.scaled(3, 30) / 100)
    return [WHITE if on else c.pal(snap(i / c.n, 40)) for i, on in enumerate(lit)]


def dissolve(c: Ctx):
    lit = scattered(c, 0.5)
    return [c.c1 if on else c.c2 for on in lit]


def random_colors(c: Ctx):
    run = c.scaled(1, 24)
    shades = [hue(c.rng.randrange(24) / 24) for _ in range(c.n // run + 1)]
    return [shades[i // run] for i in range(c.n)]


def candle(c: Ctx):  # uneven warm glow
    flame = (255, 90, 0, 120, 0)
    levels = (0.35, 0.5, 0.65, 0.8, 1.0)
    run = c.scaled(1, 6)
    glow = [c.rng.choice(levels) for _ in range(c.n // run + 1)]
    return [dim(flame, glow[i // run]) for i in range(c.n)]


def aurora(c: Ctx):  # soft overlapping swells of the palette on a dark sky
    waves = c.scaled(2, 7)
    out = []
    for i in range(c.n):
        x = i / c.n
        swell = max(0.0, math.sin(2 * math.pi * x * waves) * 0.6 + math.sin(2 * math.pi * x * (waves + 1.5) + 1.3) * 0.4)
        out.append(dim(c.pal(snap(x * 2, 10)), snap(swell, 4)))
    return out


def pacifica(c: Ctx):  # layered sea swells
    deep, mid, foam = rgb(0, 10, 70), rgb(0, 90, 110), rgb(90, 220, 200)
    waves = c.scaled(2, 7)
    out = []
    for i in range(c.n):
        x = i / c.n
        swell = 0.5 + 0.3 * math.sin(2 * math.pi * x * waves) + 0.2 * math.sin(2 * math.pi * x * (waves * 2.3) + 0.7)
        swell = snap(max(0.0, min(1.0, swell)), 24)
        out.append(mix(deep, mid, swell * 2) if swell < 0.5 else mix(mid, foam, swell * 2 - 1))
    return out


def halloween_eyes(c: Ctx):  # pairs of eyes in the dark
    pairs = c.scaled(2, 12)
    out = [OFF] * c.n
    for start in c.rng.sample(range(0, c.n - 3, 6), min(pairs, len(range(0, c.n - 3, 6)))):
        out[start] = out[start + 2] = c.c1
    return out


def spots(c: Ctx):
    width = c.scaled(1, 8)
    return c.repeat([c.c1] * width + [c.c2] * (width * 2))


def percent(c: Ctx):  # the strip filled part-way, like a level meter
    filled = round(c.n * c.size / 100)
    return [c.c1 if i < filled else c.c2 for i in range(c.n)]


def sunrise(c: Ctx):  # dawn colours from one end to the other
    stops = [rgb(60, 0, 0), rgb(200, 30, 0), rgb(255, 110, 0), (255, 170, 20, 80, 0), (0, 0, 0, 255, 120)]
    out = []
    for i in range(c.n):
        x = snap(i / max(1, c.n - 1), 40) * (len(stops) - 1)
        k = min(int(x), len(stops) - 2)
        out.append(mix(stops[k], stops[k + 1], x - k))
    return out


# id: (name, group, recipe, motion, speed, default size, what the size slider
#      means or None, colours used, uses a palette, has a random element, about)
RED, GREEN, BLUE, AMBER = rgb(255, 0, 0), rgb(0, 255, 0), rgb(0, 0, 255), rgb(255, 120, 0)
EFFECTS: dict[str, tuple] = {
    "solid": ("Solid", "Basics", solid, "static", 5, 50, None, 1, False, False, "One colour, holding still."),
    "blink": ("Blink", "Basics", solid, "flash", 4, 50, None, 1, False, False, "The whole strip flashes on and off."),
    "strobe": ("Strobe", "Basics", solid, "flash", 10, 50, None, 1, False, False, "Blink at full speed."),
    "breathe": ("Breathe", "Basics", solid, "breathe", 4, 50, None, 1, False, False, "The whole strip swells and dims."),
    "fade": ("Fade", "Basics", blocks, "fade", 4, 1, "Run length", 2, False, False, "Fades between two colours."),
    "tri_fade": ("Tri Fade", "Basics", tri_blocks, "fade", 4, 1, "Run length", 3, False, False, "Fades between three colours."),
    "percent": ("Percent", "Basics", percent, "static", 5, 50, "Filled", 2, False, False, "Part of the strip lit, like a level meter."),
    "spots": ("Spots", "Basics", spots, "static", 5, 20, "Spot width", 2, False, False, "Evenly spaced spots, holding still."),
    "spots_fade": ("Spots Fade", "Basics", spots, "breathe", 4, 20, "Spot width", 2, False, False, "Spots that swell and dim."),

    "chase": ("Chase", "Chases", chase, "chase", 6, 15, "Run length", 2, False, False, "Runs of one colour travel over another."),
    "chase2": ("Chase 2", "Chases", blocks, "chase", 6, 15, "Run length", 2, False, False, "Two colours in equal runs, travelling."),
    "chase3": ("Chase 3", "Chases", tri_blocks, "chase", 6, 15, "Run length", 3, False, False, "Three colours in equal runs, travelling."),
    "bloom": ("Bloom", "Chases", bloom, "bloom", 8, 18, "Spacing", 2, False, False, "One colour opens from evenly spaced points until it fills the strip, then closes again."),
    "theater": ("Theater", "Chases", theater, "chase", 5, 15, "Gap", 2, False, False, "Marquee lights: every few lights lit, stepping along."),
    "theater_rainbow": ("Theater Rainbow", "Chases", theater_rainbow, "chase", 5, 15, "Gap", 0, False, False, "Marquee lights in rainbow colours."),
    "chase_rainbow": ("Chase Rainbow", "Chases", chase_rainbow, "chase", 6, 15, "Run length", 1, False, False, "Runs of one colour travel over a rainbow."),
    "chase_flash": ("Chase Flash", "Chases", chase_flash, "chase", 7, 15, "Run length", 1, False, False, "White flashes ride along the colour."),
    "running": ("Running", "Chases", running, "chase", 5, 30, "Wave length", 2, False, False, "Soft waves between two colours roll along."),
    "saw": ("Saw", "Chases", saw, "chase", 5, 30, "Wave length", 2, False, False, "Ramps that rise and drop, rolling along."),
    "running_dual": ("Running Dual", "Chases", running, "swap", 5, 30, "Wave length", 2, False, False, "Waves between two colours that trade places."),
    "traffic": ("Traffic Light", "Chases", traffic, "chase", 4, 20, "Lamp size", 0, False, False, "Red, amber and green lamps moving along."),
    "police": ("Police", "Chases", halves, "swap", 8, 50, None, 2, False, False, "Two halves that swap colours."),
    "lighthouse": ("Lighthouse", "Chases", lighthouse, "chase", 4, 20, "Beam width", 2, False, False, "One beam sweeping round the strip."),
    "two_dots": ("Two Dots", "Chases", two_dots, "chase", 5, 30, "Dot size", 3, False, False, "Two dots of different colours circling."),
    "loading": ("Loading", "Chases", loading, "chase", 5, 40, "Bar length", 1, False, False, "A bar that fades in along its length, moving."),
    "meteor": ("Meteor", "Chases", meteor, "chase", 7, 50, "Tail length", 1, False, False, "One bright head with a fading tail."),
    "multi_comet": ("Multi Comet", "Chases", multi_comet, "chase", 6, 40, "How many", 1, False, False, "Several comets with fading tails."),

    "rainbow": ("Rainbow", "Colour flows", rainbow, "chase", 5, 1, "Rainbows on the strip", 0, False, False, "The colour wheel along the strip, moving."),
    "colorloop": ("Colorloop", "Colour flows", colorloop, "fade", 3, 40, "Bands", 0, False, False, "Wide bands that fade through the colour wheel."),
    "gradient": ("Gradient", "Colour flows", gradient, "chase", 4, 20, "Waves", 2, False, False, "A smooth blend between two colours, moving."),
    "palette": ("Palette", "Colour flows", palette_flow, "chase", 4, 1, "Repeats", 3, True, False, "The chosen palette as a smooth moving band."),
    "colorful": ("Colorful", "Colour flows", colorful, "chase", 5, 20, "Run length", 3, True, False, "The palette in solid blocks, moving."),
    "colorwaves": ("Colorwaves", "Colour flows", colorwaves, "chase", 3, 30, "Repeats", 3, True, False, "The palette with slow swells of brightness."),
    "pride": ("Pride 2015", "Colour flows", pride, "chase", 4, 30, "Rainbows on the strip", 0, False, False, "A rainbow with a rolling shimmer."),
    "bpm": ("Bpm", "Colour flows", bpm, "chase", 7, 40, "Bar length", 3, True, False, "Palette bars with a bright leading edge."),
    "pacifica": ("Pacifica", "Colour flows", pacifica, "chase", 2, 50, "Waves", 0, False, False, "Slow sea swells in blue and green."),
    "aurora": ("Aurora", "Colour flows", aurora, "chase", 2, 50, "Waves", 3, True, False, "Soft drifting curtains of light."),
    "sunrise": ("Sunrise", "Colour flows", sunrise, "static", 5, 50, None, 0, False, False, "Dawn colours from one end to the other."),

    "twinkle": ("Twinkle", "Sparkle", twinkle, "swap", 5, 30, "How many", 2, False, True, "Scattered lights that trade places with the background."),
    "color_twinkles": ("Colortwinkles", "Sparkle", color_twinkles, "fade", 4, 40, "How many", 3, True, True, "Scattered lights in palette colours, fading."),
    "fairy": ("Fairy", "Sparkle", fairy, "breathe", 3, 20, "Gap", 0, False, True, "Warm fairy lights that gently pulse."),
    "sparkle": ("Sparkle", "Sparkle", sparkle, "chase", 9, 20, "How many", 1, False, True, "White sparks racing over the colour."),
    "glitter": ("Glitter", "Sparkle", glitter, "chase", 8, 20, "How many", 3, True, True, "White sparks over the palette band."),
    "dissolve": ("Dissolve", "Sparkle", dissolve, "fade", 4, 50, None, 2, False, True, "Two colours mixed at random, fading into each other."),
    "random_colors": ("Random Colors", "Sparkle", random_colors, "fade", 4, 20, "Run length", 0, False, True, "Random colours that fade into one another."),
    "candle": ("Candle", "Sparkle", candle, "breathe", 6, 20, "Flame size", 0, False, True, "An uneven warm glow that flickers."),
    "halloween_eyes": ("Halloween Eyes", "Sparkle", halloween_eyes, "breathe", 3, 40, "How many", 1, False, True, "Pairs of eyes glowing in the dark."),
}

# Colours the page picks along with an effect that is known by them.
START_COLORS: dict[str, list[Color]] = {"bloom": [RED, GREEN]}


def catalog() -> dict:
    """Everything the page needs to list the effects and palettes."""
    return {
        "effects": [
            {"id": key, "name": name, "group": group, "motion": motion, "speed": speed, "size": size,
             "size_label": label, "colors": colors, "palette": palette, "random": rand, "about": about,
             "start_colors": [list(c) for c in START_COLORS.get(key, [])]}
            for key, (name, group, _fn, motion, speed, size, label, colors, palette, rand, about) in EFFECTS.items()
        ],
        "palettes": [{"id": "", "name": "My three colours", "stops": []}] + [
            {"id": key, "name": name, "stops": [list(c[:3]) if any(c[:3]) else [255, 235, 200] for c in stops]}
            for key, (name, stops) in PALETTES.items()
        ],
    }


def _color(value, fallback: Color) -> Color:
    try:
        channels = tuple(max(0, min(255, int(v))) for v in value)
    except (TypeError, ValueError):
        return fallback
    return channels if len(channels) == 5 else fallback


def render(effect: str, n: int, colors=None, palette: str | None = None, size: int | None = None,
           seed: int = 0, limit: int = p.MAX_PALETTE) -> dict:
    """Lay an effect out for a strip of `n` lights: {"lights", "effect", "speed"}."""
    if effect not in EFFECTS:
        raise ValueError(f"unknown effect {effect!r}")
    if not 1 <= n <= 200:
        raise ValueError("the strip has 1 to 200 lights")
    name, _group, recipe, motion, speed, default_size, *_ = EFFECTS[effect]
    given = list(colors or [])
    defaults = [RED, OFF, BLUE]
    picked = [_color(given[i], defaults[i]) if i < len(given) else defaults[i] for i in range(3)]
    ctx = Ctx(n, picked, palette or None, default_size if size is None else int(size), int(seed))
    lights = [tuple(color) for color in recipe(ctx)]
    lights = p.reduce_palette(lights, max(1, min(int(limit), p.MAX_PALETTE)))
    return {"name": name, "lights": [list(color) for color in lights], "effect": motion, "speed": speed}
