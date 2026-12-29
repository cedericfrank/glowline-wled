// REQ-282 acceptance tests: a cue is drawn on top of what the strip shows, and changes nothing.
// Built and run by cue.test.mjs. One case per promise; each prints "ok <case>" or "FAIL <case> => <why>".
#include "strip.h"

#include <functional>

static std::string why; // first failure of the running case
static void fail(const std::string& s) { if (why.empty()) why = s; }
#define EXPECT(cond, ...) do { if (!(cond)) { char b_[400]; std::snprintf(b_, sizeof(b_), __VA_ARGS__); fail(b_); return; } } while (0)

static const char* const PATTERNS[] = {"pulse", "breathe", "chase", "sweep"};
static const uint32_t EDGE_MS = 300, FRAME_MS = 25;

static std::string cue(const std::string& pattern, const std::string& rgb, const std::string& ms, const std::string& id = "a1") {
  return "{\"type\":\"cue\",\"id\":\"" + id + "\",\"pattern\":\"" + pattern + "\",\"rgb\":" + rgb + ",\"ms\":" + ms + "}";
}

// The same made-up inputs on every run.
static uint32_t seed = 282;
static uint32_t rnd(uint32_t lo, uint32_t hi) { seed = seed * 1664525u + 1013904223u; return lo + (seed >> 8) % (hi - lo + 1); }
static std::string rndRgb() {
  return "[" + std::to_string(rnd(0, 255)) + "," + std::to_string(rnd(0, 255)) + "," + std::to_string(rnd(60, 255)) + "]";
}

// Every pattern, many lengths of cue and strip, off, dim and bright: `check` looks at the finished recording.
static void everyCue(const std::function<void(const Strip&, const std::string&, uint32_t)>& check) {
  static const uint16_t LEDS[] = {30, 144, 297, 480, 601};
  static const uint8_t BRI[] = {0, 13, 128, 255};
  for (const char* p : PATTERNS) {
    for (int i = 0; i < 40 && why.empty(); i++) {
      uint32_t ms = i == 0 ? 1 : i == 1 ? 1000 : i == 2 ? 10000 : rnd(1, 10000);
      Strip s(LEDS[i % 5], BRI[i % 4]);
      s.run(500);
      std::string text = cue(p, i < 6 ? "[255,255,255]" : rndRgb(), std::to_string(ms));
      s.send(text);
      s.run(12000);
      const Answer* a = s.answer("a1");
      EXPECT(a && a->type == "cue_started", "%s: no cue_started", text.c_str());
      check(s, std::string(p) + " " + std::to_string(ms) + " ms, " + std::to_string(s.count) + " LEDs at brightness " + std::to_string(s.bri), ms);
    }
  }
}

// No edge faster than 300 ms: in half that time the strip's light moves by at most half its largest value (60 %
// with a frame's rounding), and never more than that from one frame to the next, however far apart they are.
static void noJump(const Strip& s, const std::string& what) {
  double top = 0;
  for (const Shot& x : s.shots) top = std::fmax(top, x.light());
  for (size_t i = 0; i < s.shots.size(); i++) {
    for (size_t j = i + 1; j < s.shots.size() && (j == i + 1 || s.shots[j].t - s.shots[i].t <= EDGE_MS / 2); j++) {
      double step = std::fabs(s.shots[j].light() - s.shots[i].light()) / top;
      EXPECT(step <= 0.6, "%s: the light jumps by %.0f%% in %u ms", what.c_str(), step * 100, s.shots[j].t - s.shots[i].t);
    }
  }
}

static void refused(const std::string& text, const std::string& id, const char* reason) {
  Strip s(480, 0);
  s.send(text);
  const Answer* a = s.answer(id);
  EXPECT(a, "no answer to %s", text.c_str());
  EXPECT(a->type == "cue_rejected" && a->reason == reason, "%s answered %s", text.c_str(), a->text.c_str());
  s.run(3000);
  EXPECT(!s.lit(), "refused, but it lit the strip: %s", text.c_str());
  EXPECT(s.answers.size() == 1, "%u answers to %s", (unsigned)s.answers.size(), text.c_str());
}

