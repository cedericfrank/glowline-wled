#pragma once
// Cue (REQ-282, lumen-shared contracts/firmware.md "cue"): a short light signal the server asks for,
// drawn on top of whatever the strip shows, after which the strip carries on as if nothing happened.
// Not the boot cue (glowline_cue.h).
//
// This file knows nothing of WLED's state and can't change it: it says what one frame looks like and
// how bright it goes out, and GlowlineUsermod::drawCue() applies that to that frame only.
//   strip lit:  its picture dims out over 0.3 s -> the cue -> the picture comes back over 0.3 s
//   strip off:  the cue, whose last frame is dark
// Timing and brightness are fixed here, never taken from the message: every edge is a ramp and no
// pattern holds a solid colour. A hard ~2 A step once restarted a board on its 5 V brick (REQ-140),
// and solid orange, green and red mean setup states. The message's `ms` sets only the length.
//
// Pure logic, tested on the host: usermods/glowline/test/acceptance/REQ-282/ (npm test).
// Include ArduinoJson (wled.h) first.

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

namespace GlowlineApiCue {

static const uint8_t CUE_BRI = 128;       // 50 %, as the boot cue; the current limiter works on top of it
static const uint8_t NO_LIMITER_BRI = 13; // 5 % when the current limiter is off
static constexpr float BREATHE_LEVEL = 0.7f; // softer than the others
static const uint32_t MIN_MS = 1000;      // a shorter cue plays this long: less can't fade in and out gently
static const uint32_t MAX_MS = 10000;
static const uint32_t FADE_MS = 300;      // the strip's own picture out and in, and a replaced cue out
// The most a cue moves on between two frames. The loop can hang for a second or more (TLS, a flash
// write); the cue then goes on from where it was instead of jumping, which would be a hard step.
static const uint32_t MAX_STEP_MS = 50;
// A cue that is still going after this gets no frames, or very slow ones. It is ended, because the
// board doesn't reconnect, report or save while one plays.
static const uint32_t MAX_TOTAL_MS = 15000;
static const size_t ID_MAX = 36;

struct Frame {
  bool cue;    // paint colourAt() over the whole strip; false: leave WLED's picture
  uint8_t bri; // output brightness, for this frame only
};

class Player {
 public:
  // One {"type":"cue",...} message. Every message gets exactly one answer (takeAnswer()): a refusal
  // now, or cue_started once the cue's first frame is drawn. A new cue replaces the one playing.
  void offer(JsonObjectConst msg, bool busy) {
    Cue c;
    const char* id = msg["id"].is<const char*>() ? msg["id"].as<const char*>() : "";
    copyId(c.id, id);
    const char* reason = parse(msg, id, c);
    if (!reason && busy) reason = "busy";
    if (reason) { answer(c.id, reason); return; }
    timed = false;
    switch (phase) {
      case Phase::IDLE:     cur = c; fade = FADE_MS; fresh = true; phase = Phase::VIEW_OUT; return;
      case Phase::VIEW_IN:  cur = c; phase = Phase::VIEW_OUT; return; // dims out again from where it is
      case Phase::VIEW_OUT: answer(cur.id, "busy"); cur = c; return;  // the first one was never drawn
      case Phase::PLAY:     next = c; cut = FADE_MS; phase = Phase::CUT; return;
      case Phase::CUT:      answer(next.id, "busy"); next = c; return;
    }
  }

  bool active() const { return phase != Phase::IDLE; }

  // Something else takes the strip: the cue ends here and doesn't come back.
  void stop() {
    if (phase == Phase::VIEW_OUT) answer(cur.id, "busy");
    if (phase == Phase::CUT) answer(next.id, "busy");
    phase = Phase::IDLE;
  }

  // Every turn of the main loop: true once the newest cue has had the strip for longer than any cue can last.
  bool overdue(uint32_t now) {
    if (phase == Phase::IDLE) return false;
    if (!timed) { since = now; timed = true; }
    return now - since > MAX_TOTAL_MS;
  }

