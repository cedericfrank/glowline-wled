// REQ-282, after the review of 2026-12-29: what a cue does to the power supply, in mA.
//
// strip.h measures light. The supply sees something else: WLED applies gamma, then brightness, then
// its current limiter clips what is over the limit (bus_manager.cpp applyABL()). A ramp that aims far
// above the limit has all its real rise in the first frame or two. This model copies those three steps.
// It also covers a cue that gets no frames: it must still end, or the board never reconnects.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>

#include <ArduinoJson-v6.h>
#include "../../../glowline_apicue.h"

using namespace GlowlineApiCue;

static const uint32_t FRAME = 23;       // FRAMETIME_FIXED
static const uint32_t MA_PER_LED = 55;
static const uint32_t LIMIT = 2500 - 120; // the kit's limit less WLED's share for the chip (MA_FOR_ESP)
// The start-up light that restarted a bench board, removed in 1.17.0, rose 304 mA in a frame in this model.
static const double MAX_RISE = 300;

static uint8_t gamma8(uint8_t v) { return (uint8_t)(std::pow(v / 255.0, 2.2) * 255 + 0.5); }
static uint32_t gammaSum(uint32_t c) { return gamma8((c >> 16) & 0xFF) + gamma8((c >> 8) & 0xFF) + gamma8(c & 0xFF); }
// What an LED's three channels add up to after gamma and color_fade(c, bri, true) (colors.cpp), its rounding included.
static uint32_t fadedSum(uint32_t c, uint8_t bri) {
  uint8_t v[3] = {gamma8((c >> 16) & 0xFF), gamma8((c >> 8) & 0xFF), gamma8(c & 0xFF)};
  uint32_t keep = (std::max(v[0], std::max(v[1], v[2])) >> 2) + 1, sum = 0;
  if (bri == 0) return 0;
  for (uint8_t x : v) sum += bri == 255 ? x : ((x * bri + 0x7Fu) >> 8) | (x > keep ? 1 : 0);
  return sum;
}

// Before the fix the player had neither of these: a frame goes out as draw() says, and nothing ends a cue but frames.
template <class P> static auto fit(const P& p, const Frame& f, uint8_t viewBri, uint64_t viewSum, uint16_t n, int)
    -> decltype(p.underLimit(f, viewBri, viewSum, n, MA_PER_LED, LIMIT, gamma8)) {
  return p.underLimit(f, viewBri, viewSum, n, MA_PER_LED, LIMIT, gamma8);
}
template <class P> static uint8_t fit(const P&, const Frame& f, uint8_t, uint64_t, uint16_t, long) { return f.bri; }
template <class P> static auto overdue(P& p, uint32_t now, int) -> decltype(p.overdue(now)) { return p.overdue(now); }
template <class P> static bool overdue(P&, uint32_t, long) { return false; }

struct Result { double rise = 0, top = 0; uint8_t cueBri = 0; uint32_t frames = 0; };

static void offer(Player& p, const char* pattern, uint32_t rgb, uint32_t ms) {
  StaticJsonDocument<512> doc;
  doc["type"] = "cue"; doc["id"] = "a"; doc["pattern"] = pattern; doc["ms"] = ms;
  JsonArray c = doc.createNestedArray("rgb");
  c.add((rgb >> 16) & 0xFF); c.add((rgb >> 8) & 0xFF); c.add(rgb & 0xFF);
  p.offer(doc.as<JsonObjectConst>(), false);
}

// One cue on a strip of n LEDs showing `view` at `bri`, in mA per frame.
static Result play(uint16_t n, uint32_t view, uint8_t bri, const char* pattern, uint32_t rgb, uint32_t ms) {
  Player p;
  Result r;
  offer(p, pattern, rgb, ms);
  double last = -1;
  uint64_t viewSum = (uint64_t)gammaSum(view) * n;
  for (uint32_t now = 1000; now < 1000 + ms + 2000; now += FRAME) {
    Frame f{false, bri};
    bool on = p.draw(now, false, bri, true, f);
    uint8_t out = on ? fit(p, f, bri, viewSum, n, 0) : bri;
    uint64_t sum = 0;
    for (uint16_t i = 0; i < n; i++) {
      uint32_t c = on && f.cue ? p.colourAt(i, n) : view;
      sum += fadedSum(c, out);
    }
    double mA = std::fmin((double)sum * MA_PER_LED / 765 + n, LIMIT);
    if (last >= 0) r.rise = std::fmax(r.rise, mA - last);
    if (on && f.cue) { r.top = std::fmax(r.top, mA); r.cueBri = out; }
    last = mA;
    r.frames++;
  }
  return r;
}