// ---- What it accepts and refuses (rule 4) ----

static void startedOnce() {
  for (const char* p : PATTERNS) {
    for (uint8_t bri : {0, 13, 255}) {
      Strip s(480, bri);
      s.send(cue(p, "[255,160,0]", "3000", "0f8fad5b-d9cb-469f-a165-70867728950e"));
      EXPECT(s.answers.empty(), "%s: answered before anything was drawn", p);
      s.run(5000);
      EXPECT(s.answers.size() == 1, "%s: %u answers, not 1", p, (unsigned)s.answers.size());
      const Answer& a = s.answers[0];
      EXPECT(a.text == "{\"type\":\"cue_started\",\"id\":\"0f8fad5b-d9cb-469f-a165-70867728950e\"}", "%s: answered %s", p, a.text.c_str());
      uint32_t first = 0;
      for (const Shot& x : s.shots) if (x.cue) { first = x.t; break; }
      EXPECT(first && a.t == first, "%s: answered at %u, first drawn at %u", p, a.t, first);
      EXPECT(a.t - 100000 <= 1000, "%s: %u ms until the answer; the server waits 2 s", p, a.t - 100000);
    }
  }
}

static void unknownPattern() {
  for (const char* p : {"solid", "strobe", "PULSE", "pulse ", ""}) refused(cue(p, "[255,0,0]", "3000"), "a1", "unknown_pattern");
  refused("{\"type\":\"cue\",\"id\":\"a1\",\"rgb\":[255,0,0],\"ms\":3000}", "a1", "unknown_pattern");
  refused("{\"type\":\"cue\",\"id\":\"a1\",\"pattern\":2,\"rgb\":[255,0,0],\"ms\":3000}", "a1", "unknown_pattern");
}

static void badColour() {
  for (const char* rgb : {"[256,0,0]", "[0,-1,0]", "[0,0,1.5]", "[\"255\",0,0]", "[true,0,0]", "[null,0,0]", "[255,0]",
                          "[255,0,0,0]", "[]", "\"ff0000\"", "16711680", "{\"r\":255}", "null"})
    refused(cue("pulse", rgb, "3000"), "a1", "bad_args");
  refused("{\"type\":\"cue\",\"id\":\"a1\",\"pattern\":\"pulse\",\"ms\":3000}", "a1", "bad_args");
}

static void badLength() {
  for (const char* ms : {"0", "10001", "-1", "4294967297", "1500.5", "\"3000\"", "true", "null", "[3000]"})
    refused(cue("pulse", "[255,0,0]", ms), "a1", "bad_args");
  refused("{\"type\":\"cue\",\"id\":\"a1\",\"pattern\":\"pulse\",\"rgb\":[255,0,0]}", "a1", "bad_args");
}

static void badId() {
  refused("{\"type\":\"cue\",\"pattern\":\"pulse\",\"rgb\":[255,0,0],\"ms\":3000}", "", "bad_args");
  refused("{\"type\":\"cue\",\"id\":7,\"pattern\":\"pulse\",\"rgb\":[255,0,0],\"ms\":3000}", "", "bad_args");
  refused(cue("pulse", "[255,0,0]", "3000", ""), "", "bad_args");
  refused(cue("pulse", "[255,0,0]", "3000", std::string(37, 'x')), std::string(36, 'x'), "bad_args");
}

static void edgesOfTheLimits() {
  for (const char* ms : {"1", "10000"}) {
    for (const char* rgb : {"[0,0,0]", "[255,255,255]"}) {
      Strip s(480, 0);
      s.send(cue("pulse", rgb, ms, std::string(36, 'x')));
      s.run(500);
      const Answer* a = s.answer(std::string(36, 'x'));
      EXPECT(a && a->type == "cue_started", "ms %s, rgb %s: not played", ms, rgb);
    }
  }
}

// ---- Brightness and timing are the strip's own (rule 3) ----