  // Once per frame. viewBri: WLED's own output brightness now, 0 = off. False: no cue, WLED's picture
  // goes out at viewBri.
  bool draw(uint32_t now, bool busy, uint8_t viewBri, bool limited, Frame& f) {
    if (busy) stop();
    if (phase == Phase::IDLE) return false;
    uint32_t dt = fresh ? 0 : now - lastAt;
    if (dt > MAX_STEP_MS) dt = MAX_STEP_MS;
    fresh = false;
    lastAt = now;

    if (phase == Phase::VIEW_OUT) {
      fade = viewBri && fade > dt ? fade - dt : 0;
      if (fade) return drawView(f, viewBri);
      play(cur);
    } else if (phase == Phase::PLAY && t >= cur.ms) { // its dark last frame is out
      fade = 0;
      phase = Phase::VIEW_IN;
    } else if (phase != Phase::VIEW_IN) {
      t = t + dt < cur.ms ? t + dt : cur.ms;
      if (phase == Phase::CUT) {
        cut = cut > dt ? cut - dt : 0;
        if (!cut) play(next);
      }
    }
    if (phase == Phase::VIEW_IN) {
      fade += dt;
      if (viewBri && fade < FADE_MS) return drawView(f, viewBri);
      phase = Phase::IDLE;
      return false;
    }
    shape();
    f.cue = true;
    f.bri = limited ? CUE_BRI : NO_LIMITER_BRI;
    return true;
  }

  // The brightness to send draw()'s frame out at: f.bri, scaled so that a ramp ends where the current
  // limiter would clip it. WLED clips after brightness (bus_manager.cpp applyABL()): full white on 480
  // LEDs meets 2500 mA at brightness 18 of 255, so a ramp to 255 would be a 1.9 A step in one frame.
  // viewSum: r + g + b of WLED's picture, all LEDs, after gamma. budget: mA for the n LEDs.
  template <class Gamma>
  uint8_t underLimit(const Frame& f, uint8_t viewBri, uint64_t viewSum, uint16_t n, uint32_t mAPerLed,
                     uint32_t budget, Gamma gamma) const {
    if (!f.cue) {
      uint8_t top = ceiling(viewSum, n, mAPerLed, budget);
      return top < viewBri ? f.bri * top / viewBri : f.bri;
    }
    // The cue at its fullest, so one figure holds for all of it. Chase lights an eighth of the strip.
    float level = cur.pattern == Pattern::BREATHE ? BREATHE_LEVEL : 1;
    uint64_t sum = gamma((uint8_t)(cur.r * level)) + gamma((uint8_t)(cur.g * level)) + gamma((uint8_t)(cur.b * level));
    sum *= cur.pattern == Pattern::CHASE ? n / 8 + 1 : n;
    uint8_t top = ceiling(sum, n, mAPerLed, budget);
    return top < f.bri ? top : f.bri;
  }

  // Colour (0xRRGGBB) of LED i of n in the frame draw() just described.
  uint32_t colourAt(uint16_t i, uint16_t n) const {
    float level = gain;
    float w = n > 8 ? n / 8.0f : 1; // chase: the light's reach to either side; sweep: its soft front
    if (cur.pattern == Pattern::CHASE) {
      float at = n > 1 ? w / 2 + run * (n - 1 - w) : 0;
      level *= clamp01(1 - fabsf(i - at) / w);
    } else if (cur.pattern == Pattern::SWEEP) {
      level *= clamp01((run * (n - 1 + w) - i) / w);
    }
    return ((uint32_t)(cur.r * level) << 16) | ((uint32_t)(cur.g * level) << 8) | (uint32_t)(cur.b * level);
  }

  // The next message for the server, if one is waiting. 112 bytes hold any of them.
  bool takeAnswer(char* buf, size_t size) {
    if (!waiting) return false;
    if (answers[0].reason) {
      snprintf(buf, size, "{\"type\":\"cue_rejected\",\"id\":\"%s\",\"reason\":\"%s\"}", answers[0].id, answers[0].reason);
    } else {
      snprintf(buf, size, "{\"type\":\"cue_started\",\"id\":\"%s\"}", answers[0].id);
    }
    waiting--;
    for (uint8_t i = 0; i < waiting; i++) answers[i] = answers[i + 1];
    return true;
  }

 private:
  enum class Pattern : uint8_t { PULSE, BREATHE, CHASE, SWEEP };
  // VIEW_OUT: the strip's picture dims out. CUT: the playing cue fades out for `next`. VIEW_IN: the picture returns.
  enum class Phase : uint8_t { IDLE, VIEW_OUT, PLAY, CUT, VIEW_IN };
  struct Cue { char id[ID_MAX + 1]; Pattern pattern; uint8_t r, g, b; uint32_t ms; };
  struct Answer { char id[ID_MAX + 1]; const char* reason; }; // reason null: cue_started

  Phase phase = Phase::IDLE;
  Cue cur = {}, next = {};
  uint32_t t = 0;      // how far the cue is, ms
  uint32_t fade = 0;   // the strip's picture: 0 = dark, FADE_MS = full
  uint32_t cut = 0;    // the replaced cue: FADE_MS = full, 0 = gone
  uint32_t lastAt = 0;
  uint32_t since = 0;  // overdue(): when it first saw the newest cue
  bool timed = false;
  bool fresh = true;   // no frame yet, so no time has passed
  float gain = 0, run = 0; // this frame: the level, and how far along the strip (0-1)
  Answer answers[4] = {};
  uint8_t waiting = 0;

