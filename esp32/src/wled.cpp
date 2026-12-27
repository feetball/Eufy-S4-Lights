#include "wled.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <set>
#include <stdexcept>

#include "pyrandom.h"

namespace wled {

namespace {

// The floating-point steps below follow the Python expression by expression,
// so both bridges lay an effect out identically.
const double PI = 3.141592653589793;
const Color OFF = {0, 0, 0, 0, 0};
const Color WHITE = {0, 0, 0, 160, 160};
const int STEPS = 46;  // shades in a blend; leaves room under the 50-colour limit

long pyround(double x) { return static_cast<long>(std::nearbyint(x)); }  // round half to even

double pymod1(double t) {  // Python's t % 1.0
  double m = std::fmod(t, 1.0);
  if (m != 0.0 && m < 0) m += 1.0;
  return m == 0.0 ? 0.0 : m;
}

Color rgb(int r, int g, int b) { return {static_cast<uint8_t>(r), static_cast<uint8_t>(g), static_cast<uint8_t>(b), 0, 0}; }
Color rgbww(int r, int g, int b, int w, int c) {
  return {static_cast<uint8_t>(r), static_cast<uint8_t>(g), static_cast<uint8_t>(b), static_cast<uint8_t>(w),
          static_cast<uint8_t>(c)};
}

Color mix(const Color& a, const Color& b, double t) {
  t = std::max(0.0, std::min(1.0, t));
  Color out;
  for (int i = 0; i < 5; i++) out[i] = static_cast<uint8_t>(pyround(a[i] + (static_cast<int>(b[i]) - a[i]) * t));
  return out;
}

Color dim(const Color& color, double level) { return mix(OFF, color, level); }

double snap(double t, int steps = STEPS) { return static_cast<double>(pyround(t * steps)) / steps; }

Color hue(double t) {
  // colorsys.hsv_to_rgb(t % 1.0, 1.0, 1.0)
  const double h = pymod1(t), s = 1.0, v = 1.0;
  long i = static_cast<long>(h * 6.0);
  const double f = (h * 6.0) - i;
  const double p = v * (1.0 - s);
  const double q = v * (1.0 - s * f);
  const double u = v * (1.0 - s * (1.0 - f));
  double r, g, b;
  switch (i % 6) {
    case 0: r = v; g = u; b = p; break;
    case 1: r = q; g = v; b = p; break;
    case 2: r = p; g = v; b = u; break;
    case 3: r = p; g = q; b = v; break;
    case 4: r = u; g = p; b = v; break;
    default: r = v; g = p; b = q; break;
  }
  return rgb(pyround(r * 255), pyround(g * 255), pyround(b * 255));
}

struct Palette {
  const char* id;
  const char* name;
  std::vector<Color> stops;
};

const std::vector<Palette>& palettes() {
  static const std::vector<Palette> list = [] {
    std::vector<Color> wheel;
    for (int i = 0; i < 12; i++) wheel.push_back(hue(i / 12.0));
    return std::vector<Palette>{
        {"rainbow", "Rainbow", wheel},
        {"party", "Party",
         {rgb(85, 0, 171), rgb(132, 0, 124), rgb(181, 0, 75), rgb(229, 0, 27), rgb(232, 23, 0), rgb(184, 71, 0),
          rgb(171, 119, 0), rgb(171, 171, 0), rgb(171, 85, 0), rgb(221, 34, 0), rgb(242, 0, 14), rgb(194, 0, 62),
          rgb(143, 0, 113), rgb(95, 0, 161), rgb(47, 0, 208), rgb(0, 7, 249)}},
        {"ocean", "Ocean",
         {rgb(25, 25, 112), rgb(0, 0, 139), rgb(0, 0, 205), rgb(46, 139, 87), rgb(0, 128, 128), rgb(95, 158, 160),
          rgb(0, 0, 255), rgb(0, 139, 139), rgb(100, 149, 237), rgb(127, 255, 212), rgb(0, 255, 255),
          rgb(135, 206, 250)}},
        {"forest", "Forest",
         {rgb(0, 100, 0), rgb(85, 107, 47), rgb(34, 139, 34), rgb(0, 128, 0), rgb(46, 139, 87), rgb(107, 142, 35),
          rgb(50, 205, 50), rgb(154, 205, 50), rgb(144, 238, 144), rgb(124, 252, 0), rgb(102, 205, 170),
          rgb(34, 139, 34)}},
        {"lava", "Lava",
         {rgb(0, 0, 0), rgb(128, 0, 0), rgb(139, 0, 0), rgb(178, 0, 0), rgb(255, 0, 0), rgb(255, 80, 0),
          rgb(255, 165, 0), rgb(255, 255, 255), rgb(255, 165, 0), rgb(255, 0, 0), rgb(139, 0, 0)}},
        {"fire", "Fire",
         {rgb(40, 0, 0), rgb(120, 0, 0), rgb(200, 20, 0), rgb(255, 70, 0), rgb(255, 140, 0), rgb(255, 200, 30),
          rgb(255, 140, 0), rgb(200, 20, 0)}},
        {"sunset", "Sunset",
         {rgb(120, 0, 0), rgb(179, 22, 0), rgb(255, 104, 0), rgb(167, 22, 18), rgb(100, 0, 103), rgb(16, 0, 130),
          rgb(0, 0, 160)}},
        {"icefire", "Icefire",
         {rgb(0, 0, 0), rgb(0, 9, 45), rgb(0, 38, 255), rgb(3, 100, 255), rgb(23, 199, 255), rgb(100, 235, 255),
          rgb(255, 255, 255)}},
        {"cloud", "Cloud",
         {rgb(0, 0, 255), rgb(0, 0, 139), rgb(0, 0, 139), rgb(0, 0, 255), rgb(135, 206, 235), rgb(255, 255, 255),
          rgb(173, 216, 230), rgb(135, 206, 235)}},
        {"pastel", "Pastel",
         {rgb(255, 150, 170), rgb(255, 200, 140), rgb(250, 240, 150), rgb(160, 235, 170), rgb(150, 215, 245),
          rgb(190, 165, 245)}},
        {"sherbet", "Sherbet",
         {rgb(255, 33, 4), rgb(255, 68, 25), rgb(255, 7, 25), rgb(255, 82, 103), rgb(255, 255, 242), rgb(42, 255, 22),
          rgb(87, 255, 65)}},
        {"aurora", "Aurora",
         {rgb(1, 5, 45), rgb(0, 200, 23), rgb(0, 255, 0), rgb(0, 243, 45), rgb(0, 135, 7), rgb(1, 5, 45),
          rgb(90, 0, 160)}},
        {"c9", "C9 Christmas",
         {rgb(184, 4, 0), rgb(144, 44, 2), rgb(4, 96, 2), rgb(7, 7, 88), rgbww(0, 0, 0, 170, 40)}},
        {"christmas", "Red, green, white", {rgb(255, 0, 0), rgb(0, 160, 0), rgbww(0, 0, 0, 200, 60)}},
        {"halloween", "Halloween", {rgb(255, 70, 0), rgb(110, 0, 180), rgb(0, 190, 0), rgb(255, 70, 0)}},
        {"redblue", "Red and blue", {rgb(255, 0, 0), rgb(120, 0, 120), rgb(0, 0, 255), rgb(120, 0, 120)}},
        {"usa", "Red, white, blue", {rgb(255, 0, 0), rgbww(0, 0, 0, 120, 200), rgb(0, 0, 255)}},
    };
  }();
  return list;
}

// What a recipe gets: the strip length and the user's choices.
struct Ctx {
  long n;
  Color c1, c2, c3;
  long size;
  std::unique_ptr<PyRandom> rng;  // 2.5 KB of state: keep it off the stack
  std::vector<Color> stops;