static void halfBrightAtMost() {
  everyCue([](const Strip& s, const std::string& what, uint32_t) {
    for (const Shot& x : s.shots) if (x.cue) EXPECT(x.brightest() <= 128.01, "%s: an LED at %.0f of 255", what.c_str(), x.brightest());
  });
}

static void gentleEdges() { everyCue([](const Strip& s, const std::string& what, uint32_t) { noJump(s, what); }); }

static void oneSwellASecond() {
  everyCue([](const Strip& s, const std::string& what, uint32_t) {
    double top = 0;
    for (const Shot& x : s.shots) if (x.cue) top = std::fmax(top, x.light());
    uint32_t last = 0;
    bool high = false;
    for (const Shot& x : s.shots) {
      if (!x.cue) continue;
      if (!high && x.light() >= 0.6 * top) {
        EXPECT(!last || x.t - last >= 1000 - FRAME_MS, "%s: two swells %u ms apart", what.c_str(), x.t - last);
        last = x.t;
        high = true;
      } else if (high && x.light() <= 0.4 * top) high = false;
    }
    EXPECT(last, "%s: never lit", what.c_str());
  });
}

static void neverSolid() {
  everyCue([](const Strip& s, const std::string& what, uint32_t) {
    double top = 0;
    for (const Shot& x : s.shots) if (x.cue) top = std::fmax(top, x.brightest());
    uint32_t since = 0;
    double level = 0;
    for (const Shot& x : s.shots) {
      double lo = 1e9, hi = 0;
      for (const Rgb& l : x.leds) { lo = std::fmin(lo, l.max()); hi = std::fmax(hi, l.max()); }
      bool solid = x.cue && hi > 0.05 * top && hi - lo <= 0.05 * top;
      if (!solid) { since = 0; continue; }
      if (!since || std::fabs(hi - level) > 0.05 * top) { since = x.t; level = hi; }
      EXPECT(x.t - since < 750, "%s: one steady colour for %u ms, like a setup light", what.c_str(), x.t - since);
    }
  });
}

static void endsByItself() {
  everyCue([](const Strip& s, const std::string& what, uint32_t ms) {
    uint32_t asked = ms < 1000 ? 1000 : ms, first = 0, last = 0, firstCue = 0, lastCue = 0;
    for (const Shot& x : s.shots) {
      if (x.playing) { if (!first) first = x.t; last = x.t; }
      if (x.cue) { if (!firstCue) firstCue = x.t; lastCue = x.t; }
    }
    uint32_t shown = lastCue - firstCue, all = last - first;
    EXPECT(shown + 100 >= asked && shown <= asked + 100, "%s: the cue took %u ms", what.c_str(), shown);
    EXPECT(all <= asked + 2 * EDGE_MS + 200, "%s: the strip was held for %u ms", what.c_str(), all);
  });
}

static void limiterOff() {
  for (const char* p : PATTERNS) {
    Strip s(480, 0);
    s.limited = false;
    s.send(cue(p, "[255,255,255]", "3000"));
    s.run(5000);
    double top = 0;
    for (const Shot& x : s.shots) top = std::fmax(top, x.brightest());
    EXPECT(s.answer("a1") && s.answer("a1")->type == "cue_started", "%s: no cue_started", p);
    EXPECT(top > 0 && top <= 13.01, "%s: an LED at %.0f of 255 with the current limiter off (13 is 5 %%)", p, top);
  }
}

// ---- What each pattern looks like (the public API page's words) ----

static int swells(const char* pattern, double& top) {
  Strip s(480, 0);
  s.send(cue(pattern, "[255,255,255]", "6000"));
  s.run(8000);
  top = 0;
  for (const Shot& x : s.shots) top = std::fmax(top, x.light());
  int n = 0;
  bool high = false;
  for (const Shot& x : s.shots) {
    for (const Rgb& l : x.leds) if (std::fabs(l.max() - x.leds[0].max()) > 0.01) return -1; // not the whole strip together
    if (!high && x.light() > 0.6 * top) { n++; high = true; }
    else if (high && x.light() < 0.4 * top) high = false;
  }
  return n;
}