  void play(const Cue& c) {
    cur = c;
    t = 0;
    phase = Phase::PLAY;
    answer(cur.id, nullptr);
  }

  bool drawView(Frame& f, uint8_t viewBri) const {
    f.cue = false;
    f.bri = (uint8_t)(viewBri * fade / FADE_MS);
    return true;
  }

  // The brightness at which LEDs adding up to `sum` meet the limit, by WLED's own estimate: each LED
  // takes 1 mA, plus its share of mAPerLed (r + g + b = 765 is all of it).
  static uint8_t ceiling(uint64_t sum, uint16_t n, uint32_t mAPerLed, uint32_t budget) {
    if (!sum || !mAPerLed) return 255;
    if (budget <= n) return 1;
    uint64_t top = (uint64_t)(budget - n) * 765 * 255 / (sum * mAPerLed);
    return top > 255 ? 255 : top < 1 ? 1 : (uint8_t)top;
  }

  static float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

  // Whole swells or passes only, each near `target` ms (1000 at least), so a cue always ends dark.
  uint32_t period(uint32_t target) const {
    uint32_t n = (cur.ms + target / 2) / target;
    return cur.ms / (n ? n : 1);
  }

  static float swell(uint32_t at, uint32_t p) { return (1 - cosf(6.2831853f * (at % p) / p)) / 2; }

  // The part of the pattern that is the same for every LED of this frame.
  void shape() {
    gain = 0;
    run = 0;
    if (t >= cur.ms) return; // the last frame is dark
    switch (cur.pattern) {
      case Pattern::PULSE:   gain = swell(t, period(1500)); break;
      case Pattern::BREATHE: gain = BREATHE_LEVEL * swell(t, period(3000)); break;
      case Pattern::CHASE: { // fades in, runs, fades out
        uint32_t p = period(1500), x = t % p;
        gain = clamp01((x < p - x ? x : p - x) / 350.0f);
        run = clamp01((x - 150.0f) / (p - 300.0f));
        break;
      }
      case Pattern::SWEEP: { // fills for 60 % of the time and starts to fade as soon as it is full
        uint32_t p = period(2000), x = t % p;
        float fill = p * 0.6f;
        run = clamp01(x / fill);
        gain = x <= fill ? 1 : 1 - (x - fill) / (p - fill);
        break;
      }
    }
    if (phase == Phase::CUT) gain = gain * cut / FADE_MS;
  }

  void answer(const char* id, const char* reason) {
    if (waiting == sizeof(answers) / sizeof(answers[0])) return; // can't happen: taken after every message and frame
    memcpy(answers[waiting].id, id, ID_MAX + 1);
    answers[waiting++].reason = reason;
  }

  // As the other messages' ids: without quotes, backslashes and control characters, which would break the answer.
  static void copyId(char* out, const char* in) {
    size_t n = 0;
    for (; *in && n < ID_MAX; in++) {
      if (*in != '"' && *in != '\\' && (uint8_t)*in >= 0x20) out[n++] = *in;
    }
    out[n] = 0;
  }

  // Null, or why the message is refused.
  static const char* parse(JsonObjectConst msg, const char* id, Cue& c) {
    const char* p = msg["pattern"].is<const char*>() ? msg["pattern"].as<const char*>() : "";
    if (strcmp(p, "pulse") == 0) c.pattern = Pattern::PULSE;
    else if (strcmp(p, "breathe") == 0) c.pattern = Pattern::BREATHE;
    else if (strcmp(p, "chase") == 0) c.pattern = Pattern::CHASE;
    else if (strcmp(p, "sweep") == 0) c.pattern = Pattern::SWEEP;
    else return "unknown_pattern";
    if (!c.id[0] || strlen(id) > ID_MAX) return "bad_args";
    // is<uint8_t>() and is<uint16_t>() are true for whole numbers in range only.
    JsonArrayConst rgb = msg["rgb"].as<JsonArrayConst>();
    if (rgb.size() != 3) return "bad_args";
    for (JsonVariantConst v : rgb) if (!v.is<uint8_t>()) return "bad_args";
    if (!msg["ms"].is<uint16_t>()) return "bad_args";
    c.r = rgb[0];
    c.g = rgb[1];
    c.b = rgb[2];
    c.ms = msg["ms"];
    if (c.ms < 1 || c.ms > MAX_MS) return "bad_args";
    if (c.ms < MIN_MS) c.ms = MIN_MS;
    return nullptr;
  }
};

} // namespace GlowlineApiCue