static int failures = 0;
static void check(bool ok, const char* name, const std::string& why) {
  if (ok) std::printf("ok %s\n", name); else { std::printf("FAIL %s => %s\n", name, why.c_str()); failures++; }
}

int main() {
  const char* PATTERNS[] = {"pulse", "breathe", "chase", "sweep"};
  const uint32_t COLOURS[] = {0xFFFFFF, 0xFFA000, 0x0000FF, 0x202020}, LENGTHS[] = {1000, 2000, 5000, 10000};
  const uint16_t COUNTS[] = {30, 297, 480, 601};
  char msg[200];

  double worst = 0; std::string what;
  for (uint16_t n : COUNTS) for (uint32_t view : COLOURS) for (uint8_t bri : {13, 128, 255}) {
    double rise = play(n, view, bri, "breathe", 0x0000FF, 3000).rise;
    if (rise > worst) { worst = rise; std::snprintf(msg, sizeof(msg), "%.0f mA in one frame: %u LEDs, picture %06X at brightness %u", rise, n, view, bri); what = msg; }
  }
  check(worst <= MAX_RISE, "the strip's own picture comes back without a step in current", what);

  worst = 0; what = "";
  for (uint16_t n : COUNTS) for (const char* p : PATTERNS) for (uint32_t c : COLOURS) for (uint32_t ms : LENGTHS) {
    double rise = play(n, 0, 0, p, c, ms).rise;
    if (rise > worst) { worst = rise; std::snprintf(msg, sizeof(msg), "%.0f mA in one frame: %s %06X for %u ms on %u LEDs", rise, p, c, ms, n); what = msg; }
  }
  check(worst <= MAX_RISE, "no cue makes a step in current, whatever its pattern, color and length", what);

  what = "";
  for (const char* p : PATTERNS) {
    Result r = play(480, 0, 0, p, 0xFFFFFF, 5000);
    // breathe and chase use less than the limit by design; pulse and sweep must still reach nearly all of it
    double least = p[0] == 'p' || p[0] == 's' ? 0.85 * LIMIT : p[0] == 'b' ? 0.6 * LIMIT : 480 + 300;
    if (r.top < least) { std::snprintf(msg, sizeof(msg), "%s only reaches %.0f mA", p, r.top); what = msg; }
  }
  check(what.empty(), "a white cue is still as bright as the limit allows", what);

  what = "";
  for (const char* p : PATTERNS) if (play(30, 0, 0, p, 0x0000FF, 3000).cueBri != CUE_BRI) what = std::string(p) + " is dimmed on a short strip";
  check(what.empty(), "a cue that stays under the limit is not dimmed", what);

  {
    Player p; Frame f; uint32_t now = 4294960000u; // the clock wraps during this one
    offer(p, "pulse", 0xFF0000, 10000);
    bool early = false, late = false;
    for (uint32_t t = 0; t <= 20000; t += 100) {
      if (overdue(p, now + t, 0)) { if (t < 11000) early = true; else late = true; p.stop(); }
    }
    check(!early && late && !p.active(), "a cue that gets no frames still ends, within 20 s", early ? "cut off early" : "it never ended");
    early = false;
    offer(p, "pulse", 0xFF0000, 10000);
    for (uint32_t t = 0; t <= 12000; t += FRAME) { p.draw(t, false, 128, true, f); if (overdue(p, t, 0)) early = true; }
    // the first draw belongs to a new cue, so its time starts again
    check(!early && !p.active(), "a normal 10 s cue is never cut short", "cut short");
  }
  return failures ? 1 : 0;
}