static void pulseAndBreathe() {
  double pulseTop, breatheTop;
  int pulse = swells("pulse", pulseTop), breathe = swells("breathe", breatheTop);
  EXPECT(pulse > 0 && breathe > 0, "pulse or breathe doesn't light the whole strip together (%d, %d)", pulse, breathe);
  EXPECT(breathe < pulse, "breathe is no slower: %d swells in 6 s, pulse %d", breathe, pulse);
  EXPECT(breatheTop < 0.9 * pulseTop, "breathe is no softer: %.2f, pulse %.2f", breatheTop, pulseTop);
}

static void chaseRuns() {
  for (uint16_t n : {30, 480}) {
    Strip s(n, 0);
    s.send(cue("chase", "[0,0,255]", "1500"));
    s.run(3000);
    double at = -1;
    bool low = false, high = false;
    for (const Shot& x : s.shots) {
      double sum = 0, moment = 0;
      int lit = 0;
      for (uint16_t i = 0; i < n; i++) { double v = x.leds[i].max(); sum += v; moment += v * i; lit += v > 0; }
      if (sum < 1) continue;
      EXPECT(lit <= n / 3 + 1, "%d of %u LEDs lit: not a short light", lit, n);
      double middle = moment / sum;
      EXPECT(middle >= at - 1, "the light runs backwards, from LED %.0f to %.0f", at, middle);
      at = std::fmax(at, middle);
      low |= middle < n * 0.2;
      high |= middle > n * 0.8;
    }
    EXPECT(low && high, "the light doesn't run the whole %u LEDs", n);
  }
}

static void sweepFills() {
  for (uint16_t n : {30, 480}) {
    Strip s(n, 0);
    s.send(cue("sweep", "[0,255,0]", "1500"));
    s.run(3000);
    int most = 0;
    bool half = false, whole = false;
    for (const Shot& x : s.shots) {
      int lit = 0;
      for (uint16_t i = 0; i < n; i++) lit += x.leds[i].max() > 0;
      for (uint16_t i = 1; i < n; i++) EXPECT(x.leds[i].max() <= x.leds[i - 1].max() + 0.51, "LED %u is brighter than the one before it", i);
      if (!whole) EXPECT(lit >= most, "the fill goes back from %d to %d LEDs", most, lit);
      most = lit > most ? lit : most;
      half |= !whole && lit > n / 3 && lit < n * 2 / 3;
      whole |= lit == n;
    }
    EXPECT(half && whole, "the colour doesn't fill the %u LEDs step by step", n);
  }
}

static void wholeLength() {
  for (const char* p : PATTERNS) {
    for (uint16_t n : {1, 2, 7, 30, 480, 601}) {
      Strip s(n, 0);
      s.send(cue(p, "[255,255,255]", "3000"));
      s.run(5000);
      EXPECT(s.answer("a1") && s.answer("a1")->type == "cue_started", "%s: no cue_started", p);
      noJump(s, std::string(p) + " on " + std::to_string(n) + " LEDs");
      for (uint16_t i = 0; i < n; i++) {
        double top = 0;
        for (const Shot& x : s.shots) top = std::fmax(top, x.leds[i].max());
        EXPECT(top >= 20, "%s: LED %u of %u never lights", p, i, n);
      }
    }
  }
}

// ---- It changes nothing (rules 1, 2, 5) ----

static void offStaysOff() {
  everyCue([](const Strip& s, const std::string& what, uint32_t) {
    if (s.bri) return;
    size_t last = 0;
    for (size_t i = 0; i < s.shots.size(); i++) {
      const Shot& x = s.shots[i];
      if (x.playing) last = i;
      EXPECT(x.cue || x.brightest() == 0, "%s: the off strip's own picture showed", what.c_str());
    }
    EXPECT(s.shots[last].cue && s.shots[last].brightest() == 0, "%s: the cue's last frame isn't dark", what.c_str());
    for (size_t i = last; i < s.shots.size(); i++) EXPECT(s.shots[i].brightest() == 0, "%s: lit after the cue", what.c_str());
  });
}