  // The size slider (1-100) as a whole number between low and high.
  long scaled(long low, long high) const {
    return std::max(low, std::min(high, pyround(low + static_cast<double>((high - low) * (size - 1)) / 99)));
  }
  // The palette as a smooth band; t runs 0-1 and wraps round.
  Color pal(double t) const {
    const double x = pymod1(t) * stops.size();
    const long whole = static_cast<long>(x);
    const long i = whole % static_cast<long>(stops.size());
    return mix(stops[i], stops[(i + 1) % stops.size()], x - whole);
  }
  // The palette as separate colours, one after another.
  const Color& step(long k) const { return stops[k % stops.size()]; }
  std::vector<Color> repeat(const std::vector<Color>& unit) const {
    std::vector<Color> out;
    for (long i = 0; i < n; i++) out.push_back(unit[i % unit.size()]);
    return out;
  }
};

using Lights = std::vector<Color>;

std::vector<Color> run(std::initializer_list<std::pair<Color, long>> parts) {
  std::vector<Color> out;
  for (const auto& part : parts) out.insert(out.end(), std::max(0L, part.second), part.first);
  return out;
}

// ------------------------------------------------------------------ recipes
Lights solid(Ctx& c) { return Lights(c.n, c.c1); }

Lights blocks(Ctx& c) {  // two colours in alternating runs
  const long r = c.scaled(1, 24);
  return c.repeat(run({{c.c1, r}, {c.c2, r}}));
}

Lights bloom(Ctx& c) {  // colour 1 in runs of about 4 in 10; the motion opens and closes them
  const long half = c.scaled(2, 20);
  const long r = 2 * (half / 2);
  return c.repeat(run({{c.c1, r}, {c.c2, 2 * half - r}}));
}

Lights tri_blocks(Ctx& c) {
  const long r = c.scaled(1, 24);
  return c.repeat(run({{c.c1, r}, {c.c2, r}, {c.c3, r}}));
}

Lights halves(Ctx& c) {
  Lights out;
  for (long i = 0; i < c.n; i++) out.push_back(i < c.n / 2 ? c.c1 : c.c2);
  return out;
}

Lights theater(Ctx& c) {
  const long gap = c.scaled(2, 8);
  return c.repeat(run({{c.c1, 1}, {c.c2, gap}}));
}

Lights theater_rainbow(Ctx& c) {
  const long gap = c.scaled(2, 8);
  Lights out;
  for (long i = 0; i < c.n; i++) out.push_back(i % (gap + 1) == 0 ? hue(snap(static_cast<double>(i) / c.n)) : OFF);
  return out;
}

Lights running(Ctx& c) {  // a sine wave between two colours
  const long wave = c.scaled(4, 48);
  Lights out;
  for (long i = 0; i < c.n; i++) out.push_back(mix(c.c2, c.c1, snap(0.5 - 0.5 * std::cos(2 * PI * i / wave), 12)));
  return out;
}

Lights saw(Ctx& c) {
  const long wave = c.scaled(4, 48);
  Lights out;
  for (long i = 0; i < c.n; i++) {
    out.push_back(mix(c.c2, c.c1, snap(static_cast<double>(i % wave) / std::max(1L, wave - 1), 16)));
  }
  return out;
}

Lights chase(Ctx& c) {  // short runs of colour 1 travelling over colour 2
  const long r = c.scaled(1, 16);
  return c.repeat(run({{c.c1, r}, {c.c2, r * 3}}));
}

Lights chase_rainbow(Ctx& c) {
  const long r = c.scaled(1, 16);
  Lights out;
  for (long i = 0; i < c.n; i++) out.push_back(i % (r * 4) < r ? c.c1 : hue(snap(static_cast<double>(i) / c.n, 36)));
  return out;
}

Lights chase_flash(Ctx& c) {  // white flashes riding over the colour
  const long r = c.scaled(1, 12);
  return c.repeat(run({{WHITE, r}, {c.c1, r * 5}}));
}

Lights rainbow(Ctx& c) {
  const long turns = c.scaled(1, 6);
  Lights out;
  for (long i = 0; i < c.n; i++) out.push_back(hue(snap(static_cast<double>(i * turns) / c.n)));
  return out;
}

Lights colorloop(Ctx& c) {  // WLED fades the whole strip through the wheel; here in wide bands
  const long bands = c.scaled(3, 12);
  Lights out;
  for (long i = 0; i < c.n; i++) {
    out.push_back(hue(static_cast<double>(static_cast<long>(static_cast<double>(i * bands) / c.n)) / bands));
  }
  return out;
}

Lights gradient(Ctx& c) {
  const long waves = c.scaled(1, 6);
  Lights out;
  for (long i = 0; i < c.n; i++) {
    out.push_back(mix(c.c1, c.c2, snap(0.5 - 0.5 * std::cos(2 * PI * i * waves / c.n), 40)));
  }
  return out;
}

Lights loading(Ctx& c) {  // a bar that fades in along its length
  const long bar = c.scaled(8, c.n);
  Lights out;
  for (long i = 0; i < c.n; i++) {
    out.push_back(dim(c.c1, snap(static_cast<double>(i % bar) / std::max(1L, bar - 1), 40)));
  }
  return out;
}

// `count` bright heads, each with a tail fading out behind it (towards light 1).
Lights comets(Ctx& c, long count) {
  const double spacing = static_cast<double>(c.n) / count;
  const long tail = std::max(3L, std::min(static_cast<long>(spacing) - 1, c.scaled(4, 40)));
  Lights out(c.n, OFF);
  for (long k = 0; k < count; k++) {
    const long head = static_cast<long>((k + 1) * spacing) - 1;
    for (long back = 0; back < tail; back++) {
      if (head - back >= 0) {
        out[head - back] = dim(c.c1, snap(std::pow(1 - static_cast<double>(back) / tail, 2), 30));
      }
    }
  }
  return out;
}

Lights meteor(Ctx& c) { return comets(c, 1); }
Lights multi_comet(Ctx& c) { return comets(c, c.scaled(2, 8)); }

Lights lighthouse(Ctx& c) {  // one beam going round
  const long width = c.scaled(3, 40);
  Lights out;
  for (long i = 0; i < c.n; i++) out.push_back(i < width ? c.c1 : c.c2);
  return out;
}

Lights two_dots(Ctx& c) {
  const long width = c.scaled(1, 12);
  const long half = c.n / 2;
  Lights out;
  for (long i = 0; i < c.n; i++) out.push_back(i < width ? c.c1 : (half <= i && i < half + width) ? c.c2 : c.c3);
  return out;
}

Lights traffic(Ctx& c) {
  const long r = c.scaled(1, 6);
  return c.repeat(run({{rgb(255, 0, 0), r}, {rgb(255, 120, 0), r}, {rgb(0, 255, 0), r}, {OFF, r * 2}}));
}

Lights colorful(Ctx& c) {  // the palette as hard blocks
  const long r = c.scaled(1, 16);
  Lights out;
  for (long i = 0; i < c.n; i++) out.push_back(c.step(i / r));
  return out;
}

Lights palette_flow(Ctx& c) {  // the palette as a smooth band
  const long turns = c.scaled(1, 5);
  Lights out;
  for (long i = 0; i < c.n; i++) out.push_back(c.pal(snap(static_cast<double>(i * turns) / c.n)));
  return out;
}

Lights colorwaves(Ctx& c) {  // palette band with slow swells of brightness
  const long turns = c.scaled(1, 4);
  Lights out;
  for (long i = 0; i < c.n; i++) {
    const double swell = 0.55 + 0.45 * std::sin(2 * PI * i * (turns * 2 + 1) / c.n);
    out.push_back(dim(c.pal(snap(static_cast<double>(i * turns) / c.n, 12)), snap(swell, 3)));
  }
  return out;
}

Lights pride(Ctx& c) {  // rainbow with a rolling shimmer of brightness
  const long turns = c.scaled(1, 4);
  Lights out;
  for (long i = 0; i < c.n; i++) {
    const double swell = 0.6 + 0.4 * std::sin(2 * PI * i * 5 / c.n);
    out.push_back(dim(hue(snap(static_cast<double>(i * turns) / c.n, 12)), snap(swell, 3)));
  }
  return out;
}

Lights bpm(Ctx& c) {  // palette in bars with a bright leading edge
  const long bar = c.scaled(4, 24);
  Lights out;
  for (long i = 0; i < c.n; i++) {
    out.push_back(dim(c.step(i / bar), snap(0.25 + 0.75 * ((i % bar) + 1) / bar, 6)));
  }
  return out;
}

// True for a random `share` of the lights, never two in a row when sparse.
std::vector<bool> scattered(Ctx& c, double share) {
  const long want = std::max(1L, pyround(c.n * share));
  std::set<long> picked;
  std::vector<long> spots;
  for (long i = 0; i < c.n; i++) spots.push_back(i);
  c.rng->shuffle(spots);
  for (long i : spots) {
    if (static_cast<long>(picked.size()) >= want) break;
    if (share <= 0.34 && (picked.count(i - 1) || picked.count(i + 1))) continue;
    picked.insert(i);
  }
  std::vector<bool> out;
  for (long i = 0; i < c.n; i++) out.push_back(picked.count(i) > 0);
  return out;
}

Lights twinkle(Ctx& c) {
  const auto lit = scattered(c, c.scaled(5, 50) / 100.0);
  Lights out;
  for (bool on : lit) out.push_back(on ? c.c1 : c.c2);
  return out;
}

Lights color_twinkles(Ctx& c) {
  const auto lit = scattered(c, c.scaled(8, 60) / 100.0);
  Lights out;
  for (bool on : lit) out.push_back(on ? c.step(c.rng->randrange(static_cast<long>(c.stops.size()))) : OFF);
  return out;
}

Lights fairy(Ctx& c) {  // warm fairy lights, some brighter than others
  const long gap = c.scaled(1, 6);
  const Color warm = {0, 0, 0, 255, 0};
  const std::vector<double> levels = {0.35, 0.6, 1.0};
  Lights out;
  for (long i = 0; i < c.n; i++) out.push_back(i % (gap + 1) == 0 ? dim(warm, c.rng->choice(levels)) : OFF);
  return out;
}

Lights sparkle(Ctx& c) {  // white sparks on the colour
  const auto lit = scattered(c, c.scaled(3, 30) / 100.0);
  Lights out;
  for (bool on : lit) out.push_back(on ? WHITE : c.c1);
  return out;
}

Lights glitter(Ctx& c) {  // white sparks on the palette band
  const auto lit = scattered(c, c.scaled(3, 30) / 100.0);
  Lights out;
  for (long i = 0; i < c.n; i++) out.push_back(lit[i] ? WHITE : c.pal(snap(static_cast<double>(i) / c.n, 40)));
  return out;
}

Lights dissolve(Ctx& c) {
  const auto lit = scattered(c, 0.5);
  Lights out;
  for (bool on : lit) out.push_back(on ? c.c1 : c.c2);
  return out;
}

Lights random_colors(Ctx& c) {
  const long r = c.scaled(1, 24);
  Lights shades;
  for (long k = 0; k < c.n / r + 1; k++) shades.push_back(hue(c.rng->randrange(24) / 24.0));
  Lights out;
  for (long i = 0; i < c.n; i++) out.push_back(shades[i / r]);
  return out;
}

Lights candle(Ctx& c) {  // uneven warm glow
  const Color flame = {255, 90, 0, 120, 0};
  const std::vector<double> levels = {0.35, 0.5, 0.65, 0.8, 1.0};
  const long r = c.scaled(1, 6);
  std::vector<double> glow;
  for (long k = 0; k < c.n / r + 1; k++) glow.push_back(c.rng->choice(levels));
  Lights out;
  for (long i = 0; i < c.n; i++) out.push_back(dim(flame, glow[i / r]));
  return out;
}

Lights aurora(Ctx& c) {  // soft overlapping swells of the palette on a dark sky
  const long waves = c.scaled(2, 7);
  Lights out;
  for (long i = 0; i < c.n; i++) {
    const double x = static_cast<double>(i) / c.n;
    const double swell = std::max(0.0, std::sin(2 * PI * x * waves) * 0.6 +
                                           std::sin(2 * PI * x * (waves + 1.5) + 1.3) * 0.4);
    out.push_back(dim(c.pal(snap(x * 2, 10)), snap(swell, 4)));
  }
  return out;
}

Lights pacifica(Ctx& c) {  // layered sea swells
  const Color deep = rgb(0, 10, 70), mid = rgb(0, 90, 110), foam = rgb(90, 220, 200);
  const long waves = c.scaled(2, 7);
  Lights out;
  for (long i = 0; i < c.n; i++) {
    const double x = static_cast<double>(i) / c.n;
    double swell = 0.5 + 0.3 * std::sin(2 * PI * x * waves) + 0.2 * std::sin(2 * PI * x * (waves * 2.3) + 0.7);
    swell = snap(std::max(0.0, std::min(1.0, swell)), 24);
    out.push_back(swell < 0.5 ? mix(deep, mid, swell * 2) : mix(mid, foam, swell * 2 - 1));
  }
  return out;
}

Lights halloween_eyes(Ctx& c) {  // pairs of eyes in the dark
  const long pairs = c.scaled(2, 12);
  Lights out(c.n, OFF);
  std::vector<long> starts;
  for (long s = 0; s < c.n - 3; s += 6) starts.push_back(s);
  for (long start : c.rng->sample(starts, std::min(pairs, static_cast<long>(starts.size())))) {
    out[start] = out[start + 2] = c.c1;
  }
  return out;
}

Lights spots(Ctx& c) {
  const long width = c.scaled(1, 8);
  return c.repeat(run({{c.c1, width}, {c.c2, width * 2}}));
}

Lights percent(Ctx& c) {  // the strip filled part-way, like a level meter
  const long filled = pyround(static_cast<double>(c.n * c.size) / 100);
  Lights out;
  for (long i = 0; i < c.n; i++) out.push_back(i < filled ? c.c1 : c.c2);
  return out;
}

Lights sunrise(Ctx& c) {  // dawn colours from one end to the other
  const std::vector<Color> stops = {rgb(60, 0, 0), rgb(200, 30, 0), rgb(255, 110, 0), rgbww(255, 170, 20, 80, 0),
                                    rgbww(0, 0, 0, 255, 120)};
  const long last = static_cast<long>(stops.size()) - 1;
  Lights out;
  for (long i = 0; i < c.n; i++) {
    const double x = snap(static_cast<double>(i) / std::max(1L, c.n - 1), 40) * last;
    const long k = std::min(static_cast<long>(x), last - 1);
    out.push_back(mix(stops[k], stops[k + 1], x - k));
  }
  return out;
}

using Recipe = Lights (*)(Ctx&);

struct EffectDef {
  const char* id;
  const char* name;
  const char* group;
  Recipe recipe;
  const char* motion;
  long speed;
  long size;               // default size
  const char* sizeLabel;   // what the size slider means, or nullptr
  int colors;              // colours used
  bool palette;            // uses a palette
  bool random;             // has a random element
  const char* about;
};

const EffectDef EFFECTS[] = {
    {"solid", "Solid", "Basics", solid, "static", 5, 50, nullptr, 1, false, false, "One colour, holding still."},
    {"blink", "Blink", "Basics", solid, "flash", 4, 50, nullptr, 1, false, false, "The whole strip flashes on and off."},
    {"strobe", "Strobe", "Basics", solid, "flash", 10, 50, nullptr, 1, false, false, "Blink at full speed."},
    {"breathe", "Breathe", "Basics", solid, "breathe", 4, 50, nullptr, 1, false, false, "The whole strip swells and dims."},
    {"fade", "Fade", "Basics", blocks, "fade", 4, 1, "Run length", 2, false, false, "Fades between two colours."},
    {"tri_fade", "Tri Fade", "Basics", tri_blocks, "fade", 4, 1, "Run length", 3, false, false, "Fades between three colours."},
    {"percent", "Percent", "Basics", percent, "static", 5, 50, "Filled", 2, false, false, "Part of the strip lit, like a level meter."},
    {"spots", "Spots", "Basics", spots, "static", 5, 20, "Spot width", 2, false, false, "Evenly spaced spots, holding still."},
    {"spots_fade", "Spots Fade", "Basics", spots, "breathe", 4, 20, "Spot width", 2, false, false, "Spots that swell and dim."},

    {"chase", "Chase", "Chases", chase, "chase", 6, 15, "Run length", 2, false, false, "Runs of one colour travel over another."},
    {"chase2", "Chase 2", "Chases", blocks, "chase", 6, 15, "Run length", 2, false, false, "Two colours in equal runs, travelling."},
    {"chase3", "Chase 3", "Chases", tri_blocks, "chase", 6, 15, "Run length", 3, false, false, "Three colours in equal runs, travelling."},
    {"bloom", "Bloom", "Chases", bloom, "bloom", 8, 18, "Spacing", 2, false, false, "One colour opens from evenly spaced points until it fills the strip, then closes again."},
    {"theater", "Theater", "Chases", theater, "chase", 5, 15, "Gap", 2, false, false, "Marquee lights: every few lights lit, stepping along."},
    {"theater_rainbow", "Theater Rainbow", "Chases", theater_rainbow, "chase", 5, 15, "Gap", 0, false, false, "Marquee lights in rainbow colours."},
    {"chase_rainbow", "Chase Rainbow", "Chases", chase_rainbow, "chase", 6, 15, "Run length", 1, false, false, "Runs of one colour travel over a rainbow."},
    {"chase_flash", "Chase Flash", "Chases", chase_flash, "chase", 7, 15, "Run length", 1, false, false, "White flashes ride along the colour."},
    {"running", "Running", "Chases", running, "chase", 5, 30, "Wave length", 2, false, false, "Soft waves between two colours roll along."},
    {"saw", "Saw", "Chases", saw, "chase", 5, 30, "Wave length", 2, false, false, "Ramps that rise and drop, rolling along."},
    {"running_dual", "Running Dual", "Chases", running, "swap", 5, 30, "Wave length", 2, false, false, "Waves between two colours that trade places."},
    {"traffic", "Traffic Light", "Chases", traffic, "chase", 4, 20, "Lamp size", 0, false, false, "Red, amber and green lamps moving along."},
    {"police", "Police", "Chases", halves, "swap", 8, 50, nullptr, 2, false, false, "Two halves that swap colours."},
    {"lighthouse", "Lighthouse", "Chases", lighthouse, "chase", 4, 20, "Beam width", 2, false, false, "One beam sweeping round the strip."},
    {"two_dots", "Two Dots", "Chases", two_dots, "chase", 5, 30, "Dot size", 3, false, false, "Two dots of different colours circling."},
    {"loading", "Loading", "Chases", loading, "chase", 5, 40, "Bar length", 1, false, false, "A bar that fades in along its length, moving."},
    {"meteor", "Meteor", "Chases", meteor, "chase", 7, 50, "Tail length", 1, false, false, "One bright head with a fading tail."},
    {"multi_comet", "Multi Comet", "Chases", multi_comet, "chase", 6, 40, "How many", 1, false, false, "Several comets with fading tails."},

    {"rainbow", "Rainbow", "Colour flows", rainbow, "chase", 5, 1, "Rainbows on the strip", 0, false, false, "The colour wheel along the strip, moving."},
    {"colorloop", "Colorloop", "Colour flows", colorloop, "fade", 3, 40, "Bands", 0, false, false, "Wide bands that fade through the colour wheel."},
    {"gradient", "Gradient", "Colour flows", gradient, "chase", 4, 20, "Waves", 2, false, false, "A smooth blend between two colours, moving."},
    {"palette", "Palette", "Colour flows", palette_flow, "chase", 4, 1, "Repeats", 3, true, false, "The chosen palette as a smooth moving band."},
    {"colorful", "Colorful", "Colour flows", colorful, "chase", 5, 20, "Run length", 3, true, false, "The palette in solid blocks, moving."},
    {"colorwaves", "Colorwaves", "Colour flows", colorwaves, "chase", 3, 30, "Repeats", 3, true, false, "The palette with slow swells of brightness."},
    {"pride", "Pride 2015", "Colour flows", pride, "chase", 4, 30, "Rainbows on the strip", 0, false, false, "A rainbow with a rolling shimmer."},
    {"bpm", "Bpm", "Colour flows", bpm, "chase", 7, 40, "Bar length", 3, true, false, "Palette bars with a bright leading edge."},
    {"pacifica", "Pacifica", "Colour flows", pacifica, "chase", 2, 50, "Waves", 0, false, false, "Slow sea swells in blue and green."},
    {"aurora", "Aurora", "Colour flows", aurora, "chase", 2, 50, "Waves", 3, true, false, "Soft drifting curtains of light."},
    {"sunrise", "Sunrise", "Colour flows", sunrise, "static", 5, 50, nullptr, 0, false, false, "Dawn colours from one end to the other."},

    {"twinkle", "Twinkle", "Sparkle", twinkle, "swap", 5, 30, "How many", 2, false, true, "Scattered lights that trade places with the background."},
    {"color_twinkles", "Colortwinkles", "Sparkle", color_twinkles, "fade", 4, 40, "How many", 3, true, true, "Scattered lights in palette colours, fading."},
    {"fairy", "Fairy", "Sparkle", fairy, "breathe", 3, 20, "Gap", 0, false, true, "Warm fairy lights that gently pulse."},
    {"sparkle", "Sparkle", "Sparkle", sparkle, "chase", 9, 20, "How many", 1, false, true, "White sparks racing over the colour."},
    {"glitter", "Glitter", "Sparkle", glitter, "chase", 8, 20, "How many", 3, true, true, "White sparks over the palette band."},
    {"dissolve", "Dissolve", "Sparkle", dissolve, "fade", 4, 50, nullptr, 2, false, true, "Two colours mixed at random, fading into each other."},
    {"random_colors", "Random Colors", "Sparkle", random_colors, "fade", 4, 20, "Run length", 0, false, true, "Random colours that fade into one another."},
    {"candle", "Candle", "Sparkle", candle, "breathe", 6, 20, "Flame size", 0, false, true, "An uneven warm glow that flickers."},
    {"halloween_eyes", "Halloween Eyes", "Sparkle", halloween_eyes, "breathe", 3, 40, "How many", 1, false, true, "Pairs of eyes glowing in the dark."},
};

const EffectDef* findEffect(const std::string& id) {
  for (const auto& def : EFFECTS) {
    if (id == def.id) return &def;
  }
  return nullptr;
}

}  // namespace

const Color DEFAULT_COLORS[3] = {{255, 0, 0, 0, 0}, {0, 0, 0, 0, 0}, {0, 0, 255, 0, 0}};

bool known(const std::string& effect) { return findEffect(effect) != nullptr; }

Result render(const std::string& effect, long n, const Color colors[3], const std::string& palette,
              std::optional<long> size, long long seed, long limit) {
  const EffectDef* def = findEffect(effect);
  if (!def) throw std::invalid_argument("unknown effect '" + effect + "'");
  if (n < 1 || n > 200) throw std::invalid_argument("the strip has 1 to 200 lights");
  Ctx ctx;
  ctx.n = n;
  ctx.c1 = colors[0];
  ctx.c2 = colors[1];
  ctx.c3 = colors[2];
  ctx.size = std::max(1L, std::min(100L, size.value_or(def->size)));
  ctx.rng.reset(new PyRandom(seed));
  for (const auto& p : palettes()) {
    if (palette == p.id) ctx.stops = p.stops;
  }
  if (ctx.stops.empty()) {
    for (int i = 0; i < 3; i++) {
      if (colors[i] != OFF) ctx.stops.push_back(colors[i]);
    }
    if (ctx.stops.empty()) ctx.stops.push_back(ctx.c1);
  }
  Result out;
  out.name = def->name;
  out.lights = proto::reducePalette(def->recipe(ctx), static_cast<int>(std::max(1L, std::min(limit, static_cast<long>(proto::MAX_PALETTE)))));
  out.effect = def->motion;
  out.speed = def->speed;
  return out;
}

void catalog(JsonOut& out) {
  out.beginObject().key("effects").beginArray();
  for (const auto& d : EFFECTS) {
    out.beginObject()
        .field("id", d.id)
        .field("name", d.name)
        .field("group", d.group)
        .field("motion", d.motion)
        .field("speed", d.speed)
        .field("size", d.size)
        .field("size_label", d.sizeLabel)
        .field("colors", d.colors)
        .field("palette", d.palette)
        .field("random", d.random)
        .field("about", d.about)
        .key("start_colors")
        .beginArray();
    if (std::string(d.id) == "bloom") {  // colours the page picks along with it
      for (const Color& c : {rgb(255, 0, 0), rgb(0, 255, 0)}) {
        out.beginArray().value(c[0]).value(c[1]).value(c[2]).value(c[3]).value(c[4]).endArray();
      }
    }
    out.endArray().endObject();
  }
  out.endArray().key("palettes").beginArray();
  out.beginObject().field("id", "").field("name", "My three colours").key("stops").beginArray().endArray().endObject();
  for (const auto& p : palettes()) {
    out.beginObject().field("id", p.id).field("name", p.name).key("stops").beginArray();
    for (const Color& c : p.stops) {
      const bool any = c[0] || c[1] || c[2];
      out.beginArray();
      if (any) out.value(c[0]).value(c[1]).value(c[2]);
      else out.value(255).value(235).value(200);
      out.endArray();
    }
    out.endArray().endObject();
  }
  out.endArray().endObject();
}

}  // namespace wled
