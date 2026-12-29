#pragma once
// A pretend strip for the REQ-282 tests: takes the server's messages as text, draws a frame every
// 25 ms the way WLED does, and records what every LED shows and what the strip answers.
//
// It drives usermods/glowline/glowline_apicue.h (the cue's pure logic) the way glowline.cpp will:
//   Player::offer(msg, busy)      one parsed {"type":"cue",...} message
//   Player::draw(now, busy, viewBri, limited, frame)
//                                 once per frame; false = no cue, WLED's own picture at viewBri.
//                                 frame.cue: paint colourAt(i, n), else leave WLED's picture;
//                                 frame.bri: the output brightness, for this frame only
//   Player::takeAnswer(buf, size) the next message for the server, if one is waiting
// Until that file exists the strip does what 1.19.5 does with a cue: nothing, and no answer.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <ArduinoJson-v6.h> // WLED's own copy (cue.test.mjs gives its folder)

#if __has_include("../../../glowline_apicue.h")
#include "../../../glowline_apicue.h"
#else
namespace GlowlineApiCue {
struct Frame { bool cue; uint8_t bri; };
class Player {
 public:
  void offer(JsonObjectConst, bool) {}
  bool draw(uint32_t, bool, uint8_t, bool, Frame&) { return false; }
  uint32_t colourAt(uint16_t, uint16_t) const { return 0; }
  bool takeAnswer(char*, size_t) { return false; }
};
}
#endif

struct Rgb { double r, g, b; double max() const { return std::fmax(r, std::fmax(g, b)); } };

struct Shot {                // one drawn frame
  uint32_t t;
  bool playing, cue;         // the cue has the strip; the cue's own colours are on it
  uint8_t bri;               // output brightness of this frame
  std::vector<Rgb> leds;     // what each LED puts out, 0-255 per channel, brightness included
  double light() const {     // the whole strip's load, 1 = every LED full white
    double sum = 0;
    for (const Rgb& l : leds) sum += l.r + l.g + l.b;
    return sum / (765.0 * leds.size());
  }
  double brightest() const { double m = 0; for (const Rgb& l : leds) m = std::fmax(m, l.max()); return m; }
};

struct Answer { uint32_t t; std::string type, id, reason, text; };

class Strip {
 public:
  uint16_t count;
  uint8_t bri;               // WLED's own brightness, 0 = off
  Rgb view{255, 255, 255};   // WLED's own picture: one colour is enough
  bool limited = true;       // the current limiter is on
  bool busy = false;         // boot cue, burn-in, setup pulse, OTA or realtime
  uint32_t now = 100000;
  std::vector<Shot> shots;
  std::vector<Answer> answers;

  Strip(uint16_t n, uint8_t brightness) : count(n), bri(brightness) {}

  void send(const std::string& text) {
    DynamicJsonDocument doc(1024);
    if (deserializeJson(doc, text)) { std::printf("bad test message: %s\n", text.c_str()); std::exit(2); }
    player.offer(doc.as<JsonObjectConst>(), busy);
    drain();
  }

  void run(uint32_t ms) { for (uint32_t end = now + ms; now < end;) { now += 25; frame(); } }

  // The main loop is blocked: time passes and nothing is drawn.
  void stall(uint32_t ms) { now += ms; }

  const Answer* answer(const std::string& id) const {
    for (const Answer& a : answers) if (a.id == id) return &a;
    return nullptr;
  }
  int answerCount(const std::string& id) const {
    int n = 0;
    for (const Answer& a : answers) n += a.id == id;
    return n;
  }
  bool lit() const { for (const Shot& s : shots) if (s.playing) return true; return false; }

 private:
  GlowlineApiCue::Player player;

  void drain() {
    char buf[160];
    while (player.takeAnswer(buf, sizeof(buf))) {
      DynamicJsonDocument doc(512);
      if (deserializeJson(doc, std::string(buf))) { answers.push_back({now, "NOT JSON", "", "", buf}); continue; }
      answers.push_back({now, doc["type"] | "", doc["id"] | "", doc["reason"] | "", buf});
    }
  }

  void frame() {
    GlowlineApiCue::Frame f{false, 0};
    Shot s;
    s.t = now;
    s.playing = player.draw(now, busy, bri, limited, f);
    s.cue = s.playing && f.cue;
    s.bri = s.playing ? f.bri : bri;
    s.leds.reserve(count);
    for (uint16_t i = 0; i < count; i++) {
      Rgb c = view;
      if (s.cue) {
        uint32_t x = player.colourAt(i, count);
        c = {double((x >> 16) & 0xFF), double((x >> 8) & 0xFF), double(x & 0xFF)};
      }
      double k = s.bri / 255.0;
      s.leds.push_back({c.r * k, c.g * k, c.b * k});
    }
    shots.push_back(std::move(s));
    drain();
  }
};