static void viewComesBack() {
  everyCue([](const Strip& s, const std::string& what, uint32_t) {
    for (const Shot& x : s.shots) EXPECT(x.cue || x.bri <= s.bri, "%s: the view shown at %u", what.c_str(), x.bri);
    const Shot& x = s.shots.back();
    EXPECT(!x.playing && x.bri == s.bri, "%s: ends at %u", what.c_str(), x.bri);
  });
}

static void changeMidCueStands() {
  struct { uint8_t before, after; } const CASES[] = {{128, 200}, {0, 90}, {128, 0}, {13, 255}};
  for (const char* p : PATTERNS) {
    for (auto c : CASES) {
      Strip s(480, c.before);
      s.send(cue(p, "[255,160,0]", "3000"));
      s.run(1500);
      s.bri = c.after; // a glow, or on or off from the app
      uint32_t from = s.now;
      s.run(4000);
      EXPECT(s.answer("a1") && s.answer("a1")->type == "cue_started", "%s: no cue_started", p);
      for (const Shot& x : s.shots) {
        if (x.t <= from || x.cue) continue;
        EXPECT(x.bri <= c.after, "%s: the old brightness %u came back at %u, now %u", p, c.before, x.bri, c.after);
      }
      EXPECT(!s.shots.back().playing && s.shots.back().bri == c.after, "%s: ends at %u, not %u", p, s.shots.back().bri, c.after);
      noJump(s, std::string(p) + " with a change mid-cue");
    }
  }
}

static void newCueReplaces() {
  for (uint32_t i = 0; i < 12; i++) {
    uint32_t at = (const uint32_t[]){50, 200, 700, 1000, 2900, 3500}[i % 6];
    Strip s(480, i < 6 ? 0 : 128); // off: nothing brighter hides a jump
    s.send(cue("pulse", "[255,0,0]", "3000", "one"));
    s.run(at);
    s.send(cue("sweep", "[0,255,0]", "2000", "two"));
    uint32_t sent = s.now;
    s.run(6000);
    EXPECT(s.answerCount("one") == 1 && s.answerCount("two") == 1, "sent %u ms in: %d and %d answers, not 1 each", at, s.answerCount("one"), s.answerCount("two"));
    EXPECT(s.answer("two")->type == "cue_started", "sent %u ms in: the new cue wasn't played", at);
    bool redSeen = false, greenSeen = false;
    for (const Shot& x : s.shots) {
      if (!x.cue) continue;
      double r = 0, g = 0;
      for (const Rgb& l : x.leds) { r += l.r; g += l.g; }
      redSeen |= r > 0;
      greenSeen |= g > 0;
      EXPECT(!(r > 0 && g > 0), "sent %u ms in: both cues at once", at);
      EXPECT(!(greenSeen && r > 0), "sent %u ms in: the old cue came back", at);
      EXPECT(!(r > 0 && x.t > sent + EDGE_MS + 2 * FRAME_MS), "sent %u ms in: the old cue kept playing", at);
    }
    EXPECT(greenSeen, "sent %u ms in: the new cue never showed", at);
    EXPECT(!redSeen || s.answer("one")->type == "cue_started", "sent %u ms in: shown, but answered %s", at, s.answer("one")->text.c_str());
    noJump(s, "a second cue " + std::to_string(at) + " ms in");
  }
  // Three at once: only the last is drawn, and each still gets its one answer.
  Strip s(480, 0);
  s.send(cue("pulse", "[255,0,0]", "3000", "one"));
  s.run(700);
  s.send(cue("pulse", "[0,255,0]", "3000", "two"));
  s.send(cue("pulse", "[0,0,255]", "3000", "three"));
  s.run(6000);
  EXPECT(s.answerCount("two") == 1 && s.answer("two")->reason == "busy", "a cue that was never drawn isn't answered busy");
  EXPECT(s.answerCount("three") == 1 && s.answer("three")->type == "cue_started", "the last of three cues wasn't played");
}

static void busyStrip() {
  Strip s(480, 128);
  s.busy = true;
  s.send(cue("pulse", "[255,0,0]", "3000"));
  s.run(2000);
  s.busy = false;
  s.run(3000);
  EXPECT(s.answers.size() == 1 && s.answers[0].type == "cue_rejected" && s.answers[0].reason == "busy", "not answered busy");
  EXPECT(!s.lit(), "it lit the strip, then or later");
  Strip b(480, 128); // a message that can never work says so, busy or not
  b.busy = true;
  b.send(cue("nope", "[255,0,0]", "3000"));
  EXPECT(b.answers.size() == 1 && b.answers[0].reason == "unknown_pattern", "an unknown pattern on a busy strip is answered wrongly");
  // Something else takes the strip mid-cue: the cue lets go at once and doesn't come back.
  Strip t(480, 128);
  t.send(cue("pulse", "[255,0,0]", "5000"));
  t.run(1200);
  EXPECT(t.lit(), "the cue didn't play");
  t.busy = true;
  uint32_t from = t.now;
  t.run(1000);
  t.busy = false;
  t.run(5000);
  for (const Shot& x : t.shots) EXPECT(x.t <= from || (!x.playing && x.bri == 128), "the cue kept the strip after something else took it");
}

static void blockedLoop() {
  for (const char* p : PATTERNS) {
    for (uint32_t i = 0; i < 10; i++) {
      uint32_t at = (const uint32_t[]){100, 500, 900, 1600, 3200}[i % 5];
      uint8_t bri = i < 5 ? 0 : 200;
      Strip s(480, bri);
      s.send(cue(p, "[255,255,255]", "3000"));
      s.run(at);
      s.stall(3000);
      s.run(6000);
      EXPECT(s.answer("a1") && s.answer("a1")->type == "cue_started", "%s: no cue_started", p);
      noJump(s, std::string(p) + ", blocked for 3 s after " + std::to_string(at) + " ms");
      EXPECT(!s.shots.back().playing && s.shots.back().bri == bri, "%s: still playing after a 3 s block", p);
    }
  }
}

int main() {
  struct { const char* name; void (*run)(); } const CASES[] = {
    {"a good cue plays and is answered once, with its id, when its first frame is drawn", startedOnce},
    {"an unknown pattern is refused and lights nothing", unknownPattern},
    {"a color that isn't three whole numbers from 0 to 255 is refused", badColour},
    {"a length of 0, over 10 s or not a whole number is refused", badLength},
    {"a missing, empty or too long id is refused", badId},
    {"the smallest and largest allowed values play", edgesOfTheLimits},
    {"no LED goes over half brightness", halfBrightAtMost},
    {"the light never jumps: every edge takes 300 ms or more", gentleEdges},
    {"it never swells more than once a second", oneSwellASecond},
    {"it never holds one steady color, as the setup lights do", neverSolid},
    {"it ends by itself, on time, within 10 s plus the hand-over", endsByItself},
    {"with the current limiter off it stays at 5 % brightness", limiterOff},
    {"pulse and breathe light the whole strip together; breathe is slower and softer", pulseAndBreathe},
    {"chase is a short light that runs from one end to the other", chaseRuns},
    {"sweep fills the strip from one end to the other", sweepFills},
    {"every LED of the set length is used, from 1 to 601 LEDs", wholeLength},
    {"an off strip lights for the cue only and ends on a dark frame", offStaysOff},
    {"a lit strip gets its own picture back at its own brightness", viewComesBack},
    {"a glow, an on or an off that arrives mid-cue stands", changeMidCueStands},
    {"a new cue replaces the one playing, gently, and each gets one answer", newCueReplaces},
    {"busy: refused while something else has the strip, and the cue lets go if that starts mid-cue", busyStrip},
    {"a 3 s hang of the board mid-cue causes no jump, and the cue still ends", blockedLoop},
  };
  int failures = 0;
  for (const auto& c : CASES) {
    why.clear();
    c.run();
    if (why.empty()) std::printf("ok %s\n", c.name);
    else { std::printf("FAIL %s => %s\n", c.name, why.c_str()); failures++; }
  }
  return failures ? 1 : 0;
}
