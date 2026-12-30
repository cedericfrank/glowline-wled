// SPDX-License-Identifier: EUPL-1.2
// Copyright (c) 2026 the Lumen authors. Part of a modified version of WLED; see NOTICE.md.
#include "wled.h"
#include <WiFi.h>
#include <base64.h>
#include <Update.h>
#include <Preferences.h>
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_heap_caps.h"
#include "mbedtls/pk.h"
#include "mbedtls/md.h"
#include "mbedtls/sha256.h"
#include "mbedtls/base64.h"
#include "mbedtls/platform_util.h"
#include "glowline_ble.h"
#include "glowline_burnin.h"
#include "glowline_cue.h"
#include "glowline_apicue.h"
#include "glowline_scan.h"
#include "glowline_wrongpw.h"
#ifdef GLOWLINE_BENCH_ISR_GAP
volatile uint8_t glowlineIsrGapPhase = GLP_OTHER;
void* glowlineIsrGapLoopTask = nullptr;
#include "glowline_isrgap.h" // bench probe for the LED refill interrupt's hold-offs (REQ-165); never shipped
#endif
#include <memory>
#include <new>
#include "esp_system.h"
#include "esp_timer.h"

#if __has_include(<WiFiClientSecure.h>)
  #include <WiFiClientSecure.h>
#else
  #error "glowline needs a WiFiClientSecure/NetworkClientSecure-capable platform for wss:// -- e.g. pioarduino/platform-espressif32 (see usermods/glowline/platformio_override.ini.sample). The default tasmota-sourced espressif32 platform ships TLS compiled out."
#endif

// The root CA bundle ESP-IDF builds into libmbedtls (CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_FULL,
// the Mozilla root list) -- the same symbols esp_crt_bundle.c falls back to. Referencing them links
// the bundle into the image. See useCertBundle().
extern const uint8_t glowlineCrtBundleStart[] asm("_binary_x509_crt_bundle_start");
extern const uint8_t glowlineCrtBundleEnd[]   asm("_binary_x509_crt_bundle_end");

// This build's self-reported firmware version -- sent as &fw= on the /ws handshake (docs/OTA.md
// Section 3) and used as the /ota/check query and the locally-persisted "known bad" marker.
// Set per release via build_flags, e.g. -D GLOWLINE_FW_VERSION=\"1.2.0\" -- never hand-edit this
// default and ship it, or every unit reports the same version forever.
#ifndef GLOWLINE_FW_VERSION
#define GLOWLINE_FW_VERSION "0.0.0-dev"
#endif

// The version as tools/sign-release.mjs finds it in the binary: it signs only if this string, with
// its NUL, appears exactly once and matches --version (a mismatch makes the server re-offer the
// image forever). `used` keeps it from the compiler; setup() prints from it, so --gc-sections keeps
// it too.
#define GLOWLINE_FW_VERSION_MARKER_PREFIX "GLOWLINE_FW_VERSION="
__attribute__((used)) static const char glowlineFwVersionMarker[] = GLOWLINE_FW_VERSION_MARKER_PREFIX GLOWLINE_FW_VERSION;

#ifdef LUMEN_DEVICE_HOST
static constexpr bool glowlineStrEq(const char* a, const char* b) {
  return *a == *b && (*a == '\0' || glowlineStrEq(a + 1, b + 1));
}
static_assert(!glowlineStrEq(GLOWLINE_FW_VERSION, "0.0.0-dev"),
              "lumen env built without a version: set PLATFORMIO_BUILD_FLAGS='-D GLOWLINE_FW_VERSION=\\\"x.y.z\\\"'");
#ifndef GLOWLINE_OWNS_OTA_VALIDATION
#error "lumen envs need -D GLOWLINE_OWNS_OTA_VALIDATION: without it stock WLED marks every new image valid at the end of setup() and bootloader rollback never fires (see verifyRollbackLater(), below)."
#endif
// Checked after wled.h, which #undefs it again when WLED_ENABLE_AOTA is set (wled00/wled.h:25-29).
#ifndef WLED_DISABLE_OTA
#error "lumen envs need -D WLED_DISABLE_OTA (and no WLED_ENABLE_AOTA): otherwise WLED's /update and /updatebootloader take unsigned firmware from anyone on the LAN or the setup hotspot."
#endif
#ifndef GLOWLINE_KEEP_SETUP_AP
#error "lumen envs need -D GLOWLINE_KEEP_SETUP_AP: without it WLED closes the setup hotspot on every retry of an unreachable saved Wi-Fi, so the app can't finish setup (wled.cpp initConnection())."
#endif
#ifndef GLOWLINE_AP_PASS_FROM_NVS
#error "lumen envs need -D GLOWLINE_AP_PASS_FROM_NVS: without it the setup hotspot ignores the board's own passphrase and stays open (see glowlineApplyApPass(), below)."
#endif
#ifndef GLOWLINE_SERIAL_PROVISION
#error "lumen envs need -D GLOWLINE_SERIAL_PROVISION: without it the browser flasher can't set up a board (see glowlineSerialCommand(), below)."
#endif
#ifndef GLOWLINE_IMPROV_BLE
#error "lumen envs need -D GLOWLINE_IMPROV_BLE: without it the app can't set up the board's Wi-Fi over Bluetooth (glowline_ble.cpp)."
#endif
#ifndef GLOWLINE_BLANK_CUT_LEDS
#error "lumen envs need -D GLOWLINE_BLANK_CUT_LEDS: without it LEDs cut off by a shorter length keep their last colour until a power cut (see glowlineBeforeBusInit(), below)."
#endif
// Lumen envs dial only their compiled hosts (glowlineHostAllowed(), below).
#define GLOWLINE_COMPILED_HOSTS_ONLY
#endif

// How long a freshly-flashed image has to prove (via a successful WebSocket CONNECT -- see
// pollHandshake()) that it can actually reach the backend before the bootloader rolls it back.
// 15 minutes in any build that ships -- overridden to 2 minutes ONLY by the
// *_BENCH_2MIN_ROLLBACK_DO_NOT_SHIP env in platformio_override.ini, which also makes setup() print
// an unmissable warning on every boot when this isn't the real value.
#ifndef OTA_VERIFY_TIMEOUT_MS
#define OTA_VERIFY_TIMEOUT_MS (15UL * 60UL * 1000UL)
#endif

// Opt-in cap on how many LEDs the boot cue and OTA-updating cue will ever drive directly
// (handleOverlayDraw(), showOtaUpdatingCue(), below). Both bypass WLED's normal effect pipeline
// with raw strip.setPixelColor()/strip.show() calls, using strip.getLengthTotal() -- whatever LED
// count is currently configured -- with no limit of its own by default (UINT16_MAX below is not a
// real limit, strip.getLengthTotal() can't exceed it). Deliberately NOT capped at some single
// number for every unit -- household units vary: some are direct board-powered (no separate
// supply, a real current ceiling applies), others have aux power added and are correctly built
// with a much higher LED count that this must not truncate. Set this per-build, per-unit, only
// for hardware that actually needs a ceiling below its own configured LED count -- e.g.
// -D GLOWLINE_CUE_MAX_LEDS=20 for a board-powered build with no separate supply.
#ifndef GLOWLINE_CUE_MAX_LEDS
#define GLOWLINE_CUE_MAX_LEDS 65535
#endif

// Minimum low time on the LED data line between two frames, on top of the RMT driver's own 50 us
// reset; see waitForLatchGap(). 300 us is NeoPixelBus's own WS2812x reset (NeoEsp32RmtSpeed.h:68),
// above the 280 us current WS2812B parts need.
#ifndef GLOWLINE_LED_LATCH_US
#define GLOWLINE_LED_LATCH_US 300
#endif

// Build-time default backend for boards whose saved host is empty (never set up, or cleared in
// Settings -> Usermods) -- applied in readFromConfig(), below. A saved non-empty host is never
// replaced, so existing boards keep whatever they're configured with. Set per env in
// platformio_override.ini, e.g. -D LUMEN_DEVICE_HOST=\"devices.buylumen.com\"; the empty default
// keeps the old behavior (no connection until a host is entered by hand).
#ifndef LUMEN_DEVICE_HOST
#define LUMEN_DEVICE_HOST ""
#endif
#ifndef LUMEN_DEVICE_PORT
#define LUMEN_DEVICE_PORT 443
#endif
// LUMEN_LEGACY_HOST (prod env only, deliberately no default): a board whose saved host is exactly
// this string is moved to LUMEN_DEVICE_HOST -- in memory only until the first CONNECTED on the new
// host (confirmHostMigration()). Until then cfg.json keeps the legacy host, so if the new host
// fails and the image rolls back, the old image still dials the legacy host and can report it.

#ifdef GLOWLINE_COMPILED_HOSTS_ONLY
// WLED's POST /json/cfg and Settings -> Usermods take changes from anyone on the LAN or the open
// setup hotspot, and the board sends its Bearer token to whatever host is set (review firmware H1,
// REQ-060). Lumen envs accept only an empty host (= the build default), LUMEN_DEVICE_HOST or, in
// prod, LUMEN_LEGACY_HOST, and only port 0 (= the default) or LUMEN_DEVICE_PORT. readFromConfig()
// keeps the current value otherwise, at boot too, so a foreign host already in cfg.json falls back
// to the compiled one. Exact match, like the legacy-host rule. Bench host overrides apply after it.
static constexpr bool glowlineHostAllowed(const char* host) {
  return *host == '\0' || glowlineStrEq(host, LUMEN_DEVICE_HOST)
#ifdef LUMEN_LEGACY_HOST
         || glowlineStrEq(host, LUMEN_LEGACY_HOST)
#endif
      ;
}
static constexpr bool glowlinePortAllowed(uint16_t port) { return port == 0 || port == LUMEN_DEVICE_PORT; }
// Regression checks: loosening the rule fails every lumen build.
static_assert(glowlineHostAllowed("") && glowlineHostAllowed(LUMEN_DEVICE_HOST), "compiled host must be accepted");
static_assert(!glowlineHostAllowed("evil.example"), "foreign host must be refused");
static_assert(!glowlineHostAllowed("x" LUMEN_DEVICE_HOST) && !glowlineHostAllowed(LUMEN_DEVICE_HOST "."),
              "only an exact match of the compiled host is accepted");
#ifdef LUMEN_LEGACY_HOST
static_assert(glowlineHostAllowed(LUMEN_LEGACY_HOST), "the legacy host must stay accepted so its boards migrate");
#endif
static_assert(glowlinePortAllowed(0) && glowlinePortAllowed(LUMEN_DEVICE_PORT) && !glowlinePortAllowed(8443) &&
              !glowlinePortAllowed(80), "only port 0 (default) or LUMEN_DEVICE_PORT is accepted");
#endif

// GLOWLINE_OTA_TEST_FORCE_BAD_HOST (readFromConfig(), below) permanently breaks this build's
// ability to ever reach the backend -- it must never be paired with the real 15-minute rollback
// timeout, or a mistake here means a device that can't be recovered without a USB cable for 15
// real minutes instead of 2. Requiring the bench timeout alongside it makes that pairing a build
// failure instead of a runtime surprise.
#if defined(GLOWLINE_OTA_TEST_FORCE_BAD_HOST) && (OTA_VERIFY_TIMEOUT_MS == (15UL * 60UL * 1000UL))
#error "GLOWLINE_OTA_TEST_FORCE_BAD_HOST requires the bench rollback timeout -- build with the *_BENCH_..._DO_NOT_SHIP env (or otherwise override OTA_VERIFY_TIMEOUT_MS), never with the real 15-minute default."
#endif
// The host GLOWLINE_OTA_TEST_FORCE_BAD_HOST dials. example.com passes TLS but isn't a WebSocket
// server (H6); the TLS bench envs set a badssl.com host whose certificate must be rejected.
#ifndef GLOWLINE_OTA_TEST_BAD_HOST_NAME
#define GLOWLINE_OTA_TEST_BAD_HOST_NAME "example.com"
#endif

// GLOWLINE_BENCH_FORCE_DEFAULT_HOST (bench envs only): dial LUMEN_DEVICE_HOST even when another
// host is saved -- bench boards keep the old prod host in cfg.json, and a dev-based bench image must
// never reach prod. In memory only: addToConfig() writes back the host/port that are actually
// saved, so no config save can persist the forced host. Only allowed with a dev default host.
#if defined(GLOWLINE_BENCH_FORCE_DEFAULT_HOST) && defined(LUMEN_LEGACY_HOST)
#error "GLOWLINE_BENCH_FORCE_DEFAULT_HOST is for dev-based bench envs only -- never combine it with the prod env's LUMEN_LEGACY_HOST."
#endif
#ifdef GLOWLINE_BENCH_FORCE_DEFAULT_HOST
static_assert(sizeof(LUMEN_DEVICE_HOST) > 1, "GLOWLINE_BENCH_FORCE_DEFAULT_HOST needs a non-empty LUMEN_DEVICE_HOST");
#endif
// GLOWLINE_OTA_TEST_FORCE_BAD_HOST images are dev-based: the prod env's legacy-host migration has its
// own write-back rule in addToConfig() and must not be mixed with a forced host.
#if defined(GLOWLINE_OTA_TEST_FORCE_BAD_HOST) && defined(LUMEN_LEGACY_HOST)
#error "GLOWLINE_OTA_TEST_FORCE_BAD_HOST is for dev-based bench envs only -- never combine it with the prod env's LUMEN_LEGACY_HOST."
#endif
// GLOWLINE_BENCH_ABORT_AFTER_MS (bench env only): abort() this many ms after boot, to prove the
// bootloader rolls a crashing PENDING_VERIFY image back. Paired with the forced bad host, so the
// image can never mark itself valid before it crashes; never in a prod-based build.
#if defined(GLOWLINE_BENCH_ABORT_AFTER_MS) && (!defined(GLOWLINE_OTA_TEST_FORCE_BAD_HOST) || defined(LUMEN_LEGACY_HOST))
#error "GLOWLINE_BENCH_ABORT_AFTER_MS is for the dev-based *_BENCH_ABORT30_DO_NOT_SHIP env only, together with GLOWLINE_OTA_TEST_FORCE_BAD_HOST."
#endif
// Either bench host override replaces wsHost in memory only; addToConfig() then writes back what
// cfg.json actually holds, so no config save can persist the forced host.
#if defined(GLOWLINE_BENCH_FORCE_DEFAULT_HOST) || defined(GLOWLINE_OTA_TEST_FORCE_BAD_HOST)
#define GLOWLINE_BENCH_HOST_OVERRIDE
#endif

// Hardware finding: after a real OTA update, esp_ota_get_state_partition() read back VALID, not
// PENDING_VERIFY, at the top of setup() -- before any of this usermod's own code had run. Traced
// to Arduino-ESP32 core's own initArduino() (esp32-hal-misc.c), which runs before setup() and,
// under CONFIG_APP_ROLLBACK_ENABLE, automatically calls esp_ota_mark_app_valid_cancel_rollback()
// on any PENDING_VERIFY image using its own default weak verifyOta() (unconditionally returns
// true). That auto-confirms every OTA update instantly, silently overriding this usermod's entire
// "only confirm on a proven WS CONNECTED" design before it ever gets a chance to run -- this is
// NOT evidence that rollback support is missing from either the bootloader or the app; getting
// this far at all requires both halves to be compiled in correctly (the bootloader had to have
// promoted NEW -> PENDING_VERIFY for initArduino() to see it and act).
//
// verifyRollbackLater() is Arduino-ESP32's own documented escape hatch for exactly this case: a
// weak hook that, overridden to return true, makes initArduino() skip its automatic check
// entirely and defer to the application. This usermod's own PENDING_VERIFY/mark-valid/timeout
// logic (setup()/pollHandshake()/loop(), below) becomes the sole decision-maker once this is in
// place -- exactly as designed, now actually reachable.
//
// Stock WLED cancels PENDING_VERIFY too: markOTAvalid() at the end of WLED::setup()
// (wled00/wled.cpp, wled00/ota_update.cpp:421-431). Lumen envs build with
// GLOWLINE_OWNS_OTA_VALIDATION, which skips that call; without it a new image that crashes after
// setup() is never rolled back by the bootloader, only by the 15-minute timer in loop() (checked
// for every lumen env near GLOWLINE_FW_VERSION, above).
#ifdef CONFIG_APP_ROLLBACK_ENABLE
extern "C" bool verifyRollbackLater() {
  return true;
}
#endif

#ifdef GLOWLINE_RMT_DMA
// REQ-165 (1.19.5): the lumen envs' NeoPixelBus copy is patched at build time
// (pio-scripts/glowline_rmt_dma.py) to give the LED output a DMA-fed RMT channel with
// GLOWLINE_RMT_DMA symbols, falling back to 1024 and then to the stock channel if the driver refuses
// it. Its Initialize() calls this with what it got; /json/info -> lumen.rmt reports it, so a bench
// can tell the DMA path is live (or why not) without the serial port. Called from setup() and
// from the loop on a live length change (the output is rebuilt), never from an interrupt.
static bool glowlineRmtDma = false;
static unsigned glowlineRmtSymbols = 0;
static esp_err_t glowlineRmtErr = ESP_OK;
void glowlineRmtChannelCreated(bool dma, unsigned symbols, esp_err_t err) {
  glowlineRmtDma = dma;
  glowlineRmtSymbols = symbols;
  glowlineRmtErr = err;
  Serial.printf("glowline rmt: channel %s, %u symbols, %s\n", dma ? "with DMA" : "without DMA", symbols,
                esp_err_to_name(err));
}
#endif

#if defined(GLOWLINE_SERIAL_PROVISION) && !defined(GLOWLINE_AP_PASS_FROM_NVS)
#error "GLOWLINE_SERIAL_PROVISION needs GLOWLINE_AP_PASS_FROM_NVS (it writes the hotspot passphrase that flag reads)"
#endif
#ifdef GLOWLINE_AP_PASS_FROM_NVS
// Setup hotspot passphrase (lumen-shared contracts/firmware.md, SoftAP provisioning rows 1 and 8).
// The factory station writes it to NVS next to the token; NVS survives the BOOT >10 s file-system
// format. The server made it and hands it to the owner at claim time, so the board never changes it:
// a passphrase set over the LAN (POST /json/cfg ap.psk) or in Settings is overridden in initAP().
// Only 8-63 printable ASCII characters are a valid WPA2 passphrase; with anything else
// WiFi.softAP() would refuse to start the hotspot at all, so the board stays open instead.
static constexpr const char* AP_PSK_NVS_NS = "glowline";
static constexpr const char* AP_PSK_NVS_KEY = "ap_psk";
static char glowlineApPsk[64] = "";      // "" = no passphrase: open hotspot
static char glowlineApPskFp[9] = "";     // first 8 hex of SHA-256(passphrase), for the station's check
static bool glowlineApPskLoaded = false;

static bool glowlineApPskValid(const char* p) {
  size_t n = strlen(p);
  if (n < 8 || n > 63) return false;
  for (size_t i = 0; i < n; i++) if (p[i] < 0x20 || p[i] > 0x7e) return false;
  return true;
}

// Read once: only the station writes the key, and it reboots the board afterwards.
static const char* glowlineApPskGet() {
  if (glowlineApPskLoaded) return glowlineApPsk;
  glowlineApPskLoaded = true;
  Preferences prefs;
  // A read-only begin() fails when the namespace was never written (unprovisioned board): open.
  if (!prefs.begin(AP_PSK_NVS_NS, true)) return glowlineApPsk;
  if (prefs.isKey(AP_PSK_NVS_KEY)) {
    char buf[65] = "";
    // getString() returns 0 when the value doesn't fit (Preferences.cpp getString(key, char*, maxLen))
    if (prefs.getString(AP_PSK_NVS_KEY, buf, sizeof(buf)) > 0 && glowlineApPskValid(buf)) {
      strlcpy(glowlineApPsk, buf, sizeof(glowlineApPsk));
      uint8_t hash[32];
      mbedtls_sha256((const unsigned char*)glowlineApPsk, strlen(glowlineApPsk), hash, 0 /* SHA-256 */);
      for (int i = 0; i < 4; i++) snprintf(glowlineApPskFp + 2 * i, 3, "%02x", hash[i]);
      Serial.printf("glowline ap: WPA2 passphrase from NVS (fp %s)\n", glowlineApPskFp);
    } else {
      Serial.println(F("glowline ap: NVS passphrase is not 8-63 printable characters, hotspot stays open"));
    }
    memset(buf, 0, sizeof(buf));
  }
  prefs.end();
  return glowlineApPsk;
}

// Called by WLED::initAP() (wled00/wled.cpp) right before WiFi.softAP().
void glowlineApplyApPass() {
  strlcpy(apPass, glowlineApPskGet(), sizeof(apPass));
}
#endif

#if defined(GLOWLINE_IMPROV_BLE) && !defined(GLOWLINE_AP_PASS_FROM_NVS)
#error "GLOWLINE_IMPROV_BLE needs GLOWLINE_AP_PASS_FROM_NVS (the BLE key comes from the hotspot passphrase)"
#endif
#ifdef GLOWLINE_IMPROV_BLE
// BLE can't start again once released (BLEDevice::deinit(true)), so holding BOOT 5-10 s, which opens
// the hotspot in stock WLED (button.cpp), restarts the board instead with this flag set: the next
// boot opens the hotspot and BLE together for BLE_BOOT_WINDOW_MS, even with working Wi-Fi.
static constexpr const char* BLE_BOOT_NVS_KEY = "ble_boot";
void glowlineBleBootRequest() {
  Preferences prefs;
  bool ok = prefs.begin(AP_PSK_NVS_NS, false) && prefs.putBool(BLE_BOOT_NVS_KEY, true) == 1;
  prefs.end();
  if (!ok) {
    // Without the flag a restart would bring neither: open the hotspot the stock way instead.
    Serial.println(F("glowline ble: BOOT held, NVS write FAILED, opening the hotspot without Bluetooth"));
    WLED::instance().initAP(true);
    return;
  }
  Serial.println(F("glowline ble: BOOT held, restarting with Bluetooth setup and the hotspot on"));
  doReboot = true;
}

// Hooks in WLED::handleConnection() (wled00/wled.cpp), REQ-135 item 3.
// A phone on Bluetooth counts as a hotspot client: WLED stops the STA's retries meanwhile, as it does for
// a phone on the hotspot, so they don't keep taking the radio from the Bluetooth link.
bool glowlineBlePhoneConnected() { return GlowlineBle::phoneConnected(); }
// While Bluetooth is up the hotspot stays up when the STA connects: no radio mode switch under a phone's
// link (the board restarts when its Bluetooth session ends anyway).
bool glowlineBleKeepAp() { return GlowlineBle::active(); }

// Set right before the restart into setup mode after a rejected password (REQ-135); survives that
// restart but not a power cut, and is cleared once the board reaches its server: at most one such
// restart until then, so a password that keeps failing can never become a restart loop.
static constexpr uint32_t WRONG_PW_RESTART_MAGIC = 0x57505231;  // "WPR1"
RTC_NOINIT_ATTR static uint32_t glowlineWrongPwRestart;
#endif

/*
 * Diagnostic + control usermod: bridges WLED to a Glowline backend over
 * WebSocket, applying whatever state it's sent.
 *
 * - Prints a heartbeat and the current free heap to Serial every 5 seconds.
 * - Maintains a TLS (wss://) WebSocket connection to
 *   wss://host:port/ws?device=<deviceId>, token in an "Authorization: Bearer"
 *   header (REQ-025), where host, port,
 *   deviceId and token are all configurable in Settings -> Usermods (nothing
 *   hardcoded). Sends a hello message on connect, logs every message
 *   received, and reconnects with exponential backoff (1s doubling up to a
 *   60s cap) on disconnect. Every state transition is logged, and free heap
 *   is logged before, during and after the TLS handshake.
 * - Received JSON is applied directly to WLED's own state (same path as the
 *   JSON API), so a message can turn the strip on, change color, effects,
 *   brightness, etc.
 * - While connected, sends a ping every 30s and requires *something* back
 *   (a pong, or any other inbound frame) within 90s -- a TCP socket can
 *   report connected() == true while the actual path is dead, and this is
 *   what actually catches that and forces a reconnect instead of sitting on
 *   a socket that looks fine but never delivers anything again.
 * - The first time a config change (a Settings -> Usermods save, not just a
 *   plain reboot) leads to a successful connection, plays an unmistakable
 *   "setup worked" cue: brief full-brightness green, then solid white at
 *   50%. Lets someone confirm setup succeeded without checking their phone.
 *
 * TLS verifies the server certificate (chain and hostname) against the full
 * built-in root CA bundle -- see useCertBundle(). Cloudflare issues edge
 * certificates from several CAs and can switch between them, so nothing is
 * pinned. Fails closed: a certificate that doesn't verify means no connection.
 *
 * The WebSocket client (handshake + RFC 6455 framing) is otherwise
 * hand-rolled on top of the TCP client rather than using a third-party
 * library, since every WebSocket client library available for this core
 * unconditionally pulls in its own TLS assumptions. This only builds on
 * platforms that actually ship a working WiFiClientSecure/NetworkClientSecure
 * (see the #error above) -- confirmed working on pioarduino/platform-esp32,
 * NOT on the tasmota-sourced platform (or the official PlatformIO registry
 * platform, which resolves to the same tasmota source), both of which ship
 * mbedtls with TLS compiled out.
 */
class GlowlineUsermod : public Usermod {
  private:
    // Heartbeat
    unsigned long lastTime_ = 0;
    static const unsigned long INTERVAL_MS = 5000;

    // Boot cue: replaces WLED's default "on, orange" power-up state with a
    // branded status sequence, drawn directly via handleOverlayDraw() (raw
    // pixel writes every frame, right before strip.show()) rather than
    // through WLED's effect engine, since effects have no precise
    // speed-to-duration mapping and this needs exact timing.
    // Phases, timings and colours: glowline_cue.h (REQ-140): dark 1 s, white fill fading in, then
    // orange (no Wi-Fi saved), green (connected) or red (saved Wi-Fi didn't connect), then off.
    // Runs once per physical boot (driven by setup(), not by config saves),
    // at a fixed 50% brightness throughout, and ends with no fade (finishBootCue()).
    using BootCuePhase = GlowlineCue::Phase;
    static const uint8_t BOOT_CUE_BRI = 128; // 50%
    BootCuePhase bootCuePhase = BootCuePhase::CUE_SETTLE;
    unsigned long bootCuePhaseStartedAt = 0;
    unsigned long bootCueFillStartedAt = 0; // the white's fade-in counts from here
    bool serverPushedDuringCue = false; // the cue then ends on the pushed state, not the saved view

    // Cue asked for by the server (glowline_apicue.h, REQ-282), drawn on top by drawCue().
    GlowlineApiCue::Player apiCue;
    unsigned long apiCueFrameAt = 0;

    // Last view (REQ-030/REQ-032): the strip comes back after a reboot showing its last view, parts
    // included, before (or without) reaching the server. A plain state frame with top-level
    // "view":true is the server putting the strip's own view on it; the resulting state (segment
    // bounds and brightness, not power) is saved to VIEW_FILE, only when it differs from the file.
    // Power is a separate NVS flag, written only when it changes, so a strip that was off stays
    // off with the view loaded underneath. Glows, reminders and brightness drags never write.
    static constexpr const char* VIEW_FILE = "/glowline-view.json";
    static constexpr const char* POWER_NVS_KEY = "on";
    static const unsigned long POWER_SETTLE_MS = 2000; // a quick off/on tap writes nothing
    bool powerSaved = false;      // what NVS holds (false when the key was never written)
    bool powerPending = false;    // bri > 0 differs from powerSaved, waiting to settle
    unsigned long powerChangedAt = 0;

    // WebSocket config (Settings -> Usermods)
    String wsHost = "";
    uint16_t wsPort = 0;
    String wsDeviceId = "";
    String wsToken = "";
    // Token storage: the token lives in NVS (namespace TOKEN_NVS_NS), never in anything WLED serves
    // over HTTP -- /cfg.json, GET /json/cfg and the Settings page all come from addToConfig(), which
    // writes TOKEN_MASK instead (WLED's own convention for Wi-Fi passwords). A plaintext token found
    // in cfg.json (older firmware, or typed into Settings) is moved to NVS by readFromConfig().
    // tokenPlainOnDisk keeps it in cfg.json until this image is proven (confirmTokenMove()): an
    // image that rolls back to older firmware must still find the plaintext token there.
    bool tokenPlainOnDisk = false;
    bool tokenInNvs = false; // the NVS copy matches wsToken (write verified)
    static constexpr const char* TOKEN_NVS_NS = "glowline";
    static constexpr const char* TOKEN_MASK = "********";

#ifdef GLOWLINE_SERIAL_PROVISION
    // Serial provisioning (serialCommand()): SAVING waits for WLED's loop to write cfg.json with the
    // new device ID; then the board answers and reboots (REBOOTING refuses every further command).
    enum class ProvState : uint8_t { IDLE, SAVING, REBOOTING };
    ProvState provState = ProvState::IDLE;
    unsigned long provSavingSince = 0;
    char provFp[9] = "";  // fingerprint of the passphrase just written, "" = none (open hotspot)
    static const unsigned long PROV_SAVE_TIMEOUT_MS = 4000;

    // Factory burn-in (glowline_burnin.h, REQ-092). The record lives in NVS namespace "burnin" until
    // the flasher clears it or provisioning erases it. burnInRun: this boot runs it (the strip is
    // drawn by handleOverlayDraw(), never the boot cue); burnInShowFailed: this boot is the one after
    // a restart that failed it (dim red until the power is cut).
    static constexpr const char* BURNIN_NVS_NS = "burnin";
    static const unsigned long BURNIN_MINUTE_MS = 60000;
    static const uint8_t BURNIN_FAILED_BRI = 64;
    GlowlineBurnIn::Record burnIn;
    bool burnInRun = false;
    bool burnInShowFailed = false;
    bool burnInStopPending = false; // burnin_clear during a run: switch the strip off from loop()
    unsigned long burnInStartedAt = 0;
    unsigned long burnInMinuteAt = 0;
#endif

#ifdef GLOWLINE_IMPROV_BLE
    // Wi-Fi setup over Bluetooth (glowline_ble.cpp, REQ-131). Starts with the first setup hotspot of a
    // boot, if the STA has not connected before it; a boot whose STA connects first gives the BLE
    // memory back (connected()). A boot that ran BLE ends it with a restart before any TLS
    // (bleHoldsTls(), bleRestart()): its heap stays split after deinit (REQ-131 dev bench, 41 KB
    // largest block vs 102 KB). After a phone sends Wi-Fi settings, BLE_ATTEMPT_MS bounds the wait.
    bool bleStartTried = false;
    bool bleBootWindow = false;            // this boot came from BOOT 5-10 s (glowlineBleBootRequest())
    unsigned long bleBootWindowStartedAt = 0;
    bool bleAttemptPending = false;        // Wi-Fi settings from a phone, result not reported yet
    unsigned long bleAttemptAt = 0;
    uint8_t bleAttemptRecentCount = 0;     // staRecentCount when the attempt started
    unsigned long bleReleaseAt = 0;        // 0 = no release scheduled
    bool bleScanPending = false;           // a phone asked for the Wi-Fi list (Improv 0x04), not answered yet
    unsigned long bleScanAskedAt = 0;
    unsigned long bleScanTriedAt = 0;
    GlowlineWrongPw::Watch wrongPwWatch;   // back to setup mode after a rejected password (REQ-135)
    bool identifyActive = false;
    unsigned long identifyStartedAt = 0;
    uint8_t identifySavedBri = 0, identifySavedBriLast = 0;
    static const unsigned long BLE_BOOT_WINDOW_MS = 5UL * 60UL * 1000UL;
    static const unsigned long BLE_ATTEMPT_MS = 30000;
    static const unsigned long BLE_RESULT_GRACE_MS = 3000;  // the phone reads the result before BLE goes
    static const unsigned long BLE_SCAN_TIMEOUT_MS = 15000;  // then error 0xFF, the phone asks again
    static const unsigned long BLE_SCAN_RETRY_MS = 1000;     // a scan the driver refused (STA busy) is retried
    static const uint32_t BLE_SCAN_MS_PER_CHANNEL = 120;     // ~1.6 s over 13 channels; the hotspot is off-channel meanwhile
    static const size_t BLE_SCAN_MAX = 64;                   // scan records looked at
    static const unsigned long IDENTIFY_PULSE_MS = 300;
    static const uint8_t IDENTIFY_PULSES = 3;
#endif

    // Local status for GET /json/info (addToJsonInfo()), so the app can say why setup failed.
    // Written by the Wi-Fi event task (onStaEvent()), read by the web server task.
    volatile uint8_t staLastReason = 0;          // most specific STA disconnect reason since the last association (wifi_err_reason_t), 0 = none
    volatile uint8_t staRecent[4] = {0};         // last raw disconnect reasons, ring buffer (ASSOC_LEAVE excluded)
    volatile uint8_t staRecentCount = 0;         // total recorded, wraps; staRecent[(staRecentCount - 1) % 4] is the newest
    uint8_t staLoggedCount = 0;                  // how many of them loop() has printed
    volatile unsigned long staAssociatedAt = 0;  // millis() of the last STA association, 0 = not associated
    volatile bool staGotIp = false;
    const char* wsLastError = nullptr;           // machine-readable code of the last /ws failure, nullptr = none
    int wsLastHttpStatus = 0;                    // status of the last rejected /ws handshake, 0 = none
    // Legacy-host migration (see LUMEN_LEGACY_HOST): true while wsHost holds the new host but
    // cfg.json must keep the legacy one; legacyPort is the port saved alongside it.
    bool hostMigrationPending = false;
    uint16_t legacyPort = 0;
#ifdef GLOWLINE_BENCH_HOST_OVERRIDE
    // What cfg.json actually holds while a bench host override is active -- addToConfig() writes these back.
    String benchSavedHost = "";
    uint16_t benchSavedPort = 0;
#endif

    // TLS connection
    WiFiClientSecure client;

    enum class WsState : uint8_t { DISCONNECTED, CONNECTING, CONNECTED };
    WsState wsState = WsState::DISCONNECTED;

    static const unsigned long BACKOFF_MIN_MS = 1000;
    static const unsigned long BACKOFF_MAX_MS = 60000;
    unsigned long backoffMs = BACKOFF_MIN_MS;
    unsigned long lastBackoffMs = BACKOFF_MIN_MS; // delay actually being waited for the upcoming retry, for accurate fire-time logging
    bool reconnectDue = false;
    unsigned long nextAttemptAt = 0;

    // Handshake
    static const unsigned long HANDSHAKE_TIMEOUT_MS = 5000;
    unsigned long connectStartedAt = 0;
    String handshakeStatusLine = "";

    // Liveness: a TCP socket can stay "connected" while the actual path is
    // dead (nothing arrives, nothing gets a response) -- ping periodically
    // and require *something* back within the timeout, or treat it as dead
    // and fall into the normal reconnect/backoff path.
    static const unsigned long PING_INTERVAL_MS = 30000;
    static const unsigned long LIVENESS_TIMEOUT_MS = 90000;
    unsigned long lastPingSentAt = 0;
    unsigned long lastInboundAt = 0;

    // First-connection success signal: an unmistakable "setup worked" cue --
    // brief green, then settle to solid white at 50% -- played once on the
    // first successful connect after a config change (not on every
    // reconnect), so someone doesn't have to check their phone to know it's
    // set up right.
    static const unsigned long SUCCESS_SIGNAL_GREEN_MS = 1500;
    bool successSignalPending = false; // armed by a config save, cleared once played
    bool successSignalPlaying = false; // currently in the green phase
    unsigned long successSignalStartedAt = 0;
    // readFromConfig() runs once at boot (loading whatever's already on
    // disk) and again on every live Settings->Usermods save -- only the
    // latter is an actual "config change", so the signal is armed starting
    // from the second call onward, not the first.
    bool hasLoadedConfigOnce = false;

    // Incoming frame parser (streaming, byte-at-a-time; small fixed payload
    // buffer -- fine for a diagnostic hello/heartbeat-style protocol)
    enum class FrameState : uint8_t { HEADER1, HEADER2, EXT_LEN, MASK_KEY, PAYLOAD };
    FrameState frameState = FrameState::HEADER1;
    uint8_t frameOpcode = 0;
    bool frameMasked = false;
    uint64_t framePayloadLen = 0;
    uint8_t extLenBytesNeeded = 0;
    uint8_t extLenIdx = 0;
    uint8_t extLenBuf[8];
    uint8_t maskKey[4];
    uint8_t maskIdx = 0;
    static const size_t MAX_FRAME_PAYLOAD = 512;
    uint8_t frameBuf[MAX_FRAME_PAYLOAD];
    uint64_t payloadIdx = 0;

    // OTA update (docs/OTA.md Section 5). The check-and-download sequence is intentionally
    // blocking rather than threaded through the wsState machine above: it runs once per WS
    // CONNECTED transition, a plain 204 resolves in well under a second, and even a real download
    // (a couple of MB over TLS) is a rare, deliberate event, not something the rest of the usermod
    // needs to stay responsive through. WLED_WATCHDOG_TIMEOUT=0 for this board env
    // (platformio.ini's esp32s3dev_16MB_opi) means this can't trip WLED's own watchdog.
    static const unsigned long OTA_CHECK_COOLDOWN_MS = 60000; // shared by "just checked" and the 429 case below
    unsigned long otaCheckBlockedUntil = 0;

    // Set in setup() if esp_ota_get_state_partition() reports the running image as
    // PENDING_VERIFY -- only true right after a fresh OTA flash, never after a USB/factory flash
    // or an already-confirmed reboot. Cleared the moment a WS CONNECTED proves this image can
    // reach the backend (pollHandshake()); if that never happens within OTA_VERIFY_TIMEOUT_MS,
    // loop() rolls the device back to its previous image.
    bool otaPendingVerify = false;
    unsigned long otaBootTime = 0;

    // NVS ("ota" namespace), read once at boot, surviving the reboot a rollback itself causes:
    //   failedVer -- a version known to roll back on this device. Refused locally, before any
    //                network/crypto work, independent of whether the server still offers it as a
    //                target. Cleared ONLY when a *different* version's mark-valid succeeds (see
    //                pollHandshake()) -- deliberately outlives the one-shot rolled_back report
    //                below, so clearing it can't race the server's own processing of that report
    //                on the very next /ota/check in the same connect cycle.
    //   rbPending  -- true if the rolled_back frame for failedVer hasn't been sent yet. Read once
    //                 at boot; cleared the moment that frame actually sends.
    //   installing -- the version the pull OTA last switched the boot partition to, written just
    //                 before Update.end(). See checkInstallMarker().
    String otaKnownBadVersion = "";
    bool otaRollbackReportPending = false;

    // A check/download attempt failed without ever rebooting (bad signature, hash mismatch, HTTP
    // error, dropped connection) -- the wss link may have been closed for the download, so this is
    // held in RAM and reported once the normal reconnect brings CONNECTED back, not sent inline.
    bool otaFailurePending = false;
    String otaFailureReason = "";

    static const uint8_t OTA_CUE_BRI = 96; // dim, but unmistakably not "off" or "frozen"

    // Both PEMs exactly as OpenSSL emits them (openssl ec -pubout). The manifest's keyId selects
    // which one verifies its signature -- "primary" or "spare". The spare exists so a leaked
    // primary key doesn't require physically reflashing every unit already in the field.
    static constexpr const char* kOtaKeyPrimary =
      "-----BEGIN PUBLIC KEY-----\n"
      "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEBuUddsyboiSmr7v/QyjBwGKBRrc4\n"
      "7Ih/H9JG+Rxcc0onmxJgH4+K7haVW+8TO9xthwDcjpcsGSn5R3YnVBA6/w==\n"
      "-----END PUBLIC KEY-----\n";
    static constexpr const char* kOtaKeySpare =
      "-----BEGIN PUBLIC KEY-----\n"
      "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEaTv+HkVrT04aSjnNHdNVusWt49JW\n"
      "E1U86cd5LS7pN3jyfLiCO6IiGBjBW3UbDe8Nc6Veay0J3aMwOPzGsdBLCQ==\n"
      "-----END PUBLIC KEY-----\n";

    static const char* stateName(WsState s) {
      switch (s) {
        case WsState::DISCONNECTED: return "DISCONNECTED";
        case WsState::CONNECTING:   return "CONNECTING";
        case WsState::CONNECTED:    return "CONNECTED";
      }
      return "?";
    }

    void setState(WsState newState) {
      if (newState == wsState) return;
      wsState = newState;
      Serial.print(F("glowline ws: state -> "));
      Serial.println(stateName(newState));
    }

    void resetFrameParser() {
      frameState = FrameState::HEADER1;
      payloadIdx = 0;
      maskIdx = 0;
      extLenIdx = 0;
    }

    // Drop any existing connection and arm an immediate reconnect attempt
    // with backoff reset to the minimum. Used at startup and whenever the
    // host/port config is (re)loaded.
    void resetAndScheduleImmediateConnect() {
      if (client.connected()) client.stop();
      resetFrameParser();
      setState(WsState::DISCONNECTED);
      backoffMs = BACKOFF_MIN_MS;
      nextAttemptAt = millis();
      reconnectDue = true;
    }

    // code: machine-readable cause reported in /json/info (see addToJsonInfo()).
    void onDisconnected(const __FlashStringHelper* reason, const char* code) {
      wsLastError = code;
      wsLastHttpStatus = 0;
      client.stop();
      setState(WsState::DISCONNECTED);
      lastBackoffMs = backoffMs;
      nextAttemptAt = millis() + backoffMs;
      reconnectDue = true;
      Serial.print(F("glowline ws: disconnected ("));
      Serial.print(reason);
      Serial.print(F("), retrying in "));
      Serial.print(backoffMs);
      Serial.println(F(" ms"));
      backoffMs = (backoffMs * 2 > BACKOFF_MAX_MS) ? BACKOFF_MAX_MS : backoffMs * 2;
    }

    String makeWsKey() {
      uint8_t raw[16];
      for (int i = 0; i < 16; i++) raw[i] = (uint8_t)random(0, 256);
      return base64::encode(raw, 16);
    }

    static String urlEncode(const String& s) {
      String out;
      char buf[4];
      for (size_t i = 0; i < s.length(); i++) {
        char c = s[i];
        if (isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.' || c == '~') {
          out += c;
        } else {
          snprintf(buf, sizeof(buf), "%%%02X", (unsigned char)c);
          out += buf;
        }
      }
      return out;
    }

    // Every TLS connection this usermod makes (/ws, /ota/check, firmware download) verifies the
    // server against the built-in root bundle. Must run before connect(): start_ssl_client() sets up
    // verification there and startTLS() only runs the handshake. With a bundle attached the core
    // leaves mbedtls at its client default, MBEDTLS_SSL_VERIFY_REQUIRED, and connect(host, ...)
    // passes the host to mbedtls_ssl_set_hostname(), so both the chain and the name are checked.
    // esp_crt_bundle_set() only validates and stores the pointer (no allocation), so calling this
    // per connection is fine. No setInsecure() fallback: a certificate that fails means no connection.
    static void useCertBundle(WiFiClientSecure& c) {
      c.setCACertBundle(glowlineCrtBundleStart, glowlineCrtBundleEnd - glowlineCrtBundleStart);
    }

    // Runs the TLS handshake (startTLS()) and logs its duration and the lowest internal free heap
    // reached during it -- the peak cost of a verified handshake, which free heap before/after
    // can't show. startTLS() drops the mbedtls error code, so on failure the timing is what tells
    // the two causes apart: a rejected certificate fails within a few seconds, a stalled handshake
    // runs to the 10s timeout.
    static bool runTlsHandshake(WiFiClientSecure& c, const __FlashStringHelper* tag) {
      unsigned long startedAt = millis();
      bool monitoring = heap_caps_monitor_local_minimum_free_size_start() == ESP_OK;
      bool ok = c.startTLS();
      size_t lowWater = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
      if (monitoring) heap_caps_monitor_local_minimum_free_size_stop();
      Serial.print(tag);
      Serial.print(ok ? F(": TLS handshake OK in ") : F(": TLS handshake failed after "));
      Serial.print(millis() - startedAt);
      Serial.print(F(" ms, lowest internal free heap during it: "));
      Serial.print(lowWater);
      if (!monitoring) Serial.print(F(" (since boot)"));
      Serial.print(F(", largest free block now: "));
      Serial.println(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
      if (!ok) Serial.println(F("  (certificate not verified, or handshake timeout at 10000 ms)"));
      return ok;
    }

    void beginConnect() {
      setState(WsState::CONNECTING);
      Serial.print(F("glowline ws: connecting to "));
      Serial.print(wsHost);
      Serial.print(':');
      Serial.println(wsPort);

      resetFrameParser();
      handshakeStatusLine = "";
      connectStartedAt = millis();

      useCertBundle(client);
      // Bound both blocking calls below explicitly: the library defaults (30s
      // TCP connect, 120s TLS handshake) are far longer than our 60s backoff
      // cap assumes, so a single hung attempt against a network that silently
      // drops packets (rather than cleanly refusing) could otherwise block
      // for up to ~150s before a retry is even scheduled.
      client.setHandshakeTimeout(10); // seconds
      // Postpone the TLS handshake so the TCP connect and the handshake are
      // two separate, individually-timed/logged steps below.
      client.setPlainStart();

      Serial.print(F("glowline ws: free heap before TLS handshake: "));
      Serial.println(ESP.getFreeHeap());

      if (!client.connect(wsHost.c_str(), wsPort, 10000)) { // 10s TCP connect timeout
        onDisconnected(F("tcp connect failed"), "connect_failed");
        return;
      }

      Serial.print(F("glowline ws: tcp connected, starting TLS handshake, free heap: "));
      Serial.println(ESP.getFreeHeap());

      if (!runTlsHandshake(client, F("glowline ws"))) {
        onDisconnected(F("TLS handshake failed"), "tls_failed");
        return;
      }

      Serial.print(F("glowline ws: TLS handshake complete, free heap: "));
      Serial.println(ESP.getFreeHeap());

      String target = String("/ws?device=") + urlEncode(wsDeviceId) + "&fw=" + urlEncode(String(F(GLOWLINE_FW_VERSION)))
                      + "&caps=heartbeat,probe,ack,rotate,state,cue" + "&rst=" + resetReasonName()
                      + "&up=" + String(uptimeSeconds());
      Serial.print(F("glowline ws: GET "));
      Serial.print(target);
      Serial.println(F(" (token in the Authorization header)"));
      client.print(F("GET "));
      client.print(target);
      client.print(F(" HTTP/1.1\r\n"));
      client.print(F("Host: "));
      client.print(wsHost);
      client.print(':');
      client.print(wsPort);
      client.print(F("\r\n"));
      printAuthHeader(client);
      client.print(F("Upgrade: websocket\r\n"));
      client.print(F("Connection: Upgrade\r\n"));
      client.print(F("Sec-WebSocket-Key: "));
      client.print(makeWsKey());
      client.print(F("\r\n"));
      client.print(F("Sec-WebSocket-Version: 13\r\n"));
      client.print(F("\r\n"));
    }

    // Returns true once the handshake has concluded (success or failure).
    // Called once per CONNECTED (pollHandshake()): the new host is proven, so let cfg.json have it.
    void confirmHostMigration() {
      if (!hostMigrationPending) return;
      hostMigrationPending = false;
      configNeedsWrite = true; // serviced by WLED's loop (wled.cpp), which calls addToConfig()
      Serial.println(F("glowline: legacy host migration confirmed, saving new host"));
    }

    // Drops the plaintext token from cfg.json once it is safely in NVS and this image can no longer
    // roll back: from setup() when the image is not pending verify, else at mark-valid (see tokenPlainOnDisk).
    void confirmTokenMove() {
      if (!tokenPlainOnDisk || !tokenInNvs) return;
      tokenPlainOnDisk = false;
      configNeedsWrite = true; // serviced by WLED's loop (wled.cpp), which calls addToConfig()
      Serial.println(F("glowline: token stored on the board, removing it from cfg.json"));
    }

    void pollHandshake() {
      while (client.available()) {
        String line = client.readStringUntil('\n');
        while (line.length() && (line[line.length() - 1] == '\r' || line[line.length() - 1] == '\n')) {
          line.remove(line.length() - 1);
        }
        if (line.length() == 0) {
          // Blank line: end of headers.
          if (handshakeStatusLine.indexOf(F("101")) < 0) {
            Serial.print(F("glowline ws: handshake rejected: "));
            Serial.println(handshakeStatusLine);
            // "HTTP/1.1 401 Unauthorized" -> 401 (0 if the line is malformed)
            int sp = handshakeStatusLine.indexOf(' ');
            int status = sp >= 0 ? handshakeStatusLine.substring(sp + 1).toInt() : 0;
            onDisconnected(F("handshake rejected"), "rejected");
            wsLastHttpStatus = status; // after onDisconnected(), which clears it
            return;
          }
          setState(WsState::CONNECTED);
          confirmHostMigration();
          wsLastError = nullptr;
          wsLastHttpStatus = 0;
          backoffMs = BACKOFF_MIN_MS; // reset backoff after a successful connect
          lastInboundAt = millis();
          lastPingSentAt = millis();
          Serial.print(F("glowline ws: connected, free heap: "));
          Serial.println(ESP.getFreeHeap());
#ifdef GLOWLINE_IMPROV_BLE
          glowlineWrongPwRestart = 0;  // a later rejected password may restart into setup mode again
#endif
          sendFrame(0x1, (const uint8_t*)"hello from glowline", 20);
          if (successSignalPending) {
            successSignalPending = false;
            startSuccessSignal();
          }

          // Mark-valid happens ONLY here, on a proven CONNECTED -- never in setup(), never on
          // WiFi association alone. A bad wss host/port baked into a new image would still pass a
          // WiFi-only check and roll back nothing; reaching this exact point is what actually
          // proves the new firmware can talk to the backend.
          if (otaPendingVerify) {
            esp_ota_mark_app_valid_cancel_rollback();
            otaPendingVerify = false;
            Serial.println(F("glowline ota: image marked valid (WS connected)"));
            clearInstallMarker();
            confirmTokenMove();
            // This confirms a different, working image -- whatever local block existed for a
            // previously-failed version no longer applies. See otaKnownBadVersion's own comment
            // for why this is the only place that clears it.
            if (otaKnownBadVersion.length() > 0) {
              otaKnownBadVersion = "";
              Preferences prefs;
              prefs.begin("ota", false);
              prefs.remove("failedVer");
              prefs.end();
            }
          }

          if (otaRollbackReportPending) sendOtaRolledBackFrame();
          if (otaFailurePending) sendOtaFailedFrame();

          checkForOtaUpdate(); // blocking; respects its own cooldown internally
          return;
        }
        if (handshakeStatusLine.length() == 0) handshakeStatusLine = line;
      }
      if (!client.connected()) {
        onDisconnected(F("closed during handshake"), "closed");
        return;
      }
      if (millis() - connectStartedAt > HANDSHAKE_TIMEOUT_MS) {
        onDisconnected(F("handshake timed out"), "timeout");
      }
    }

    void sendFrame(uint8_t opcode, const uint8_t* payload, size_t len) {
      uint8_t header[14];
      size_t hlen = 0;
      header[hlen++] = 0x80 | (opcode & 0x0F); // FIN + opcode
      if (len < 126) {
        header[hlen++] = 0x80 | (uint8_t)len;
      } else if (len < 65536) {
        header[hlen++] = 0x80 | 126;
        header[hlen++] = (uint8_t)((len >> 8) & 0xFF);
        header[hlen++] = (uint8_t)(len & 0xFF);
      } else {
        header[hlen++] = 0x80 | 127;
        for (int i = 7; i >= 0; i--) header[hlen++] = (uint8_t)((len >> (8 * i)) & 0xFF);
      }
      uint8_t mask[4];
      for (int i = 0; i < 4; i++) mask[i] = (uint8_t)random(0, 256);
      memcpy(&header[hlen], mask, 4);
      hlen += 4;
      client.write(header, hlen);

      uint8_t buf[64];
      size_t sent = 0;
      while (sent < len) {
        size_t chunk = (len - sent < sizeof(buf)) ? (len - sent) : sizeof(buf);
        for (size_t i = 0; i < chunk; i++) buf[i] = payload[sent + i] ^ mask[(sent + i) % 4];
        client.write(buf, chunk);
        sent += chunk;
      }
    }

    // Hands the payload to the same deserializeState() path the JSON API
    // (POST /json/state), WebSocket server, and UDP sync all use -- see
    // ws.cpp's WS_EVT_DATA handler and udp.cpp's incoming-packet handler for
    // the reference pattern this mirrors.
    void applyJsonState(const uint8_t* payload, size_t len) {
      if (!requestJSONBufferLock(JSON_LOCK_UNKNOWN)) {
        Serial.println(F("glowline ws: JSON buffer busy, not applied"));
        return;
      }
      DeserializationError error = deserializeJson(*pDoc, payload, len);
      JsonObject root = pDoc->as<JsonObject>();
      if (error || root.isNull()) {
        Serial.println(F("glowline ws: not valid JSON, not applied"));
        releaseJSONBufferLock();
        return;
      }
      deserializeState(root);
      releaseJSONBufferLock();
      Serial.println(F("glowline ws: applied to WLED state"));
    }

    // Unmistakable "setup worked" cue: brief full-brightness green, then
    // settle to solid white at 50%. Goes through the same applyJsonState()
    // path as everything else that changes WLED state.
    void startSuccessSignal() {
      successSignalPlaying = true;
      successSignalStartedAt = millis();
      Serial.println(F("glowline: first connect after config change -- playing success signal (green)"));
      static const char kGreen[] = "{\"on\":true,\"bri\":255,\"seg\":[{\"fx\":0,\"col\":[[0,255,0]]}]}";
      applyJsonState((const uint8_t*)kGreen, strlen(kGreen));
    }

    void finishSuccessSignal() {
      successSignalPlaying = false;
      Serial.println(F("glowline: success signal settling to solid white 50%"));
      static const char kWhite[] = "{\"on\":true,\"bri\":128,\"seg\":[{\"fx\":0,\"col\":[[255,255,255]]}]}";
      applyJsonState((const uint8_t*)kWhite, strlen(kWhite));
    }

    // Dispatches one inbound text frame per docs/DELIVERY-ACK.md Section 3: a server
    // probe gets an immediate probe_reply; a cue goes to apiCue (REQ-282); an enveloped glow push ({"v":1,"id":...,
    // "state":{...}}) is unwrapped and handed to deserializeState(), acked or nacked
    // by id; anything else (including a non-JSON "pong" reply to our own heartbeat,
    // or a device that predates this envelope) falls back to today's raw-state path.
    void handleTextFrame(const uint8_t* payload, size_t len) {
      if (!requestJSONBufferLock(JSON_LOCK_UNKNOWN)) {
        Serial.println(F("glowline ws: JSON buffer busy, not applied"));
        return;
      }
      DeserializationError error = deserializeJson(*pDoc, payload, len);
      JsonObject root = pDoc->as<JsonObject>();
      if (error || root.isNull()) {
        releaseJSONBufferLock();
        return; // not JSON at all -- harmless, matches applyJsonState()'s own error path
      }

      const char* type = root["type"] | (const char*)nullptr;
      if (type && strcmp(type, "probe") == 0) {
        String id = sanitizeForJsonString(String((const char*)(root["id"] | "")));
        releaseJSONBufferLock();
        String msg = String("{\"type\":\"probe_reply\",\"id\":\"") + id + "\"}";
        sendFrame(0x1, (const uint8_t*)msg.c_str(), msg.length());
        return;
      }

      if (type && strcmp(type, "rotate_token") == 0) {
        String id = sanitizeForJsonString(String((const char*)(root["id"] | "")));
        String newToken = String((const char*)(root["token"] | ""));
        releaseJSONBufferLock();
        handleRotateToken(id, newToken);
        return;
      }

      if (type && strcmp(type, "cue") == 0) {
        apiCue.offer(root, cueBusy());
        releaseJSONBufferLock();
        sendCueAnswers();
        return;
      }

      if (root.containsKey("v") && root.containsKey("id") && root.containsKey("state")) {
        String id = sanitizeForJsonString(String((const char*)(root["id"] | "")));
        JsonObject state = root["state"];
        bool stateMissing = state.isNull() || state.size() == 0; // absent, not an object, or {}
        StateSnap before = readStateSnap();
        // deserializeState() returns whether the caller asked for a full-state reply
        // (root["v"], wled00/json.cpp:372/537/573), not success, and WLED has no error
        // signal. So "applied" means handed to WLED (REQ-048).
        if (!stateMissing) deserializeState(state);
        releaseJSONBufferLock();
        noteServerPush(before);
        if (bootCuePhase != BootCuePhase::CUE_DONE) serverPushedDuringCue = true;
        String reason = "missing state";
        String msg = !stateMissing
          ? String("{\"type\":\"state_applied\",\"id\":\"") + id + "\"}"
          : String("{\"type\":\"state_rejected\",\"id\":\"") + id + "\",\"reason\":\"" + reason + "\"}";
        sendFrame(0x1, (const uint8_t*)msg.c_str(), msg.length());
        return;
      }

      // Raw un-enveloped state push. "view":true (REQ-032) marks the strip's own view; WLED's
      // deserializeState() ignores the key.
      StateSnap before = readStateSnap();
      bool isView = root["view"] | false;
      deserializeState(root);
      releaseJSONBufferLock();
      noteServerPush(before);
      if (bootCuePhase != BootCuePhase::CUE_DONE) serverPushedDuringCue = true;
      Serial.println(F("glowline ws: applied to WLED state"));
      if (isView) saveView();
    }

    void finishFrame() {
      lastInboundAt = millis(); // any complete frame counts as proof the connection is alive
      size_t len = (size_t)((payloadIdx < MAX_FRAME_PAYLOAD) ? payloadIdx : MAX_FRAME_PAYLOAD);
      switch (frameOpcode) {
        case 0x1: // text
        case 0x0: // continuation (treated as text here)
          Serial.print(F("glowline ws: received: "));
          if (frameMentionsToken(frameBuf, len)) Serial.print(F("[frame with a token, not shown]"));
          else Serial.write(frameBuf, len);
          if (payloadIdx > MAX_FRAME_PAYLOAD) Serial.print(F(" ...[truncated]"));
          Serial.println();
          handleTextFrame(frameBuf, len);
          break;
        case 0x8: // close
          Serial.println(F("glowline ws: received close frame"));
          onDisconnected(F("closed by peer"), "closed");
          break;
        case 0x9: // ping -> reply with pong
          Serial.println(F("glowline ws: received ping"));
          sendFrame(0xA, frameBuf, len);
          break;
        case 0xA: // pong
          Serial.println(F("glowline ws: received pong"));
          break;
        default:
          Serial.print(F("glowline ws: received frame, opcode="));
          Serial.println(frameOpcode);
          break;
      }
    }

    void pollFrames() {
      while (client.available()) {
        uint8_t b = (uint8_t)client.read();
        switch (frameState) {
          case FrameState::HEADER1:
            frameOpcode = b & 0x0F;
            frameState = FrameState::HEADER2;
            break;

          case FrameState::HEADER2: {
            frameMasked = b & 0x80;
            uint8_t len7 = b & 0x7F;
            maskIdx = 0;
            if (len7 < 126) {
              framePayloadLen = len7;
              payloadIdx = 0;
              frameState = frameMasked ? FrameState::MASK_KEY : FrameState::PAYLOAD;
              if (framePayloadLen == 0 && !frameMasked) { finishFrame(); frameState = FrameState::HEADER1; }
            } else if (len7 == 126) {
              extLenBytesNeeded = 2; extLenIdx = 0; frameState = FrameState::EXT_LEN;
            } else {
              extLenBytesNeeded = 8; extLenIdx = 0; frameState = FrameState::EXT_LEN;
            }
            break;
          }

          case FrameState::EXT_LEN:
            extLenBuf[extLenIdx++] = b;
            if (extLenIdx == extLenBytesNeeded) {
              framePayloadLen = 0;
              for (int i = 0; i < extLenBytesNeeded; i++) framePayloadLen = (framePayloadLen << 8) | extLenBuf[i];
              payloadIdx = 0;
              frameState = frameMasked ? FrameState::MASK_KEY : FrameState::PAYLOAD;
              if (framePayloadLen == 0) { finishFrame(); frameState = FrameState::HEADER1; }
            }
            break;

          case FrameState::MASK_KEY:
            maskKey[maskIdx++] = b;
            if (maskIdx == 4) {
              payloadIdx = 0;
              frameState = FrameState::PAYLOAD;
              if (framePayloadLen == 0) { finishFrame(); frameState = FrameState::HEADER1; }
            }
            break;

          case FrameState::PAYLOAD: {
            uint8_t decoded = frameMasked ? (uint8_t)(b ^ maskKey[payloadIdx % 4]) : b;
            if (payloadIdx < MAX_FRAME_PAYLOAD) frameBuf[payloadIdx] = decoded;
            payloadIdx++;
            if (payloadIdx >= framePayloadLen) {
              finishFrame();
              frameState = FrameState::HEADER1;
              if (wsState != WsState::CONNECTED) return; // finishFrame() may have disconnected us
            }
            break;
          }
        }
      }
    }

    // Sends a periodic ping and requires *something* back (a pong, or any
    // other inbound frame) within LIVENESS_TIMEOUT_MS. A TCP socket can
    // report connected() == true while the actual path is dead -- this is
    // what actually detects that and forces a reconnect.
    void checkLiveness() {
      unsigned long now = millis();
      if (now - lastInboundAt >= LIVENESS_TIMEOUT_MS) {
        Serial.print(F("glowline ws: no inbound frame in "));
        Serial.print(LIVENESS_TIMEOUT_MS / 1000);
        Serial.println(F("s, treating connection as dead"));
        onDisconnected(F("liveness timeout"), "timeout");
        return;
      }
      if (now - lastPingSentAt >= PING_INTERVAL_MS) {
        lastPingSentAt = now;
        Serial.println(F("glowline ws: sending ping"));
        sendFrame(0x9, nullptr, 0);
        // App-level heartbeat (docs/DELIVERY-ACK.md caps=heartbeat) -- distinct from the
        // control-frame ping above: the server answers this via its hibernation
        // auto-response without waking the Durable Object, and tracks it for staleness.
        static const char kHeartbeat[] = "ping";
        sendFrame(0x1, (const uint8_t*)kHeartbeat, strlen(kHeartbeat));
      }
    }

    // Ends the boot cue and hands the strip back to normal operation, off.
    // Without this, handleOverlayDraw() simply stops drawing and whatever
    // WLED's own default state was (orange, per beginStrip()) would show
    // through underneath -- exactly what this whole cue exists to avoid.
    // 1.6.0: ends on the last view (VIEW_FILE) with the saved power flag instead, when there is one;
    // and leaves the state alone if the server already pushed one while the cue was drawing.
    void finishBootCue() {
      bootCuePhase = BootCuePhase::CUE_DONE;
      Serial.println(F("glowline: boot cue finished"));
      if (serverPushedDuringCue) {
        Serial.println(F("glowline view: server pushed during the boot cue, keeping its state"));
        return;
      }
      if (restoreView()) return;
      // "tt":0: no fade. A fade would show WLED's own state under the cue (its default orange, at the
      // cue's brightness) while the overlay no longer draws: the orange seen on connect (REQ-140).
      static const char kOff[] = "{\"on\":false,\"tt\":0}";
      applyJsonState((const uint8_t*)kOff, strlen(kOff));
    }

    // Saves the state a "view":true push just applied, without power. Same serializeState() call
    // WLED uses for a preset with "ib" and "sb" (presets.cpp:245-249), so segments past the last
    // one are saved as {"stop":0} and removed again on restore.
    void saveView() {
      if (!requestJSONBufferLock(JSON_LOCK_UNKNOWN)) {
        Serial.println(F("glowline view: JSON buffer busy, view not saved"));
        return;
      }
      pDoc->clear();
      JsonObject root = pDoc->to<JsonObject>();
      serializeState(root, true, true, true);
      root.remove("on");
      String json;
      serializeJson(root, json);
      releaseJSONBufferLock();

      waitForStripIdle();
      File f = WLED_FS.open(VIEW_FILE, "r");
      bool same = f && f.size() == json.length() && f.readString() == json;
      if (f) f.close();
      if (same) {
        Serial.println(F("glowline view: unchanged, not written"));
        return;
      }
      f = WLED_FS.open(VIEW_FILE, "w");
      size_t written = f ? f.print(json) : 0;
      if (f) f.close();
      if (written != json.length()) {
        Serial.printf("glowline view: write FAILED (%u of %u bytes), reboot shows the previous view\n", written, json.length());
        WLED_FS.remove(VIEW_FILE); // a cut-off file would not parse; no file = today's off at boot
        return;
      }
      updateFSInfo();
      Serial.printf("glowline view: saved %u bytes, %u segments\n", json.length(), strip.getSegmentsNum());
    }

    // Applies VIEW_FILE with the saved power flag. False when there is no usable file (new board,
    // older firmware, or a view never pushed), so the caller falls back to off.
    bool restoreView() {
      File f = WLED_FS.open(VIEW_FILE, "r");
      if (!f) {
        Serial.println(F("glowline view: no saved view, strip off"));
        return false;
      }
      if (!requestJSONBufferLock(JSON_LOCK_UNKNOWN)) {
        f.close();
        Serial.println(F("glowline view: JSON buffer busy, saved view not applied"));
        return false;
      }
      DeserializationError error = deserializeJson(*pDoc, f);
      f.close();
      JsonObject root = pDoc->as<JsonObject>();
      if (error || root.isNull()) {
        releaseJSONBufferLock();
        Serial.printf("glowline view: saved view unreadable (%s), strip off\n", error.c_str());
        return false;
      }
      root["on"] = powerSaved;
      root["tt"] = 0; // straight from the cue to the view, no fade through WLED's state (finishBootCue())
      deserializeState(root);
      releaseJSONBufferLock();
      Serial.printf("glowline view: restored saved view, %u segments, power %s\n",
                    strip.getSegmentsNum(), powerSaved ? "on" : "off");
      return true;
    }

    // ---- Cue from the server (glowline_apicue.h, REQ-282) ----
    // It changes no WLED state: never `bri`, `briLast`, a segment or stateUpdated(). Only the outputs'
    // brightness is set, for the frame being drawn, and WLED's own current value goes back after it.

    // Something else has the strip. Realtime (LedFx, DDP) stops WLED's own render loop (wled.cpp loop()),
    // so a cue would be answered and never shown.
    bool cueBusy() {
      if (bootCuePhase != BootCuePhase::CUE_DONE || successSignalPlaying || realtimeMode || doReboot) return true;
#ifdef GLOWLINE_SERIAL_PROVISION
      if (burnInRun || burnInShowFailed) return true;
#endif
#ifdef GLOWLINE_IMPROV_BLE
      if (identifyActive) return true;
#endif
      return false;
    }

    // WLED limits the current of every output (BusManager::initializeABL()).
    static bool currentLimited() {
      for (size_t b = 0; b < BusManager::getNumBusses(); b++) {
        const Bus* bus = BusManager::getBus(b);
        if (!bus || !bus->isDigital()) continue;
        if (bus->getLEDCurrent() == 0) return false;
        if (BusManager::ablMilliampsMax() == 0 && bus->getMaxCurrent() == 0) return false;
      }
      return true;
    }

    // The cue's frame at a brightness the limiter won't clip, with WLED's own figures (BusManager::applyABL()).
    // With a limit per output instead of one for all, their sum: exact for one output, as on every Lumen board.
    uint8_t cueBriUnderLimit(const GlowlineApiCue::Frame& f, uint8_t viewBri, uint16_t total) {
      uint32_t budget = BusManager::ablMilliampsMax(), perLed = 0;
      bool perBus = budget == 0;
      for (size_t b = 0; b < BusManager::getNumBusses(); b++) {
        const Bus* bus = BusManager::getBus(b);
        if (!bus || !bus->isDigital()) continue;
        if (bus->getLEDCurrent() > perLed) perLed = bus->getLEDCurrent();
        if (perBus) budget += bus->getMaxCurrent();
      }
      if (perLed == 255) perLed = 12; // WLED's mark for WS2815 (BusDigital::estimateCurrent())
      budget = budget > MA_FOR_ESP ? budget - MA_FOR_ESP : 0;
      uint64_t sum = 0;
      if (!f.cue) {
        for (uint16_t i = 0; i < total; i++) {
          uint32_t c = strip.getPixelColor(i);
          if (gammaCorrectCol) c = gamma32(c);
          sum += R(c) + G(c) + B(c);
        }
      }
      return apiCue.underLimit(f, viewBri, sum, total, perLed, budget,
                               [](uint8_t v) -> uint8_t { return gammaCorrectCol ? gamma8(v) : v; });
    }

    // Hands the outputs' brightness back to WLED. The web server's task can change it in the same instant
    // (POST /json/state with no fade) and WS2812FX::setBrightness() wouldn't set it twice, so look again.
    static void restoreOutputBri() {
      uint8_t b;
      do {
        b = scaledBri(strip.getBrightness()); // what WS2812FX::setBrightness() gives the outputs
        BusManager::setBrightness(b);
      } while (b != scaledBri(strip.getBrightness()));
    }

    // From handleOverlayDraw(), which WS2812FX::show() calls before it paints the LEDs: the output
    // brightness is applied there, after this (bus_manager.cpp BusDigital::setPixelColor()).
    void drawCue() {
      if (!apiCue.active()) return;
      uint8_t viewBri = scaledBri(strip.getBrightness());
      bool limited = currentLimited();
      apiCueFrameAt = millis();
      GlowlineApiCue::Frame f;
      if (!apiCue.draw(apiCueFrameAt, cueBusy(), viewBri, limited, f)) {
        restoreOutputBri();
        return;
      }
      uint16_t total = strip.getLengthTotal();
      BusManager::setBrightness(limited ? cueBriUnderLimit(f, viewBri, total) : f.bri);
      if (!f.cue) return;
      uint16_t n = total > GLOWLINE_CUE_MAX_LEDS ? GLOWLINE_CUE_MAX_LEDS : total;
      for (uint16_t i = 0; i < total; i++) {
        uint32_t c = i < n ? apiCue.colourAt(i, n) : 0;
        strip.setPixelColor(i, RGBW32((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF, 0));
      }
    }

    void stopCue() {
      if (!apiCue.active()) return;
      apiCue.stop();
      restoreOutputBri();
      strip.trigger(); // one frame without the cue, also on an off strip
    }

    void tickCue() {
      if (apiCue.active()) {
        if (cueBusy() || apiCue.overdue(millis())) stopCue();
        else if (millis() - apiCueFrameAt >= FRAMETIME_FIXED) strip.trigger(); // an off strip isn't rendered (wled.cpp loop())
      }
      sendCueAnswers();
    }

    void sendCueAnswers() {
      char msg[112];
      while (apiCue.takeAnswer(msg, sizeof(msg))) {
        Serial.print(F("glowline cue: "));
        Serial.println(msg);
        if (wsState == WsState::CONNECTED) sendFrame(0x1, (const uint8_t*)msg, strlen(msg));
      }
    }

    // Keeps the NVS power flag in step with the strip once the boot cue is over. Brightness is not
    // power: only bri crossing zero counts, and it must hold for POWER_SETTLE_MS.
    void trackPower() {
      if (bootCuePhase != BootCuePhase::CUE_DONE) return;
      if (apiCue.active()) return; // a change made while a cue plays is saved after it
#ifdef GLOWLINE_SERIAL_PROVISION
      if (burnInRun || burnInShowFailed) return; // the burn-in's full brightness is not the owner's power
#endif
#ifdef GLOWLINE_IMPROV_BLE
      if (identifyActive) return;  // the pulses are not a power change
#endif
      bool on = bri > 0;
      if (on == powerSaved) { powerPending = false; return; }
      if (!powerPending) { powerPending = true; powerChangedAt = millis(); return; }
      if (millis() - powerChangedAt < POWER_SETTLE_MS) return;
      powerPending = false;
      waitForStripIdle();
      Preferences prefs;
      bool ok = prefs.begin(TOKEN_NVS_NS, false) && prefs.putBool(POWER_NVS_KEY, on) == 1;
      prefs.end();
      if (!ok) {
        // Tried again after the next settle; the flag stays as it was.
        Serial.println(F("glowline view: power flag NVS write FAILED"));
        powerChangedAt = millis();
        powerPending = true;
        return;
      }
      powerSaved = on;
      Serial.printf("glowline view: power flag saved (%s)\n", on ? "on" : "off");
    }

    // Advances the boot cue's phase based on elapsed time and WiFi state.
    // Call once per loop() tick; the actual pixel painting happens in
    // handleOverlayDraw() so it stays exactly in sync with what's shown.
    // Why this boot started, from the chip (esp_reset_reason()): "brownout" after the supply sagged
    // (a 5 V brick hit with a step load), "power_on" after a plug-in, "crash" / "watchdog" after a
    // fault, "restart" after the firmware's own restart (setup done, OTA, BLE session). REQ-140.
    static const char* resetReasonName() {
      switch (esp_reset_reason()) {
        case ESP_RST_POWERON:    return "power_on";
        case ESP_RST_BROWNOUT:   return "brownout";
        case ESP_RST_PWR_GLITCH: return "power_glitch";
        case ESP_RST_PANIC:
        case ESP_RST_CPU_LOCKUP: return "crash";
        case ESP_RST_INT_WDT:
        case ESP_RST_TASK_WDT:
        case ESP_RST_WDT:        return "watchdog";
        case ESP_RST_SW:         return "restart";
        case ESP_RST_DEEPSLEEP:  return "deep_sleep";
        case ESP_RST_EXT:        return "external";
        default:                 return "other";
      }
    }

    // Whole seconds since this boot, sent as &up= next to &rst= so the server counts each boot once
    // (boot time = connect time - up) and a Wi-Fi reconnect adds none. esp_timer_get_time(), not
    // millis(): millis() is 32-bit and wraps after ~49.7 days, which would look like a new boot. REQ-146.
    static uint32_t uptimeSeconds() {
      return (uint32_t)(esp_timer_get_time() / 1000000LL);
    }

    void advanceBootCue() {
      if (bootCuePhase == BootCuePhase::CUE_DONE) return;
      bool saved = WLED_WIFI_CONFIGURED;
      BootCuePhase next = GlowlineCue::next(bootCuePhase, millis() - bootCuePhaseStartedAt, saved, WLED_CONNECTED);
      if (next == bootCuePhase) return;
      switch (next) {
        case BootCuePhase::CUE_FILL:      bootCueFillStartedAt = millis(); break;
        case BootCuePhase::CUE_ORANGE:    Serial.println(F("glowline: boot cue -- no WiFi saved, waiting for setup")); break;
        case BootCuePhase::CUE_GREEN:     Serial.println(F("glowline: boot cue -- WiFi connected")); break;
        case BootCuePhase::CUE_RED:       Serial.println(F("glowline: boot cue -- WiFi did not connect in time")); break;
        case BootCuePhase::CUE_DONE:      finishBootCue(); return;
        default: break;
      }
      bootCuePhase = next;
      bootCuePhaseStartedAt = millis();
    }

    // ---- OTA update helpers (docs/OTA.md Section 5) ----

    static const char* selectOtaKey(const String& keyId) {
      if (keyId == "primary") return kOtaKeyPrimary;
      if (keyId == "spare") return kOtaKeySpare;
      return nullptr;
    }

    // ota_failed's error field is hand-embedded into a JSON string, not run through a serializer --
    // strip anything that would break that (quotes, control chars) rather than properly escaping
    // it, since this is a short diagnostic string, not structured data. Matters because the HTTP
    // 400+ path embeds a real response body here, which is externally-influenced content.
    static String sanitizeForJsonString(const String& in, size_t maxLen = 120) {
      String out;
      for (size_t i = 0; i < in.length() && out.length() < maxLen; i++) {
        char c = in[i];
        if (c == '"' || c == '\\' || (uint8_t)c < 0x20) continue;
        out += c;
      }
      return out;
    }

    // https://<host>[:port]/<path-and-query> -> host/port/path. Only https:// is ever expected;
    // the manifest's url is otherwise opaque -- whatever's after the host is forwarded as-is.
    static bool parseHttpsUrl(const String& url, String& host, uint16_t& port, String& path) {
      if (!url.startsWith("https://")) return false;
      int hostStart = 8; // strlen("https://")
      int pathStart = url.indexOf('/', hostStart);
      String hostPort = (pathStart < 0) ? url.substring(hostStart) : url.substring(hostStart, pathStart);
      path = (pathStart < 0) ? "/" : url.substring(pathStart);

      int colonIdx = hostPort.indexOf(':');
      if (colonIdx < 0) {
        host = hostPort;
        port = 443;
      } else {
        host = hostPort.substring(0, colonIdx);
        port = (uint16_t)hostPort.substring(colonIdx + 1).toInt();
      }
      return host.length() > 0;
    }

    // Exponential backoff on SSL/connection failures specifically (500ms, 1s, 2s -- max 3 tries),
    // never on HTTP-level errors (those fail immediately below, no retry). Credited: this exact
    // schedule, and the reasoning (ESP32 TLS hardware-accelerator flakiness under load), come from
    // the reference OTA implementation docs/OTA.md Section 2 compares against. Takes the client to
    // use as a parameter rather than assuming the shared wss `client` member: the download reuses
    // that member deliberately (after explicitly closing the wss link first -- see
    // performOtaDownload()), but /ota/check must NOT touch it at all, since the wss link is still
    // live at that point (see checkForOtaUpdate(), which passes its own local WiFiClientSecure).
    bool connectHttpsWithRetry(WiFiClientSecure& c, const String& host, uint16_t port) {
      static const unsigned long kDelaysMs[] = {500, 1000, 2000};
      for (int attempt = 0; attempt < 3; attempt++) {
        useCertBundle(c);
        c.setHandshakeTimeout(10);
        c.setPlainStart();
        if (c.connect(host.c_str(), port, 10000)) {
          if (runTlsHandshake(c, F("glowline ota"))) return true;
        }
        Serial.print(F("glowline ota: connect/TLS attempt "));
        Serial.print(attempt + 1);
        Serial.println(F(" failed"));
        c.stop();
        if (attempt < 2) delay(kDelaysMs[attempt]);
      }
      return false;
    }

    // For a response body that comfortably fits in RAM -- the manifest JSON, or an HTTP error
    // body. Never used for the firmware binary itself (see performOtaDownload(), which streams
    // straight into Update.write() without ever buffering the whole thing). Uses
    // "Connection: close" so end-of-body is just end-of-stream, no chunked-transfer handling
    // needed for these small, server-controlled responses. `c` is caller-owned -- see
    // connectHttpsWithRetry()'s comment on why this never assumes the shared wss `client` member.
    // REQ-025: the device token goes in this header, never in a URL. Never logged.
    void printAuthHeader(WiFiClientSecure& c) {
      c.print(F("Authorization: Bearer "));
      c.print(wsToken);
      c.print(F("\r\n"));
    }

    // The token is sent only to the board's own device host (the one /ws uses). The manifest's url
    // may name any https host (see performOtaDownload()), and the token must not go to a third party.
    bool isDeviceHost(const String& host, uint16_t port) {
      return port == wsPort && host.equalsIgnoreCase(wsHost);
    }

    bool httpGetSmall(WiFiClientSecure& c, const String& host, uint16_t port, const String& path, int& status, String& body, int& retryAfterSec) {
      status = 0;
      body = "";
      retryAfterSec = -1;
      if (!connectHttpsWithRetry(c, host, port)) return false;

      Serial.print(F("glowline ota: free heap after /ota/check TLS handshake: "));
      Serial.println(ESP.getFreeHeap());

      c.print(F("GET "));
      c.print(path);
      c.print(F(" HTTP/1.1\r\nHost: "));
      c.print(host);
      c.print(F("\r\n"));
      if (isDeviceHost(host, port)) printAuthHeader(c);
      c.print(F("Connection: close\r\n\r\n"));

      String statusLine = "";
      bool headersDone = false;
      unsigned long startedAt = millis();
      while (millis() - startedAt < 10000) {
        while (c.available()) {
          String line = c.readStringUntil('\n');
          while (line.length() && (line[line.length() - 1] == '\r' || line[line.length() - 1] == '\n')) line.remove(line.length() - 1);
          if (!headersDone) {
            if (statusLine.length() == 0) {
              statusLine = line;
              int sp1 = line.indexOf(' ');
              int sp2 = line.indexOf(' ', sp1 + 1);
              if (sp1 > 0 && sp2 > sp1) status = line.substring(sp1 + 1, sp2).toInt();
            } else if (line.length() == 0) {
              headersDone = true;
            } else if (line.startsWith("Retry-After:") || line.startsWith("retry-after:")) {
              retryAfterSec = line.substring(line.indexOf(':') + 1).toInt();
            }
          } else {
            body += line;
            body += '\n';
          }
        }
        if (!c.connected() && !c.available()) break;
      }
      c.stop();
      return statusLine.length() > 0;
    }

    // Rebuilds the exact signed byte string (docs/OTA.md Section 3's addendum) and verifies it
    // against whichever embedded key `keyId` selects. `url` is deliberately excluded from this --
    // it's untrusted transport, policed instead by the SHA-256 comparison after download.
    bool verifyManifestSignature(const String& version, uint32_t size, const String& sha256, const String& keyId, const String& signatureB64) {
      const char* pem = selectOtaKey(keyId);
      if (!pem) {
        Serial.print(F("glowline ota: unknown keyId: "));
        Serial.println(keyId);
        return false;
      }

      String signedBytes = version + "\n" + String(size) + "\n" + sha256 + "\n" + keyId;

      uint8_t hash[32];
      mbedtls_sha256_context shaCtx;
      mbedtls_sha256_init(&shaCtx);
      mbedtls_sha256_starts(&shaCtx, 0 /* SHA-256, not SHA-224 */);
      mbedtls_sha256_update(&shaCtx, (const unsigned char*)signedBytes.c_str(), signedBytes.length());
      mbedtls_sha256_finish(&shaCtx, hash);
      mbedtls_sha256_free(&shaCtx);

      uint8_t sigBuf[128];
      size_t sigLen = 0;
      if (mbedtls_base64_decode(sigBuf, sizeof(sigBuf), &sigLen, (const unsigned char*)signatureB64.c_str(), signatureB64.length()) != 0) {
        Serial.println(F("glowline ota: signature is not valid base64"));
        return false;
      }

      mbedtls_pk_context pk;
      mbedtls_pk_init(&pk);
      int ret = mbedtls_pk_parse_public_key(&pk, (const unsigned char*)pem, strlen(pem) + 1);
      if (ret != 0) {
        Serial.print(F("glowline ota: failed to parse embedded public key, keyId="));
        Serial.println(keyId);
        mbedtls_pk_free(&pk);
        return false;
      }

      ret = mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, hash, sizeof(hash), sigBuf, sigLen);
      mbedtls_pk_free(&pk);

      if (ret != 0) {
        Serial.print(F("glowline ota: signature verification FAILED, mbedtls error -0x"));
        Serial.println(-ret, HEX);
        return false;
      }
      Serial.print(F("glowline ota: signature verified OK, keyId="));
      Serial.println(keyId);
      return true;
    }

    // Set once, right before the blocking check/download sequence starts. loop() is about to stop
    // iterating normally -- from under a second (a plain 204) to tens of seconds (an actual
    // download) -- so nothing will call strip.show() again on its own until this returns. This is
    // the only way anything reaches the physical LEDs during that window: a direct, out-of-band
    // render, bypassing the normal per-frame pipeline entirely. Dim solid blue, chosen to be
    // distinct from every other cue this usermod uses (the boot cue's white/green/red, the
    // config-save success signal's green/white) -- so it reads as "doing something on purpose,"
    // not as a crash or a frozen boot cue.
    void showOtaUpdatingCue() {
      stopCue();
      bri = OTA_CUE_BRI;
      offMode = false;
      uint16_t total = strip.getLengthTotal();
      if (total > GLOWLINE_CUE_MAX_LEDS) total = GLOWLINE_CUE_MAX_LEDS; // see GLOWLINE_CUE_MAX_LEDS's comment
      for (uint16_t i = 0; i < total; i++) strip.setPixelColor(i, RGBW32(0, 0, 255, 0));
      strip.show();
    }

    // Clears the updating cue after a failed attempt -- a successful one reboots instead, making
    // this moot. Goes through applyJsonState like every other post-boot-cue state change (normal
    // per-frame rendering has resumed by the time this runs), not another direct strip.show().
    void clearOtaUpdatingCue() {
      static const char kOff[] = "{\"on\":false}";
      applyJsonState((const uint8_t*)kOff, strlen(kOff));
    }

    // Records a failure to report once reconnected (the wss link may already be closed at this
    // point -- see performOtaDownload()), clears the updating cue, and re-arms the normal
    // reconnect path. Never sends anything itself; pollHandshake() sends the deferred report the
    // next time CONNECTED fires.
    void recordOtaFailure(const String& reason) {
      Serial.print(F("glowline ota: FAILED: "));
      Serial.println(reason);
      otaFailurePending = true;
      otaFailureReason = sanitizeForJsonString(reason);
      clearOtaUpdatingCue();
      resetAndScheduleImmediateConnect();
    }

    // NVS ota/installing. The bootloader rolls back an image that reboots while still
    // PENDING_VERIFY (marks it ABORTED and boots the previous one; ESP-IDF
    // bootloader_support/include/esp_flash_partitions.h:69-72),
    // and the image it falls back to would never know. So the pull OTA records the version it is
    // installing, and at boot a different running version means that version was rolled back:
    // it becomes failedVer + rbPending, and the normal path reports ota_result rolled_back.
    // A matching marker is cleared at mark-valid (pollHandshake()), or at boot if this image isn't
    // PENDING_VERIFY. Boards before this release never wrote it, so their rollbacks stay unreported.
    void setInstallMarker(const String& version) {
      Preferences prefs;
      bool ok = prefs.begin("ota", false) && prefs.putString("installing", version) == version.length();
      prefs.end();
      Serial.print(F("glowline ota: install marker set to "));
      Serial.print(version);
      Serial.println(ok ? F("") : F(" -- NVS WRITE FAILED, a rollback of it won't be reported"));
    }

    void clearInstallMarker() {
      Preferences prefs;
      if (prefs.begin("ota", false) && prefs.isKey("installing")) {
        prefs.remove("installing");
        Serial.println(F("glowline ota: install marker cleared"));
      }
      prefs.end();
    }

    // Called once from setup(), after otaPendingVerify is known and before failedVer/rbPending are read.
    void checkInstallMarker() {
      Preferences prefs;
      if (!prefs.begin("ota", false)) return;
      if (!prefs.isKey("installing")) {
        prefs.end();
        return;
      }
      String installing = prefs.getString("installing", "");
      if (installing != String(F(GLOWLINE_FW_VERSION))) {
        prefs.putString("failedVer", installing);
        prefs.putBool("rbPending", true);
        prefs.remove("installing");
        Serial.print(F("glowline ota: install marker says "));
        Serial.print(installing);
        Serial.println(F(" was installed, but this image is running -- the bootloader rolled it back"));
      } else if (!otaPendingVerify) {
        prefs.remove("installing");
        Serial.println(F("glowline ota: install marker matches this already-valid image -- cleared"));
      } else {
        Serial.println(F("glowline ota: install marker matches this image -- cleared once marked valid"));
      }
      prefs.end();
    }

    void sendOtaFailedFrame() {
      String msg = String("{\"type\":\"ota_result\",\"status\":\"failed\",\"error\":\"") + otaFailureReason + "\"}";
      sendFrame(0x1, (const uint8_t*)msg.c_str(), msg.length());
      Serial.print(F("glowline ota: sent failed report: "));
      Serial.println(otaFailureReason);
      otaFailurePending = false;
      otaFailureReason = "";
    }

    void sendOtaRolledBackFrame() {
      String msg = String("{\"type\":\"ota_result\",\"status\":\"rolled_back\",\"version\":\"") + otaKnownBadVersion + "\"}";
      sendFrame(0x1, (const uint8_t*)msg.c_str(), msg.length());
      Serial.print(F("glowline ota: sent rolled_back report for version "));
      Serial.println(otaKnownBadVersion);
      otaRollbackReportPending = false;
      Preferences prefs;
      prefs.begin("ota", false);
      prefs.putBool("rbPending", false);
      prefs.end();
    }

    // Downloads and flashes a verified update. By the time this is called, the signature has
    // already passed (checkForOtaUpdate()) -- this function's only remaining job is to fetch the
    // bytes, prove via SHA-256 that they're the bytes the manifest actually described, and commit
    // or abandon accordingly. Blocking throughout; see the class-level OTA comment for why.
    void performOtaDownload(const String& version, uint32_t size, const String& url, const String& sha256Hex) {
      String host, path;
      uint16_t port;
      if (!parseHttpsUrl(url, host, port, path)) {
        recordOtaFailure(F("manifest url not https"));
        return;
      }

      Serial.print(F("glowline ota: verified update available, version "));
      Serial.print(version);
      Serial.print(F(", size "));
      Serial.println(size);

      showOtaUpdatingCue();

      // Close the wss link before downloading: running its TLS session concurrently with the
      // download's own would mean two mbedtls sessions' record buffers live in internal SRAM at
      // once (~40KB each, based on this usermod's own measured wss-handshake heap cost). The
      // existing backoff/reconnect state machine already handles bringing it back afterward.
      client.stop();
      setState(WsState::DISCONNECTED);
      Serial.print(F("glowline ota: free heap after closing wss link: "));
      Serial.println(ESP.getFreeHeap());

      if (!connectHttpsWithRetry(client, host, port)) {
        recordOtaFailure(F("download: connect/TLS failed"));
        return;
      }
      Serial.print(F("glowline ota: free heap after download TLS connect: "));
      Serial.println(ESP.getFreeHeap());

      bool sendToken = isDeviceHost(host, port);
      Serial.print(F("glowline ota: download from "));
      Serial.print(host);
      Serial.println(sendToken ? F(" (device host: token in the Authorization header)")
                               : F(" (not the device host: no token sent)"));
      client.print(F("GET "));
      client.print(path);
      client.print(F(" HTTP/1.1\r\nHost: "));
      client.print(host);
      client.print(F("\r\n"));
      if (sendToken) printAuthHeader(client);
      client.print(F("Connection: close\r\n\r\n"));

      String statusLine = "";
      bool headersDone = false;
      int status = 0;
      long contentLength = -1;
      unsigned long headerStartedAt = millis();
      while (!headersDone && millis() - headerStartedAt < 10000) {
        while (client.available()) {
          String line = client.readStringUntil('\n');
          while (line.length() && (line[line.length() - 1] == '\r' || line[line.length() - 1] == '\n')) line.remove(line.length() - 1);
          if (statusLine.length() == 0) {
            statusLine = line;
            int sp1 = line.indexOf(' ');
            int sp2 = line.indexOf(' ', sp1 + 1);
            if (sp1 > 0 && sp2 > sp1) status = line.substring(sp1 + 1, sp2).toInt();
          } else if (line.length() == 0) {
            headersDone = true;
            break;
          } else if (line.startsWith("Content-Length:") || line.startsWith("content-length:")) {
            contentLength = line.substring(line.indexOf(':') + 1).toInt();
          }
        }
        if (!client.connected() && !client.available()) break;
      }

      // Read the response body for a 400+ error rather than trusting client.lastError() -- that
      // surfaces SSL-library errors, not HTTP error text, so using it here would silently swallow
      // whatever the server actually said.
      if (status != 200) {
        String body;
        unsigned long bodyStart = millis();
        while (millis() - bodyStart < 5000 && (client.available() || client.connected())) {
          while (client.available() && body.length() < 200) body += (char)client.read();
        }
        client.stop();
        recordOtaFailure(String("download: HTTP ") + status + ": " + body);
        return;
      }
      if (contentLength <= 0) {
        client.stop();
        recordOtaFailure(F("download: missing/invalid Content-Length"));
        return;
      }

      // Pause the other usermods the way WLED's own OTA does (wled00/ota_update.cpp:239):
      // audioreactive suspends its FFT task and closes its UDP socket before flash is written. A
      // successful update reboots below; every failure return resumes them (destructor).
      struct UsermodUpdatePause {
        UsermodUpdatePause()  { UsermodManager::onUpdateBegin(true); }
        ~UsermodUpdatePause() { UsermodManager::onUpdateBegin(false); }
      } usermodPause;

      if (!Update.begin((size_t)contentLength)) {
        client.stop();
        recordOtaFailure(F("download: Update.begin() failed (not enough free space?)"));
        return;
      }
      Serial.print(F("glowline ota: free heap after Update.begin(): "));
      Serial.println(ESP.getFreeHeap());

      mbedtls_sha256_context shaCtx;
      mbedtls_sha256_init(&shaCtx);
      mbedtls_sha256_starts(&shaCtx, 0);

      uint8_t buf[512];
      long remaining = contentLength;
      unsigned long lastByteAt = millis();
      bool streamError = false;
      while (remaining > 0) {
        int avail = client.available();
        if (avail > 0) {
          int toRead = avail > (int)sizeof(buf) ? (int)sizeof(buf) : avail;
          if (toRead > remaining) toRead = (int)remaining;
          int n = client.read(buf, toRead);
          if (n > 0) {
            mbedtls_sha256_update(&shaCtx, buf, n);
            Update.write(buf, n);
            remaining -= n;
            lastByteAt = millis();
          }
        } else if (!client.connected()) {
          streamError = true;
          break;
        } else if (millis() - lastByteAt > 15000) {
          Serial.println(F("glowline ota: download stalled, aborting"));
          streamError = true;
          break;
        }
      }
      client.stop();

      if (streamError || remaining > 0) {
        mbedtls_sha256_free(&shaCtx);
        Update.abort();
        recordOtaFailure(F("download: connection dropped before completion"));
        return;
      }

      uint8_t hash[32];
      mbedtls_sha256_finish(&shaCtx, hash);
      mbedtls_sha256_free(&shaCtx);

      char hashHex[65];
      for (int i = 0; i < 32; i++) snprintf(&hashHex[i * 2], 3, "%02x", hash[i]);
      hashHex[64] = '\0';

      String expected = sha256Hex;
      expected.toLowerCase();
      if (String(hashHex) != expected) {
        Serial.print(F("glowline ota: SHA-256 MISMATCH, got "));
        Serial.print(hashHex);
        Serial.print(F(", expected "));
        Serial.println(expected);
        Update.abort();
        recordOtaFailure(F("download: sha256 mismatch"));
        return;
      }

      // Only past this point does anything touch the boot partition selector -- see this
      // usermod's confirmation (readme/commit message) that a power loss at any point before here
      // leaves the currently-running, already-working image untouched.
      setInstallMarker(version); // before the boot partition switches; see checkInstallMarker()
      if (!Update.end(true)) {
        clearInstallMarker();
        recordOtaFailure(F("download: Update.end() failed"));
        return;
      }

      Serial.println(F("glowline ota: update written and verified, rebooting"));
      ESP.restart();
    }

    // Manifest check: sub-second. Runs once per WS CONNECTED transition (called from
    // pollHandshake()), gated by otaCheckBlockedUntil so a flapping connection can't hammer
    // /ota/check. Uses its own WiFiClientSecure, entirely separate from the wss `client` member --
    // that link is still live at this point (the download is the only thing that closes it first,
    // deliberately, because it's a multi-megabyte transfer worth avoiding two concurrent TLS
    // sessions for; this check is small and must not disturb a working connection). Confirmed on
    // hardware: reusing `client` here tore down the live wss socket immediately, and the request
    // itself then failed too -- every check was silently killing the connection it ran inside of.
    // Free heap at check time comfortably covers a second TLS session (measured: ~155KB free
    // before the check, ~41KB for a handshake, leaving ~114KB) -- see the heap log right after
    // connect below, and confirm it holds on real hardware, not just this arithmetic.
    void checkForOtaUpdate() {
      if ((long)(millis() - otaCheckBlockedUntil) < 0) return;
      otaCheckBlockedUntil = millis() + OTA_CHECK_COOLDOWN_MS;

      Serial.print(F("glowline ota: free heap before /ota/check: "));
      Serial.println(ESP.getFreeHeap());

      String path = String("/ota/check?device=") + urlEncode(wsDeviceId) + "&fw=" + urlEncode(String(F(GLOWLINE_FW_VERSION)));
      Serial.print(F("glowline ota: GET "));
      Serial.print(path);
      Serial.println(F(" (token in the Authorization header)"));

      WiFiClientSecure otaCheckClient;
      int status = 0;
      String body;
      int retryAfterSec = -1;
      if (!httpGetSmall(otaCheckClient, wsHost, wsPort, path, status, body, retryAfterSec)) {
        Serial.println(F("glowline ota: /ota/check request failed (connection-level) -- wss link untouched"));
        return; // transient -- the next CONNECTED (or reconnect) tries again; never touches wsState/client
      }

      if (status == 204) {
        Serial.println(F("glowline ota: /ota/check -- 204, nothing to do"));
        return;
      }
      if (status == 429) {
        unsigned long retryMs = (retryAfterSec > 0) ? (unsigned long)retryAfterSec * 1000UL : OTA_CHECK_COOLDOWN_MS;
        if (retryMs < OTA_CHECK_COOLDOWN_MS) retryMs = OTA_CHECK_COOLDOWN_MS;
        otaCheckBlockedUntil = millis() + retryMs;
        Serial.print(F("glowline ota: /ota/check -- 429, backing off "));
        Serial.print(retryMs);
        Serial.println(F(" ms"));
        return;
      }
      if (status >= 400) {
        Serial.print(F("glowline ota: /ota/check -- HTTP "));
        Serial.print(status);
        Serial.print(F(": "));
        Serial.println(body);
        return;
      }
      if (status != 200) {
        Serial.print(F("glowline ota: /ota/check -- unexpected status "));
        Serial.println(status);
        return;
      }

      // Own small JSON document rather than WLED's shared pDoc -- pDoc is sized for WLED state
      // JSON, and this runs from inside the WS-connected path, not guaranteed free of a
      // concurrent applyJsonState() use.
      StaticJsonDocument<1024> manifestDoc;
      DeserializationError err = deserializeJson(manifestDoc, body);
      if (err) {
        Serial.print(F("glowline ota: manifest is not valid JSON: "));
        Serial.println(err.c_str());
        return;
      }
      String version = manifestDoc["version"] | "";
      uint32_t size = manifestDoc["size"] | 0;
      String url = manifestDoc["url"] | "";
      String sha256 = manifestDoc["sha256"] | "";
      String keyId = manifestDoc["keyId"] | "";
      String signature = manifestDoc["signature"] | "";
      if (version.length() == 0 || size == 0 || url.length() == 0 || sha256.length() == 0 || keyId.length() == 0 || signature.length() == 0) {
        Serial.println(F("glowline ota: manifest missing required field(s)"));
        return;
      }

      if (version == otaKnownBadVersion) {
        Serial.print(F("glowline ota: refusing known-bad version locally: "));
        Serial.println(version);
        return;
      }

      if (!verifyManifestSignature(version, size, sha256, keyId, signature)) return; // already logged why

      performOtaDownload(version, size, url, sha256);
    }

    // Token storage (see tokenPlainOnDisk). Returns true only if NVS now holds exactly `token`.
    bool saveTokenToNvs(const String& token) {
      Preferences prefs;
      if (!prefs.begin(TOKEN_NVS_NS, false)) return false;
      if (token.length() == 0) prefs.remove("token");
      else prefs.putString("token", token);
      bool ok = prefs.getString("token", "") == token;
      prefs.end();
      return ok;
    }

    // Local state reports (REQ-017; contracts/firmware.md "state"). The server knows what it pushed;
    // stateBaseline is the state it is known to have. Anything else that changes these fields (the
    // owner's app over the LAN, WLED's UI, a button, this usermod's own cues) is sent as one `state`
    // message once it has settled, at most once per STATE_REPORT_MIN_MS, last state winning. Audio
    // sync changes none of these fields, so music mode sends nothing. The baseline survives
    // reconnects, so a change made while offline is reported after the next connect.
    struct StateSnap {
      bool on; uint8_t bri, fx, pal, r, g, b;
      bool operator==(const StateSnap& o) const {
        return on == o.on && bri == o.bri && fx == o.fx && pal == o.pal && r == o.r && g == o.g && b == o.b;
      }
    };
    static const unsigned long STATE_REPORT_MIN_MS = 2000;
    static const unsigned long STATE_SETTLE_MS = 250; // skip the intermediate values of a slider drag
    StateSnap stateBaseline = {};
    bool stateBaselineSet = false;
    bool stateDirty = false;
    unsigned long stateDirtySince = 0;
    bool stateReportedOnce = false;
    unsigned long lastStateReportAt = 0;

    // Same values WLED's JSON API shows (json.cpp:650-651); fx, pal and col from segment 0.
    static StateSnap readStateSnap() {
      Segment& seg = strip.getSegment(0);
      uint32_t c = seg.colors[0];
      return StateSnap{bri > 0, briLast, seg.mode, seg.palette, R(c), G(c), B(c)};
    }

    // After a server push: the server now knows the resulting state -- unless a local change was
    // still waiting to be reported, in which case the next report carries both.
    void noteServerPush(const StateSnap& before) {
      if (stateBaselineSet && !(before == stateBaseline)) return;
      stateBaseline = readStateSnap();
      stateBaselineSet = true;
      stateDirty = false;
    }

    void checkStateReport() {
      if (successSignalPlaying) return; // report where the cue settles, not its green phase
      if (apiCue.active()) return; // a change made during a cue is reported after it
      StateSnap now = readStateSnap();
      if (!stateBaselineSet) { stateBaseline = now; stateBaselineSet = true; return; }
      if (now == stateBaseline) { stateDirty = false; return; }
      if (!stateDirty) { stateDirty = true; stateDirtySince = millis(); }
      if (millis() - stateDirtySince < STATE_SETTLE_MS) return;
      if (stateReportedOnce && millis() - lastStateReportAt < STATE_REPORT_MIN_MS) return;
      char msg[112];
      int n = snprintf(msg, sizeof(msg),
        "{\"type\":\"state\",\"on\":%s,\"bri\":%u,\"fx\":%u,\"pal\":%u,\"col\":[%u,%u,%u]}",
        now.on ? "true" : "false", now.bri, now.fx, now.pal, now.r, now.g, now.b);
      sendFrame(0x1, (const uint8_t*)msg, (size_t)n);
      Serial.print(F("glowline ws: sent state report: "));
      Serial.println(msg);
      stateBaseline = now;
      stateDirty = false;
      stateReportedOnce = true;
      lastStateReportAt = millis();
    }

    // Any inbound frame containing "token" (rotate_token today) is kept out of the serial log.
    static bool frameMentionsToken(const uint8_t* buf, size_t len) {
      static const char kNeedle[] = "token";
      const size_t n = sizeof(kNeedle) - 1;
      for (size_t i = 0; i + n <= len; i++) {
        if (memcmp(buf + i, kNeedle, n) == 0) return true;
      }
      return false;
    }

    // Printable ASCII without spaces, 1-128 chars, and not the Settings mask (TOKEN_MASK).
    static bool isUsableToken(const String& token) {
      if (token.length() == 0 || token.length() > 128) return false;
      for (size_t i = 0; i < token.length(); i++) {
        char c = token[i];
        if (c < 0x21 || c > 0x7E) return false;
      }
      return !isAsterisksOnly(token.c_str(), 129);
    }

    // rotate_token (REQ-021; contracts/firmware.md): the server replaces this board's token over the
    // certificate-verified socket. The new token goes to NVS only -- never cfg.json, never serial,
    // never echoed. The current connection stays up; /ota/check and the next /ws connect use the new
    // token. The server accepts both tokens until the board connects with the new one, so a crash
    // or power cut between the save and the ack is harmless, and a resend of the same token is
    // acked again.
    void handleRotateToken(const String& id, const String& newToken) {
      const char* reason = nullptr;
      if (otaPendingVerify) {
        // Can't happen while connected (mark-valid runs on 101), but an image that can still roll
        // back must keep the token that older firmware reads from cfg.json.
        reason = "not_ready";
      } else if (!isUsableToken(newToken)) {
        reason = "invalid_token";
      } else if (newToken != wsToken || !tokenInNvs) {
        if (saveTokenToNvs(newToken)) {
          wsToken = newToken;
          tokenInNvs = true;
          if (tokenPlainOnDisk) {
            tokenPlainOnDisk = false;
            configNeedsWrite = true; // replace the old plaintext token in cfg.json with the mask
          }
        } else {
          // The NVS copy is now unknown: put the current token back so a reboot still connects.
          tokenInNvs = saveTokenToNvs(wsToken);
          reason = "save_failed";
        }
      }
      String msg = reason
        ? String("{\"type\":\"token_rejected\",\"id\":\"") + id + "\",\"reason\":\"" + reason + "\"}"
        : String("{\"type\":\"token_rotated\",\"id\":\"") + id + "\"}";
      sendFrame(0x1, (const uint8_t*)msg.c_str(), msg.length());
      Serial.print(F("glowline ws: rotate_token -> "));
      Serial.println(reason ? reason : "saved");
    }

    String loadTokenFromNvs() {
      Preferences prefs;
      if (!prefs.begin(TOKEN_NVS_NS, true)) return String(""); // namespace doesn't exist yet
      String token = prefs.getString("token", "");
      prefs.end();
      return token;
    }

    // Runs on the Wi-Fi event task. Keeps the cause of the last failed STA attempt for /json/info.
    void onStaEvent(arduino_event_id_t event, arduino_event_info_t info) {
      switch (event) {
        case ARDUINO_EVENT_WIFI_STA_CONNECTED:
          staAssociatedAt = millis() | 1; // never 0 (0 = not associated)
          staGotIp = false;
          staLastReason = 0;
          break;
        case ARDUINO_EVENT_WIFI_STA_GOT_IP:
          staGotIp = true;
          break;
        case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
          staAssociatedAt = 0;
          staGotIp = false;
          // ASSOC_LEAVE is the board's own WiFi.disconnect() (WLED stops searching while a phone is
          // on the hotspot, wled.cpp handleConnection()) -- keep the real cause from before it.
          {
            uint8_t reason = info.wifi_sta_disconnected.reason ? info.wifi_sta_disconnected.reason : (uint8_t)WIFI_REASON_UNSPECIFIED;
            if (reason == WIFI_REASON_ASSOC_LEAVE) break;
            staRecent[staRecentCount % 4] = reason;
            staRecentCount = staRecentCount + 1;
            // WLED retries a failed join by tearing the driver down (wled.cpp initConnection()), and starting
            // the hotspot interrupts it too; both end in generic codes. Keep the most telling cause since the
            // last association (staReasonRank()); it resets on the next association or reboot.
            if (staReasonRank(reason) >= staReasonRank(staLastReason)) staLastReason = reason;
          }
          break;
        default:
          break;
      }
    }

    // Groups ESP-IDF disconnect reasons (esp_wifi_types_generic.h) into what the app shows.
    // The raw code goes out too, so the app can refine this without a firmware change.
    static const char* staReasonName(uint8_t reason) {
      switch (reason) {
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT: // WPA2 with a wrong password
        case WIFI_REASON_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_AUTH_FAIL:              // WPA3/SAE with a wrong password
        case WIFI_REASON_MIC_FAILURE:
          return "wrong_password";
        case WIFI_REASON_NO_AP_FOUND:            // wrong name, out of range, or a 5 GHz-only network
          return "network_not_found";
        case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
        case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
          return "unsupported_security";
        case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
        case WIFI_REASON_BEACON_TIMEOUT:
          return "weak_signal";
        default:
          return "connection_failed";
      }
    }

    // How far the join got: a later stage outranks an earlier one. A board whose password was rejected
    // has seen the network, so an occasional scan miss (NO_AP_FOUND between wrong-password codes, seen
    // on the bench) must not turn it into "network_not_found". Generic codes rank lowest, except
    // AUTH_EXPIRE: the network answered (an iPhone hotspot's wrong password, REQ-135 bench 2026-11-05,
    // mixed with NO_AP_FOUND), so it outranks "network_not_found" while still named "connection_failed".
    static uint8_t staReasonRank(uint8_t reason) {
      const char* name = staReasonName(reason);
      if (!strcmp(name, "wrong_password"))       return 5;
      if (!strcmp(name, "unsupported_security")) return 4;
      if (!strcmp(name, "weak_signal"))          return 3;
      if (reason == WIFI_REASON_AUTH_EXPIRE)     return 2;
      if (!strcmp(name, "network_not_found"))    return 1;
      return 0;
    }

#ifdef GLOWLINE_IMPROV_BLE
    // TLS waits while BLE holds ~78 KB of internal heap: with both up the largest free block stuck
    // near 35 KB and free heap fell to 4-15 KB (LESSONS "Build, TLS, connection", BLE heap bench).
    bool bleHoldsTls() { return GlowlineBle::active() || GlowlineBle::released(); }

    void bleRestart(const char* why) {
      GlowlineBle::release(why);
      Serial.println(F("glowline ble: restarting for a clean heap before TLS"));
      doReboot = true;
    }

    void bleStart() {
      bleStartTried = true;
      GlowlineBle::Identity id;
      id.advName = String("Lumen-") + (escapedMac.c_str() + 8);  // the hotspot's name (wled.h WLED_SET_AP_SSID)
      id.deviceId = wsDeviceId;
      id.fwVersion = F(GLOWLINE_FW_VERSION);
      id.passphrase = glowlineApPskGet();
      GlowlineBle::start(id,
                         [this](const char* ssid, const char* pass) { bleWifiReceived(ssid, pass); },
                         [this]() { startIdentify(); },
                         [this]() { bleScanRequested(); });
      mbedtls_platform_zeroize((void*)id.passphrase.c_str(), id.passphrase.length());
    }

    // The same save as WLED's serial Improv (wled00/improv.cpp parseWiFiCommand()): the first saved
    // network, then WLED reconnects with it. The hotspot stays up meanwhile (GLOWLINE_KEEP_SETUP_AP).
    void bleWifiReceived(const char* ssid, const char* pass) {
      memset(multiWiFi[0].clientSSID, 0, sizeof(multiWiFi[0].clientSSID));
      strlcpy(multiWiFi[0].clientSSID, ssid, sizeof(multiWiFi[0].clientSSID));
      memset(multiWiFi[0].clientPass, 0, sizeof(multiWiFi[0].clientPass));
      strlcpy(multiWiFi[0].clientPass, pass, sizeof(multiWiFi[0].clientPass));
      forceReconnect = true;
      serializeConfigToFS();
      staLastReason = 0;  // only causes from this attempt count
      bleAttemptRecentCount = staRecentCount;
      bleAttemptAt = millis();
      bleAttemptPending = true;
    }

    // Improv's security names (https://www.improv-wifi.com/ble/); nullptr = the board can't join it, left
    // out of the list. With a password Arduino's STA joins only WPA2 or better (STA.cpp _minSecurity), so
    // WEP and WPA-only are out; so are enterprise networks (WLED has no EAP settings) and OWE/DPP.
    static const char* scanAuthName(wifi_auth_mode_t auth) {
      switch (auth) {
        case WIFI_AUTH_OPEN:                    return "NO";
        case WIFI_AUTH_WPA2_PSK:                return "WPA2";
        case WIFI_AUTH_WPA_WPA2_PSK:            return "WPA/WPA2";
        case WIFI_AUTH_WPA3_PSK:
        case WIFI_AUTH_WPA3_EXT_PSK:            // "same result as WIFI_AUTH_WPA3_PSK" (esp_wifi_types_generic.h)
        case WIFI_AUTH_WPA3_EXT_PSK_MIXED_MODE: return "WPA3";
        case WIFI_AUTH_WPA2_WPA3_PSK:           return "WPA2/WPA3";
        case WIFI_AUTH_WAPI_PSK:                return "WAPI";
        default:                                return nullptr;
      }
    }

    // Improv 0x04 (REQ-135). One scan at a time; a second ask while one runs gets the same answer.
    void bleScanRequested() {
      if (bleScanPending) return;
      bleScanPending = true;
      bleScanAskedAt = millis();
      bleScanStart();
    }

    void bleScanStart() {
      bleScanTriedAt = millis();
      int16_t rc = WiFi.scanNetworks(true, false, false, BLE_SCAN_MS_PER_CHANNEL);
      Serial.printf("glowline ble: Wi-Fi scan %s\n", rc == WIFI_SCAN_RUNNING ? "started" : "refused, retrying");
    }

    void bleScanTick() {
      if (!bleScanPending) return;
      int16_t n = WiFi.scanComplete();
      if (n == WIFI_SCAN_RUNNING) {
        if (millis() - bleScanAskedAt < BLE_SCAN_TIMEOUT_MS) return;
      } else if (n == WIFI_SCAN_FAILED) {
        if (millis() - bleScanAskedAt < BLE_SCAN_TIMEOUT_MS) {
          if (millis() - bleScanTriedAt >= BLE_SCAN_RETRY_MS) bleScanStart();
          return;
        }
      } else {
        bleScanPending = false;
        bleSendScan(n);
        WiFi.scanDelete();
        return;
      }
      bleScanPending = false;
      GlowlineBle::reportScanFailed();
    }

    void bleSendScan(int16_t found) {
      size_t count = found > (int16_t)BLE_SCAN_MAX ? BLE_SCAN_MAX : (size_t)found;
      // From the heap, only for this: a Bluetooth boot makes no TLS connection, and 3 KB kept for good
      // would be missed by TLS in every other boot.
      std::unique_ptr<GlowlineScan::Net[]> nets(new (std::nothrow) GlowlineScan::Net[count ? count : 1]);
      if (!nets) { GlowlineBle::reportScanFailed(); return; }
      for (size_t i = 0; i < count; i++) {
        strlcpy(nets[i].ssid, WiFi.SSID(i).c_str(), sizeof(nets[i].ssid));
        nets[i].rssi = WiFi.RSSI(i);
        nets[i].auth = scanAuthName(WiFi.encryptionType(i));
      }
      size_t kept = GlowlineScan::clean(nets.get(), count);
      uint8_t out[255];
      size_t packed = 0;
      size_t len = GlowlineScan::pack(nets.get(), kept, out, GlowlineBle::maxResultData(), &packed);
      Serial.printf("glowline ble: Wi-Fi scan found %d, %u to list\n", found, (unsigned)kept);
      GlowlineBle::reportScan(out, len, packed);
    }

    static_assert(GlowlineWrongPw::REASON_AUTH_EXPIRE == WIFI_REASON_AUTH_EXPIRE &&
                  GlowlineWrongPw::REASON_MIC_FAILURE == WIFI_REASON_MIC_FAILURE &&
                  GlowlineWrongPw::REASON_4WAY_HANDSHAKE_TIMEOUT == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT &&
                  GlowlineWrongPw::REASON_AUTH_FAIL == WIFI_REASON_AUTH_FAIL &&
                  GlowlineWrongPw::REASON_HANDSHAKE_TIMEOUT == WIFI_REASON_HANDSHAKE_TIMEOUT,
                  "glowline_wrongpw.h reason codes must match esp_wifi_types_generic.h");

    // REQ-135: in a boot without Bluetooth, a saved network that keeps rejecting the password restarts
    // the board once; the next boot's saved Wi-Fi fails and the hotspot and Bluetooth come up as usual.
    // `reason` is one STA disconnect, from loop(). Never on an OTA image not yet confirmed: a restart then
    // rolls it back (bootloader, PENDING_VERIFY) and the server would refuse that version as bad.
    void wrongPwCheck(uint8_t reason) {
      if (GlowlineBle::active() || doReboot || otaPendingVerify || !WLED_WIFI_CONFIGURED) return;
      if (!wrongPwWatch.failed(GlowlineWrongPw::rejects(reason), millis())) return;
      if (glowlineWrongPwRestart == WRONG_PW_RESTART_MAGIC) return;  // once until the server is reached
      glowlineWrongPwRestart = WRONG_PW_RESTART_MAGIC;
      Serial.println(F("glowline wifi: the saved network keeps rejecting the password, restarting into setup mode"));
      doReboot = true;
    }

    void bleTick() {
      if (!bleStartTried) {
        if (bleBootWindow) {
          if (!apActive) WLED::instance().initAP(true);  // what BOOT 5-10 s does in stock WLED
          bleBootWindowStartedAt = millis();
          bleStart();
        } else if (apActive && !WLED_CONNECTED) {
          bleStart();
        }
      }
      GlowlineBle::loop();
      if (!GlowlineBle::active()) return;

      bleScanTick();
      // Until a phone sends Wi-Fi settings, 0x82 tells why the saved network fails (REQ-135).
      if (WLED_WIFI_CONFIGURED && staLastReason) GlowlineBle::reportSavedNetwork(staReasonName(staLastReason));

      if (bleBootWindow) {
        // The hotspot stays up when the STA connects meanwhile (glowlineBleKeepAp()), as stock BOOT 5-10 s keeps it.
        if (!bleAttemptPending && bleReleaseAt == 0 && millis() - bleBootWindowStartedAt >= BLE_BOOT_WINDOW_MS) {
          bleRestart("BOOT window over");
          return;
        }
      }

      if (bleAttemptPending) {
        // Success arrives through connected(). A rejected password ends the wait at once; a network
        // not seen yet waits for BLE_ATTEMPT_MS (scans miss now and then, see staReasonRank()).
        uint8_t reason = staLastReason;
        bool definite = staRecentCount != bleAttemptRecentCount && staReasonRank(reason) >= 4;  // wrong password or unsupported security
        if (definite || millis() - bleAttemptAt >= BLE_ATTEMPT_MS) {
          bleAttemptPending = false;
          GlowlineBle::reportFailed(staReasonName(reason));
        }
      }

      if (bleReleaseAt && (long)(millis() - bleReleaseAt) >= 0) {
        bleReleaseAt = 0;
        bleRestart("Wi-Fi connected");
      }
    }

    // Improv "identify": the strip pulses white IDENTIFY_PULSES times (handleOverlayDraw()), then
    // goes back to its brightness. Nothing is saved; trackPower() ignores it.
    void startIdentify() {
      if (identifyActive || bootCuePhase != BootCuePhase::CUE_DONE) return;  // the boot cue lights it already
      identifyActive = true;
      identifyStartedAt = millis();
      identifySavedBri = bri;
      identifySavedBriLast = briLast;
      setBriNow(BOOT_CUE_BRI);
    }

    void tickIdentify() {
      if (!identifyActive) return;
      if (millis() - identifyStartedAt < 2UL * IDENTIFY_PULSES * IDENTIFY_PULSE_MS) {
        strip.trigger();  // a static look renders rarely; the overlay needs frames
        return;
      }
      identifyActive = false;
      setBriNow(identifySavedBri);
      briLast = identifySavedBriLast;  // stateUpdated() overwrote it with the pulse brightness
    }

    // No fade: with a zero transition WLED applies bri at once (led.cpp stateUpdated()) but leaves
    // the transition at 0, so the default goes back right after.
    void setBriNow(uint8_t b) {
      bri = b;
      strip.setTransition(0);
      stateUpdated(CALL_MODE_NO_NOTIFY);
      strip.setTransition(transitionDelay);
    }
#endif

  public:
    void setup() {
      // Printed unconditionally, on every boot (including the one right after a rollback) --
      // across multiple flashed versions and a rollback in flight, this is the one thing that
      // says at a glance which build is actually running. Set per release via build_flags
      // (-D GLOWLINE_FW_VERSION=\"1.2.0\"); see the readme for the exact command.
      Serial.println(F("================================================================"));
      Serial.print(F("= glowline firmware version: "));
      Serial.println(glowlineFwVersionMarker + sizeof(GLOWLINE_FW_VERSION_MARKER_PREFIX) - 1);
      Serial.println(F("================================================================"));

#if OTA_VERIFY_TIMEOUT_MS != (15UL * 60UL * 1000UL)
      // Impossible to miss in serial -- the *_BENCH_..._DO_NOT_SHIP env drops the rollback
      // confirmation window from 15 minutes to something bench-test-sized. If this ever prints on
      // a real unit, that unit was flashed with the wrong environment.
      Serial.println(F("################################################################"));
      Serial.println(F("# glowline: BENCH BUILD -- OTA rollback timeout is NOT 15 minutes #"));
      Serial.print(F("# Actual timeout (ms): "));
      Serial.println((unsigned long)OTA_VERIFY_TIMEOUT_MS);
      Serial.println(F("# DO NOT SHIP THIS BUILD TO A REAL UNIT"));
      Serial.println(F("################################################################"));
#endif

#ifdef GLOWLINE_BENCH_FORCE_DEFAULT_HOST
      Serial.println(F("################################################################"));
      Serial.print(F("# glowline: BENCH BUILD -- host FORCED (in memory) to "));
      Serial.println(F(LUMEN_DEVICE_HOST));
      Serial.println(F("# The saved host in cfg.json is ignored but never overwritten."));
      Serial.println(F("# DO NOT SHIP THIS BUILD TO A REAL UNIT"));
      Serial.println(F("################################################################"));
#endif

#ifdef GLOWLINE_OTA_TEST_FORCE_BAD_HOST
      Serial.println(F("################################################################"));
      Serial.print(F("# glowline: OTA TEST BUILD -- wsHost is FORCED to "));
      Serial.println(F(GLOWLINE_OTA_TEST_BAD_HOST_NAME));
      Serial.println(F("# This build can NEVER complete a real WebSocket connection.    #"));
#ifdef GLOWLINE_BENCH_ABORT_AFTER_MS
      Serial.println(F("# It also calls abort() 30 s after boot (bootloader rollback).  #"));
#endif
      Serial.println(F("# The saved host in cfg.json is ignored but never overwritten.  #"));
      Serial.println(F("# DO NOT SHIP THIS BUILD TO A REAL UNIT"));
      Serial.println(F("################################################################"));
#endif

      // "rmt" tag spams a "flush timeout" error on every non-blocking poll of
      // rmt_tx_wait_all_done() -- a cosmetic ESP-IDF logging bug
      // (espressif/esp-idf#17527), not an actual failure. It floods the
      // serial line badly enough to bury real output, so silence it.
      esp_log_level_set("rmt", ESP_LOG_NONE);

      // OTA rollback detection: PENDING_VERIFY only happens right after a fresh OTA flash --
      // never after a USB/factory flash or an already-confirmed reboot. Mark-valid (clearing this)
      // happens only in pollHandshake()'s CONNECTED branch, never here and never on WiFi
      // association alone -- see that comment for why.
      const esp_partition_t* runningPartition = esp_ota_get_running_partition();
      esp_ota_img_states_t otaState = (esp_ota_img_states_t)0xFF; // sentinel: "call never happened"
      esp_err_t otaStateErr = runningPartition ? esp_ota_get_state_partition(runningPartition, &otaState) : ESP_ERR_NOT_FOUND;
      // Unconditional, deliberately -- silently checking `== PENDING_VERIFY` gave no signal at all
      // when this returned something else entirely. Print the raw values every boot, not just
      // when they match what we expect.
      Serial.print(F("glowline ota: esp_ota_get_state_partition() err="));
      Serial.print((int)otaStateErr);
      Serial.print(F(" state="));
      Serial.print((int)otaState);
      Serial.print(F(" ("));
      switch (otaState) {
        case ESP_OTA_IMG_NEW:             Serial.print(F("NEW")); break;
        case ESP_OTA_IMG_PENDING_VERIFY:  Serial.print(F("PENDING_VERIFY")); break;
        case ESP_OTA_IMG_VALID:           Serial.print(F("VALID")); break;
        case ESP_OTA_IMG_INVALID:         Serial.print(F("INVALID")); break;
        case ESP_OTA_IMG_ABORTED:         Serial.print(F("ABORTED")); break;
        case ESP_OTA_IMG_UNDEFINED:       Serial.print(F("UNDEFINED")); break;
        default:                          Serial.print(F("UNKNOWN/sentinel")); break;
      }
      Serial.println(F(")"));

      if (otaStateErr == ESP_OK && otaState == ESP_OTA_IMG_PENDING_VERIFY) {
        otaPendingVerify = true;
        otaBootTime = millis();
        Serial.println(F("glowline ota: running image is PENDING_VERIFY -- awaiting a successful WS connect to confirm"));
      }
      // readFromConfig() ran before setup() and couldn't know this yet (see tokenPlainOnDisk).
      if (!otaPendingVerify) confirmTokenMove();

      WiFi.onEvent([this](arduino_event_id_t event, arduino_event_info_t info) { onStaEvent(event, info); });

      checkInstallMarker();
      {
        Preferences prefs;
        prefs.begin("ota", true); // read-only
        otaKnownBadVersion = prefs.getString("failedVer", "");
        otaRollbackReportPending = prefs.getBool("rbPending", false);
        prefs.end();
      }
      {
        Preferences prefs;
        if (prefs.begin(TOKEN_NVS_NS, true)) { // read-only; fails if the namespace doesn't exist yet
          powerSaved = prefs.getBool(POWER_NVS_KEY, false);
          prefs.end();
        }
      }
#ifdef GLOWLINE_IMPROV_BLE
      {
        // Set by glowlineBleBootRequest() before its restart; read once, then cleared.
        Preferences prefs;
        bool flagged = prefs.begin(AP_PSK_NVS_NS, true) && prefs.getBool(BLE_BOOT_NVS_KEY, false);
        prefs.end();
        if (flagged) {
          bleBootWindow = true;
          bool cleared = prefs.begin(AP_PSK_NVS_NS, false) && prefs.remove(BLE_BOOT_NVS_KEY);
          prefs.end();
          Serial.printf("glowline ble: BOOT restart, Bluetooth setup and the hotspot open for %lu s%s\n",
                        BLE_BOOT_WINDOW_MS / 1000, cleared ? "" : " (flag NVS clear FAILED, the next boot opens them too)");
        }
        if (glowlineWrongPwRestart == WRONG_PW_RESTART_MAGIC)
          Serial.println(F("glowline wifi: restarted after a rejected password; no second such restart until the server is reached"));
      }
#endif

      if (otaRollbackReportPending && otaKnownBadVersion.length() > 0) {
        Serial.print(F("glowline ota: booted after a rollback from version "));
        Serial.print(otaKnownBadVersion);
        Serial.println(F(" -- will report once connected"));
      }

      // Start the boot cue immediately, before WLED's own first render:
      // beginStrip() (which runs just before usermod setup()) sets bri/color
      // to its own on+orange default, but doesn't call strip.show() with
      // those values -- the first actual render happens once loop() starts,
      // by which point this has already taken over. bri is forced to a
      // fixed 50% for the whole cue; offMode is forced false so the render
      // loop actually runs even if "turn on at boot" is configured off.
      bri = BOOT_CUE_BRI;
      offMode = false;
      bootCuePhaseStartedAt = millis();
#ifdef GLOWLINE_SERIAL_PROVISION
      burnInSetup(); // a burn-in power-up replaces the boot cue
#endif
    }

    // Keeps the data line low for GLOWLINE_LED_LATCH_US between two frames (REQ-165). The S3's RMT
    // method (NeoPixelBus CORE3 76afe832, NeoEsp32RmtXMethod.h:267) ends each frame with a fixed 50 us
    // reset, and its Update() starts the next frame as soon as the previous one is out -- which
    // happens whenever strip.trigger() lands mid-frame (FX_fcn.cpp:1314). Current WS2812B parts need
    // ~280 us to latch: below that, LEDs 1..len don't latch and pass the next frame's first pixels on
    // to the LEDs past the set length, so a strip set shorter than its LED count lights its tail with
    // the look. Runs from the show callback (wled.cpp:671), i.e. inside every WS2812FX::show(), before
    // any pixel reaches the bus; waiting longer is harmless, so the gap is a lower bound.
    static void waitForLatchGap() {
      waitForStripIdle();
      delayMicroseconds(GLOWLINE_LED_LATCH_US);
    }

    // Waits (up to 150 ms, like wled.cpp:204) until no frame is on the LED line. Call it before any
    // flash access made while the strip runs (REQ-165): the S3's RMT refill interrupt isn't flash-safe
    // (CONFIG_RMT_ISR_IRAM_SAFE unset in the pioarduino esp32s3 sdkconfig), so a flash read or write
    // mid-frame stalls it, and with tx wrap on (esp-idf v5.5 rmt_tx.c:333) the channel resends stale
    // memory: the frame runs on past the set length and lights the LEDs there with the look. WLED's
    // own preset save waits the same way (presets.cpp:33). From loop(), no new frame can start before
    // the caller returns.
    static void waitForStripIdle() {
      unsigned long t0 = millis();
      while (strip.isUpdating() && millis() - t0 < 150) delay(1);
    }

#ifdef GLOWLINE_BLANK_CUT_LEDS
    // True if a LED is still covered by the outputs WLED is about to build (busConfigs, filled by
    // cfg.cpp's deserializeConfig() before it sets doInitBusses).
    static bool keptAfterBusInit(uint16_t pix) {
      for (const BusConfig& bc : busConfigs)
        if (pix >= bc.start && pix < bc.start + bc.count) return true;
      return false;
    }

    // REQ-165: LEDs hold their last colour while powered, and the app's shorter length is applied live
    // (POST /json/cfg, no reboot: wled.cpp re-inits the outputs), so the LEDs it cuts off would keep
    // whatever they last showed until a power cut. Right before the rebuild, the old (longer) output
    // still reaches them: send it one frame with just those LEDs off. Its other LEDs resend the
    // editing buffer, which after a show holds the frame before (NeoPixelBus swaps its two buffers),
    // already brightness-limited. The line is then held low for the latch gap: the old output's
    // destructor releases the pin (NeoEsp32RmtXMethod.h ~NeoEsp32RmtMethodBase()) right after.
    void blankCutLeds() {
      for (size_t b = 0; b < BusManager::getNumBusses(); b++) {
        Bus* bus = BusManager::getBus(b);
        if (!bus || !bus->isDigital()) continue;
        uint16_t cut = 0;
        for (uint16_t i = 0; i < bus->getLength(); i++) {
          if (keptAfterBusInit(bus->getStart() + i)) continue;
          bus->setPixelColor(i, 0);
          cut++;
        }
        if (!cut) continue;
        waitForLatchGap();
        bus->show();
        waitForLatchGap();
        Serial.printf("glowline leds: %u LEDs past the new length switched off\n", (unsigned)cut);
      }
    }
#endif

    // Called every frame, after effects are processed but before strip.show()
    // -- lets the boot cue paint raw pixels with exact timing, independent of
    // WLED's effect engine and whatever segment/effect state underlies it.
    void handleOverlayDraw() {
      waitForLatchGap();
#ifdef GLOWLINE_BENCH_ISR_GAP
      GlowlineIsrGap::stampShow(); // the frame goes on the line right after this returns
#endif
#ifdef GLOWLINE_SERIAL_PROVISION
      if (burnInRun || burnInShowFailed) {
        uint16_t n = strip.getLengthTotal();
        bool passed = burnIn.state == GlowlineBurnIn::State::PASSED;
        uint32_t ms = millis() - burnInStartedAt;
        for (uint16_t i = 0; i < n; i++) {
          uint32_t c = burnInShowFailed ? 0xFF0000 : GlowlineBurnIn::colourAt(ms, passed, i);
          strip.setPixelColor(i, RGBW32((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF, 0));
        }
        return;
      }
#endif
#ifdef GLOWLINE_IMPROV_BLE
      if (identifyActive) {
        uint16_t n = strip.getLengthTotal();
        if (n > GLOWLINE_CUE_MAX_LEDS) n = GLOWLINE_CUE_MAX_LEDS;
        bool lit = ((millis() - identifyStartedAt) / IDENTIFY_PULSE_MS) % 2 == 0;
        for (uint16_t i = 0; i < n; i++) strip.setPixelColor(i, lit ? RGBW32(255, 255, 255, 0) : (uint32_t)0);
        return;
      }
#endif
      if (bootCuePhase == BootCuePhase::CUE_DONE) {
        drawCue();
        return;
      }
      uint16_t total = strip.getLengthTotal();
      if (total > GLOWLINE_CUE_MAX_LEDS) total = GLOWLINE_CUE_MAX_LEDS; // see GLOWLINE_CUE_MAX_LEDS's comment
      unsigned long now = millis();
      uint32_t inPhase = now - bootCuePhaseStartedAt;
      uint32_t sinceFill = bootCuePhase == BootCuePhase::CUE_SETTLE ? 0 : now - bootCueFillStartedAt;
      for (uint16_t i = 0; i < total; i++) {
        uint32_t c = GlowlineCue::colourAt(bootCuePhase, inPhase, sinceFill, i, total);
        strip.setPixelColor(i, RGBW32((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF, 0));
      }
    }

    void loop() {
      // Wi-Fi disconnect reasons are recorded on the event task (onStaEvent()); print them from here.
      if ((uint8_t)(staRecentCount - staLoggedCount) > 4) staLoggedCount = staRecentCount - 4; // older ones were overwritten
#ifdef GLOWLINE_IMPROV_BLE
      if (staAssociatedAt) wrongPwWatch.associated();
#endif
      while (staLoggedCount != staRecentCount) {
        uint8_t reason = staRecent[staLoggedCount % 4];
        staLoggedCount++;
        Serial.printf("glowline wifi: disconnected, reason %u (%s)\n", reason, staReasonName(reason));
#ifdef GLOWLINE_IMPROV_BLE
        wrongPwCheck(reason);
#endif
      }
      advanceBootCue();
#ifdef GLOWLINE_BENCH_ISR_GAP
      GlowlineIsrGap::begin(); // once, 20 s after boot
      GlowlineIsrGap::loopMeasure();
#endif
#ifdef GLOWLINE_IMPROV_BLE
      tickIdentify();
      bleTick();
#endif
      tickCue();
      trackPower();
#ifdef GLOWLINE_SERIAL_PROVISION
      serialProvisionTick();
      burnInTick();
#endif

#ifdef GLOWLINE_BENCH_ABORT_AFTER_MS
      if (millis() > GLOWLINE_BENCH_ABORT_AFTER_MS) {
        Serial.println(F("glowline: BENCH BUILD -- abort() now; the bootloader must roll this image back"));
        Serial.flush();
        abort();
      }
#endif
      // Rollback timeout: unaffected by anything else in loop() being blocked (the OTA
      // check/download sequence runs on the OLD, already-confirmed image, before any reboot --
      // otaPendingVerify is only ever true on a *different* boot, the one right after flashing the
      // new image, when nothing here blocks loop() at all). Checked unconditionally, independent
      // of WiFi/wss state, so a build that can't even associate to WiFi still rolls back instead
      // of bricking silently forever.
      if (otaPendingVerify && millis() - otaBootTime > OTA_VERIFY_TIMEOUT_MS) {
        Serial.println(F("glowline ota: not confirmed within timeout -- persisting failure and rolling back"));
        Preferences prefs;
        prefs.begin("ota", false);
        prefs.putString("failedVer", String(F(GLOWLINE_FW_VERSION)));
        prefs.putBool("rbPending", true);
        prefs.end();
        esp_ota_mark_app_invalid_rollback_and_reboot(); // does not return on success
      }

      if (millis() - lastTime_ >= INTERVAL_MS) {
        lastTime_ = millis();
        Serial.print(F("glowline usermod alive, free heap: "));
        Serial.print(ESP.getFreeHeap());
        Serial.print(F(", ws: "));
        Serial.print(stateName(wsState));
        // Printed unconditionally every 5s (not just on state transitions) so
        // a stalled retry loop is visible in serial even if no transition
        // ever fires -- silence alone becomes evidence of a stall instead of
        // being ambiguous with "nothing to report yet".
        if (wsState == WsState::DISCONNECTED && reconnectDue) {
          Serial.print(F(", next retry in "));
          Serial.print((long)(nextAttemptAt - millis()));
          Serial.print(F(" ms"));
        } else if (wsState == WsState::CONNECTED) {
          Serial.print(F(", last inbound "));
          Serial.print((millis() - lastInboundAt) / 1000);
          Serial.print(F("s ago"));
        }
        Serial.println();
      }

      if (successSignalPlaying && millis() - successSignalStartedAt >= SUCCESS_SIGNAL_GREEN_MS) {
        finishSuccessSignal();
      }

      // Not configured yet. Credentials are checked too: with a build-default host, an unprovisioned
      // board would otherwise dial the backend with an empty device/token, get a 400, and retry
      // forever. Clearing the token is also how a board is taken offline on purpose.
      if (wsHost.length() == 0 || wsPort == 0 || wsDeviceId.length() == 0 || wsToken.length() == 0) return;

      if (!WLED_CONNECTED) {
        if (wsState == WsState::CONNECTED || wsState == WsState::CONNECTING) onDisconnected(F("WiFi lost"), "wifi_lost");
        return;
      }
#ifdef GLOWLINE_IMPROV_BLE
      if (bleHoldsTls()) return;  // bleTick() releases BLE first
#endif

      if (wsState == WsState::DISCONNECTED) {
        // Not while a cue plays (about 11 s, 15 at most: overdue()): the TLS handshake blocks the loop and would freeze it mid-swell.
        if (reconnectDue && !apiCue.active() && (long)(millis() - nextAttemptAt) >= 0) {
          reconnectDue = false;
          Serial.print(F("glowline ws: retry attempt firing (waited "));
          Serial.print(lastBackoffMs);
          Serial.println(F(" ms)"));
          beginConnect();
        }
        return;
      }

      if (!client.connected()) {
        onDisconnected(F("tcp closed"), "closed");
        return;
      }

      if (wsState == WsState::CONNECTING) {
        pollHandshake();
      } else if (wsState == WsState::CONNECTED) {
        pollFrames();
        if (wsState == WsState::CONNECTED) checkLiveness(); // pollFrames() may have disconnected us (e.g. a close frame)
        if (wsState == WsState::CONNECTED) checkStateReport();
      }
    }

    // WLED: the STA just got an IP (wled.cpp handleConnection(), before it closes the hotspot).
    void connected() {
#ifdef GLOWLINE_IMPROV_BLE
      if (!bleStartTried && !bleBootWindow) {
        // Wi-Fi works before any hotspot: no BLE this boot (a later Wi-Fi loss opens the hotspot only).
        bleStartTried = true;
        GlowlineBle::freeMemory();
        return;
      }
      if (GlowlineBle::released()) {
        // Released earlier without a restart (too many wrong keys), then set up over the hotspot.
        if (!doReboot) {
          Serial.println(F("glowline ble: Wi-Fi connected after a BLE session, restarting for a clean heap"));
          doReboot = true;
        }
        return;
      }
      if (!GlowlineBle::active()) return;
      if (bleAttemptPending) {
        bleAttemptPending = false;
        String url = String("http://") + cmDNS + ".local/";
        GlowlineBle::reportConnected(url.c_str());
        bleReleaseAt = (millis() + BLE_RESULT_GRACE_MS) | 1;  // never 0 (0 = none scheduled); then bleRestart()
      } else if (!bleBootWindow) {
        bleRestart("Wi-Fi connected");  // the saved network came back by itself
      }
#endif
    }

    void appendConfigData() {
      // section heading is the cfg.json key ("glowline", kept so saved config isn't orphaned) -- show the product name instead
      oappend(F("d.querySelectorAll('#um h3').forEach(h=>{if(h.textContent==='glowline')h.textContent='Lumen';});"));
      oappend(F("addInfo('glowline:host',1,'WebSocket server hostname (wss://, certificate verified)');"));
      oappend(F("addInfo('glowline:port',1,'WebSocket server port (443 for a deployed Worker)');"));
      oappend(F("addInfo('glowline:deviceId',1,'Device ID sent as a query param on /ws');"));
      oappend(F("addInfo('glowline:token',1,'Auth token, stored on the board and never shown. Type a new one to replace it; clear the field to remove it.');"));
    }

#ifdef GLOWLINE_SERIAL_PROVISION
    // Serial provisioning (lumen-shared contracts/firmware.md "Serial provisioning", REQ-129). A
    // browser flasher sends the device ID, token and hotspot passphrase it got from the factory API
    // over the UART port, and the board writes them itself. Accepted only on a blank board (no
    // device ID, no token or passphrase in NVS, no saved Wi-Fi), which is exactly the state after a
    // full erase and flash, so a USB cable can't quietly re-point a board that is set up.
    // The same port takes the factory burn-in commands (burnin_*, below; replies {"lumen":{"burnin":{...}}}).
    // Every provisioning reply is one line {"lumen":{"prov":{...}}}. The token and the passphrase are never
    // echoed or logged: a reply carries only the device ID and the passphrase's fingerprint.
    void serialCommand(JsonObject cmd) {
      const char* name = cmd["cmd"] | "";
      if (strcmp(name, "prov_check") == 0) {
        const char* err = provisionRefusal();
        if (err) replyProvError("prov_check", err);
        else Serial.println(F("{\"lumen\":{\"prov\":{\"cmd\":\"prov_check\",\"ok\":true}}}"));
      } else if (strcmp(name, "provision") == 0) {
        provision(cmd);
      } else if (strcmp(name, "burnin_start") == 0) {
        burnInStart(cmd);
      } else if (strcmp(name, "burnin_status") == 0) {
        replyBurnIn("burnin_status");
      } else if (strcmp(name, "burnin_clear") == 0) {
        burnInClear();
      } else {
        Serial.println(F("{\"lumen\":{\"prov\":{\"ok\":false,\"err\":\"unknown_cmd\"}}}"));
      }
    }

  private:
    // nullptr = the board may be provisioned; else the reply's err code.
    const char* provisionRefusal() {
      const char* err = blankRefusal();
      if (err) return err;
      if (GlowlineBurnIn::blocksProvision(burnIn.state)) return "burnin"; // armed or running: clear it first
      return nullptr;
    }

    // nullptr = the board is blank (nothing set up), as a full erase and flash leaves it.
    const char* blankRefusal() {
      if (provState != ProvState::IDLE) return "busy";
      if (wsDeviceId.length() > 0) return "has_device";
      if (wsToken.length() > 0 || nvsHasKey(TOKEN_NVS_NS, "token")) return "has_token";
      if (nvsHasKey(AP_PSK_NVS_NS, AP_PSK_NVS_KEY)) return "has_ap";
      if (WLED_WIFI_CONFIGURED) return "has_wifi";
      return nullptr;
    }

    static bool nvsHasKey(const char* ns, const char* key) {
      Preferences prefs;
      if (!prefs.begin(ns, true)) return false; // a read-only begin() fails when the namespace was never written
      bool has = prefs.isKey(key);
      prefs.end();
      return has;
    }

    // The device ID as the factory API makes it: a UUID, lowercase.
    static bool isLowerUuid(const char* s) {
      if (strlen(s) != 36) return false;
      for (int i = 0; i < 36; i++) {
        char c = s[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
          if (c != '-') return false;
        } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
          return false;
        }
      }
      return true;
    }

    // The token as the factory API makes it: 64 hex characters.
    static bool isHex64(const char* s) {
      if (strlen(s) != 64) return false;
      for (int i = 0; i < 64; i++) if (!isxdigit((unsigned char)s[i])) return false;
      return true;
    }

    static void replyProvError(const char* cmd, const char* err) {
      Serial.printf("{\"lumen\":{\"prov\":{\"cmd\":\"%s\",\"ok\":false,\"err\":\"%s\"}}}\n", cmd, err);
    }

    void provision(JsonObject cmd) {
      const char* err = provisionRefusal();
      if (err) return replyProvError("provision", err);
      const char* device = cmd["device"] | "";
      const char* token = cmd["token"] | "";
      JsonVariant apVar = cmd["ap"];
      if (!isLowerUuid(device)) return replyProvError("provision", "bad_device");
      if (!isHex64(token)) return replyProvError("provision", "bad_token");
      const char* ap = nullptr; // left out: the hotspot stays open, as on the station
      if (!apVar.isNull()) {
        ap = apVar.as<const char*>();
        if (!ap || !glowlineApPskValid(ap)) return replyProvError("provision", "bad_ap");
      }

      // NVS first, read back; on any failure both keys are removed, so the board keeps nothing.
      Preferences prefs;
      bool ok = prefs.begin(TOKEN_NVS_NS, false)
             && prefs.putString("token", token) == strlen(token)
             && prefs.getString("token", "") == token;
      if (ok && ap) {
        ok = prefs.putString(AP_PSK_NVS_KEY, ap) == strlen(ap) && prefs.getString(AP_PSK_NVS_KEY, "") == ap;
      }
      if (!ok) {
        prefs.remove("token");
        prefs.remove(AP_PSK_NVS_KEY);
      }
      prefs.end();
      if (!ok) return replyProvError("provision", "nvs_failed");

      provFp[0] = '\0';
      if (ap) {
        uint8_t hash[32];
        mbedtls_sha256((const unsigned char*)ap, strlen(ap), hash, 0 /* SHA-256 */);
        for (int i = 0; i < 4; i++) snprintf(provFp + 2 * i, 3, "%02x", hash[i]);
      }
      // The device ID goes to cfg.json through addToConfig() (token as TOKEN_MASK: it is in NVS).
      // WLED's loop writes it; serialProvisionTick() then checks the file, answers and reboots.
      wsDeviceId = device;
      wsToken = token;
      tokenInNvs = true;
      tokenPlainOnDisk = false;
      configNeedsWrite = true;
      provState = ProvState::SAVING;
      provSavingSince = millis();
      Serial.println(F("glowline prov: token and passphrase saved to NVS, writing cfg.json"));
    }

    // From loop(): finishes a provision once cfg.json is written.
    void serialProvisionTick() {
      if (provState != ProvState::SAVING) return;
      if (configNeedsWrite) {
        if (millis() - provSavingSince > PROV_SAVE_TIMEOUT_MS) undoProvision();
        return;
      }
      File f = WLED_FS.open("/cfg.json", "r");
      bool saved = f && f.find(wsDeviceId.c_str());
      if (f) f.close();
      if (!saved) return undoProvision();
      Serial.printf("{\"lumen\":{\"prov\":{\"cmd\":\"provision\",\"ok\":true,\"device\":\"%s\",\"fp\":", wsDeviceId.c_str());
      if (provFp[0]) Serial.printf("\"%s\"}}}\n", provFp);
      else Serial.println(F("null}}}"));
      // A provisioned board carries no burn-in record: the flasher has posted it to the factory API.
      if (burnIn.state != GlowlineBurnIn::State::NONE && !eraseBurnIn()) Serial.println(F("glowline burnin: record NVS erase FAILED"));
      Serial.println(F("glowline prov: provisioned, rebooting"));
      Serial.flush();
      provState = ProvState::REBOOTING;
      doReboot = true; // WLED's loop restarts the board (wled.cpp)
    }

    // cfg.json wasn't written in time, or doesn't hold the device ID: back to blank.
    void undoProvision() {
      Preferences prefs;
      if (prefs.begin(TOKEN_NVS_NS, false)) {
        prefs.remove("token");
        prefs.remove(AP_PSK_NVS_KEY);
        prefs.end();
      }
      wsDeviceId = "";
      wsToken = "";
      tokenInNvs = false;
      provFp[0] = '\0';
      configNeedsWrite = true; // write cfg.json again, without the device ID
      provState = ProvState::IDLE;
      replyProvError("provision", "cfg_failed");
      Serial.println(F("glowline prov: cfg.json not written, provisioning undone"));
    }

    // ---- Factory burn-in (glowline_burnin.h, REQ-092; contracts/firmware.md "Factory burn-in") ----

    static GlowlineBurnIn::Reset burnInResetFrom(esp_reset_reason_t r) {
      using GlowlineBurnIn::Reset;
      switch (r) {
        case ESP_RST_POWERON:    return Reset::POWER_CUT;
        case ESP_RST_BROWNOUT:   return Reset::BROWNOUT;
        case ESP_RST_PWR_GLITCH: return Reset::POWER_GLITCH;
        case ESP_RST_PANIC:
        case ESP_RST_CPU_LOCKUP: return Reset::CRASH;
        case ESP_RST_INT_WDT:
        case ESP_RST_TASK_WDT:
        case ESP_RST_WDT:        return Reset::WATCHDOG;
        case ESP_RST_SW:         return Reset::RESTART;
        default:                 return Reset::OTHER;
      }
    }

    GlowlineBurnIn::Record loadBurnIn() {
      GlowlineBurnIn::Record r;
      Preferences prefs;
      if (!prefs.begin(BURNIN_NVS_NS, true)) return r; // a read-only begin() fails when never written
      r.state = GlowlineBurnIn::stateFromByte(prefs.getUChar("st", 0));
      r.minutes = prefs.getUShort("min", 0);
      r.elapsed = prefs.getUShort("el", 0);
      r.reset = GlowlineBurnIn::resetFromByte(prefs.getUChar("rs", 0));
      prefs.end();
      return r;
    }

    bool saveBurnIn(const GlowlineBurnIn::Record& r) {
      Preferences prefs;
      bool ok = prefs.begin(BURNIN_NVS_NS, false)
             && prefs.putUChar("st", (uint8_t)r.state) == 1
             && prefs.putUShort("min", r.minutes) == 2
             && prefs.putUShort("el", r.elapsed) == 2
             && prefs.putUChar("rs", (uint8_t)r.reset) == 1;
      prefs.end();
      return ok;
    }

    bool eraseBurnIn() {
      Preferences prefs;
      bool ok = prefs.begin(BURNIN_NVS_NS, false) && prefs.clear();
      prefs.end();
      return ok;
    }

    static void replyBurnInError(const char* cmd, const char* err) {
      Serial.printf("{\"lumen\":{\"burnin\":{\"cmd\":\"%s\",\"ok\":false,\"err\":\"%s\"}}}\n", cmd, err);
    }

    // The record plus what the strip runs with now: LED count, the whole-strip limit (0 = off) and
    // the first output's mA per LED (0 = the limiter can't estimate, so it is off too).
    void replyBurnIn(const char* cmd) {
      const char* why = GlowlineBurnIn::resetName(burnIn.reset);
      const Bus* bus = BusManager::getBus(0);
      Serial.printf("{\"lumen\":{\"burnin\":{\"cmd\":\"%s\",\"ok\":true,\"state\":\"%s\",\"min\":%u,\"elapsed\":%u,\"reset\":",
                    cmd, GlowlineBurnIn::stateName(burnIn.state), (unsigned)burnIn.minutes, (unsigned)burnIn.elapsed);
      if (why) Serial.printf("\"%s\"", why);
      else Serial.print(F("null"));
      Serial.printf(",\"leds\":%u,\"maxpwr\":%u,\"ledma\":%u}}}\n", (unsigned)strip.getLengthTotal(),
                    (unsigned)BusManager::ablMilliampsMax(), bus ? (unsigned)bus->getLEDCurrent() : 0u);
    }

    // Arms the burn-in for the next power-up. Only on a blank board, like provisioning; arming an
    // armed board again replaces its minutes. "min" defaults to 30 when left out.
    void burnInStart(JsonObject cmd) {
      JsonVariant mv = cmd["min"];
      long minutes = mv.isNull() ? 30 : (mv.is<long>() ? mv.as<long>() : -1);
      const char* err = blankRefusal();
      if (!err) err = GlowlineBurnIn::armRefusal(true, burnIn.state, minutes);
      if (err) return replyBurnInError("burnin_start", err);
      GlowlineBurnIn::Record r;
      r.state = GlowlineBurnIn::State::ARMED;
      r.minutes = (uint16_t)minutes;
      if (!saveBurnIn(r)) return replyBurnInError("burnin_start", "nvs_failed");
      burnIn = r;
      stopBurnInShow();
      replyBurnIn("burnin_start");
      Serial.printf("glowline burnin: armed for %ld min, runs at the next power-up (barrel jack, USB unplugged)\n", minutes);
    }

    // Forgets the record (the flasher has posted it). During a run it also stops the load.
    void burnInClear() {
      if (!eraseBurnIn()) return replyBurnInError("burnin_clear", "nvs_failed");
      burnIn = GlowlineBurnIn::Record();
      stopBurnInShow();
      replyBurnIn("burnin_clear");
      Serial.println(F("glowline burnin: cleared"));
    }

    // Ends this boot's burn-in drawing, if any (a run that passed, or the failure in red).
    void stopBurnInShow() {
      if (!burnInRun && !burnInShowFailed) return;
      burnInRun = burnInShowFailed = false;
      burnInStopPending = true; // called with the JSON buffer locked; loop() switches the strip off
    }

    // From setup(): what this power-up does with the stored record (GlowlineBurnIn::onBoot()).
    void burnInSetup() {
      using namespace GlowlineBurnIn;
      Record stored = loadBurnIn();
      if (stored.state == State::NONE) return;
      esp_reset_reason_t raw = esp_reset_reason();
      Boot b = onBoot(stored, burnInResetFrom(raw));
      if (b.changed && !saveBurnIn(b.rec)) {
        // Not run: a restart during it would go unrecorded. The record stays as it was.
        Serial.println(F("glowline burnin: NVS write FAILED, not run"));
        burnIn = stored;
        return;
      }
      burnIn = b.rec;
      const char* why = GlowlineBurnIn::resetName(burnInResetFrom(raw));
      Serial.printf("glowline burnin: %s, %u of %u min (reset reason %d %s)\n", GlowlineBurnIn::stateName(burnIn.state),
                    (unsigned)burnIn.elapsed, (unsigned)burnIn.minutes, (int)raw, why ? why : "");
      if (!b.run && !b.failed) return;
      burnInRun = b.run;
      burnInShowFailed = b.failed;
      bootCuePhase = BootCuePhase::CUE_DONE; // the burn-in draws the strip (handleOverlayDraw()), not the boot cue
      bri = b.run ? 255 : BURNIN_FAILED_BRI; // the brightness limiter scales this down
      offMode = false;
      burnInStartedAt = burnInMinuteAt = millis();
    }

    // From loop(): counts whole minutes of a run and saves each one.
    void burnInTick() {
      if (burnInStopPending) {
        burnInStopPending = false;
        static const char kOff[] = "{\"on\":false,\"tt\":0}"; // no fade: see finishBootCue()
        applyJsonState((const uint8_t*)kOff, strlen(kOff));
      }
      if (!burnInRun || burnIn.state != GlowlineBurnIn::State::RUNNING) return;
      if (millis() - burnInMinuteAt < BURNIN_MINUTE_MS) return;
      burnInMinuteAt += BURNIN_MINUTE_MS;
      burnIn = GlowlineBurnIn::onMinute(burnIn);
      bool saved = saveBurnIn(burnIn);
      Serial.printf("glowline burnin: %u of %u min%s%s\n", (unsigned)burnIn.elapsed, (unsigned)burnIn.minutes,
                    burnIn.state == GlowlineBurnIn::State::PASSED ? ", passed" : "", saved ? "" : " (NVS write FAILED)");
    }

  public:
#endif

    // GET /json/info -> "lumen": who this board is and why it isn't online, for the app's setup flow
    // (lumen-shared contracts/firmware.md, "SoftAP provisioning"). Never the token.
    void addToJsonInfo(JsonObject& root) {
      JsonObject lumen = root.createNestedObject(F("lumen"));
      lumen[F("fw")] = F(GLOWLINE_FW_VERSION);
      lumen[F("device")] = wsDeviceId;
      lumen[F("reset")] = resetReasonName(); // why this boot started (REQ-140; also &rst= on /ws)
      // Lowest free internal heap since boot, bytes (heap_caps_get_minimum_free_size): the bench's heap
      // check after a BLE setup or a TLS connect without a serial cable (REQ-165 1.19.5 bench, contract S-b).
      lumen[F("heap_min")] = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
#ifdef GLOWLINE_BENCH_ISR_GAP
      GlowlineIsrGap::report(lumen); // lumen.probe: the LED refill interrupt's hold-offs (REQ-165)
#endif
#ifdef GLOWLINE_RMT_DMA
      // lumen.rmt: the LED output's RMT channel as the driver granted it (REQ-165, 1.19.5):
      // {"dma":true,"symbols":2000} is the intended configuration; "err" only when creation failed.
      JsonObject rmt = lumen.createNestedObject(F("rmt"));
      rmt[F("dma")] = glowlineRmtDma;
      rmt[F("symbols")] = glowlineRmtSymbols;
      if (glowlineRmtErr != ESP_OK) rmt[F("err")] = esp_err_to_name(glowlineRmtErr);
#endif
      JsonArray caps = lumen.createNestedArray(F("caps"));
#ifdef GLOWLINE_SERIAL_PROVISION
      caps.add(F("serial_prov")); // REQ-129: the flasher checks this before provisioning
      caps.add(F("burnin"));      // REQ-092: burnin_start/_status/_clear over serial
#endif
#ifdef GLOWLINE_IMPROV_BLE
      caps.add(F("improv_ble"));                 // REQ-131
      lumen[F("ble")] = GlowlineBle::stateName(); // off, on, released
#endif

      JsonObject wifi = lumen.createNestedObject(F("wifi"));
      uint8_t reason = staLastReason;
      unsigned long associatedAt = staAssociatedAt;
      if (!WLED_WIFI_CONFIGURED) {
        wifi[F("state")] = F("not_configured");
      } else {
        wifi[F("ssid")] = multiWiFi[0].clientSSID;
        if (WLEDNetwork.isConnected()) {
          wifi[F("state")] = F("connected");
        } else if (associatedAt != 0 && !staGotIp && millis() - associatedAt > 10000) {
          wifi[F("state")] = F("failed"); // joined, but the router gave it no address
          wifi[F("reason")] = F("no_ip");
        } else if (reason != 0) {
          wifi[F("state")] = F("failed"); // the board keeps retrying; this is the last attempt's cause
          wifi[F("reason")] = staReasonName(reason);
          wifi[F("code")] = reason;
          JsonArray recent = wifi.createNestedArray(F("recent")); // raw codes, oldest first
          uint8_t count = staRecentCount;
          for (uint8_t i = count > 4 ? count - 4 : 0; i != count; i++) recent.add(staRecent[i % 4]);
        } else {
          wifi[F("state")] = F("connecting");
        }
      }

#ifdef GLOWLINE_AP_PASS_FROM_NVS
      // Hotspot security; never the passphrase, only a short fingerprint the station compares.
      JsonObject ap = lumen.createNestedObject(F("ap"));
      if (*glowlineApPskGet()) {
        ap[F("security")] = F("wpa2");
        ap[F("fp")] = glowlineApPskFp;
      } else {
        ap[F("security")] = F("open");
      }
#endif

      JsonObject server = lumen.createNestedObject(F("server"));
      if (wsHost.length() == 0 || wsPort == 0 || wsDeviceId.length() == 0 || wsToken.length() == 0) {
        server[F("state")] = F("not_configured");
      } else if (wsState == WsState::CONNECTED) {
        server[F("state")] = F("connected");
      } else {
        server[F("state")] = wsState == WsState::CONNECTING ? F("connecting") : F("disconnected");
        if (wsLastError) server[F("error")] = wsLastError;
        if (wsLastHttpStatus) server[F("http")] = wsLastHttpStatus;
      }
    }

    void addToConfig(JsonObject& root) {
      JsonObject top = root.createNestedObject(F("glowline"));
#ifdef GLOWLINE_BENCH_HOST_OVERRIDE
      top[F("host")] = benchSavedHost; // never the forced host
      top[F("port")] = benchSavedPort;
#else
#ifdef LUMEN_LEGACY_HOST
      if (hostMigrationPending) { // not yet proven -- keep the legacy host on disk (see LUMEN_LEGACY_HOST)
        top[F("host")] = String(F(LUMEN_LEGACY_HOST));
        top[F("port")] = legacyPort;
      } else
#endif
      {
        top[F("host")] = wsHost;
        top[F("port")] = wsPort;
      }
#endif
      top[F("deviceId")] = wsDeviceId;
      // Never the real token once it is safely in NVS (see tokenPlainOnDisk)
      if (tokenPlainOnDisk) top[F("token")] = wsToken;
      else top[F("token")] = wsToken.length() > 0 ? TOKEN_MASK : "";
    }

    bool readFromConfig(JsonObject& root) {
      JsonObject top = root[F("glowline")];
      // WLED hands the whole "um" object to every usermod (cfg.cpp:770-773), so a POST /json/cfg
      // meant for another usermod arrives here without "glowline". That is not a request to clear
      // anything: keep every setting, the NVS token and the connection as they are.
      if (top.isNull() && hasLoadedConfigOnce) return false;
      // A key that is left out keeps its current value (2-arg getJsonValue, fcn_declare.h:53); only
      // an explicit value, e.g. token "", changes a setting. At boot the members still hold "" / 0.
      bool configComplete = !top.isNull();
#ifdef GLOWLINE_COMPILED_HOSTS_ONLY
      // A left-out or refused value keeps what cfg.json holds now (see glowlineHostAllowed()). With a
      // bench host override that is benchSavedHost, never the forced host in wsHost.
#ifdef GLOWLINE_BENCH_HOST_OVERRIDE
      String cfgHost = benchSavedHost;
      uint16_t cfgPort = benchSavedPort;
#else
      String cfgHost = wsHost;
      uint16_t cfgPort = wsPort;
#endif
      String keptHost = cfgHost;
      uint16_t keptPort = cfgPort;
      configComplete &= getJsonValue(top[F("host")], cfgHost);
      configComplete &= getJsonValue(top[F("port")], cfgPort);
      if (!glowlineHostAllowed(cfgHost.c_str())) {
        Serial.print(F("glowline: refused host \""));
        Serial.print(cfgHost);
        Serial.println(F("\" -- this build only connects to " LUMEN_DEVICE_HOST));
        cfgHost = keptHost;
      }
      if (!glowlinePortAllowed(cfgPort)) {
        Serial.print(F("glowline: refused port "));
        Serial.print(cfgPort);
        Serial.print(F(" -- this build only connects on port "));
        Serial.println(LUMEN_DEVICE_PORT);
        cfgPort = keptPort;
      }
      wsHost = cfgHost;
      wsPort = cfgPort;
#else
      configComplete &= getJsonValue(top[F("host")], wsHost);
      configComplete &= getJsonValue(top[F("port")], wsPort);
#endif
      configComplete &= getJsonValue(top[F("deviceId")], wsDeviceId);
      String cfgToken;
      bool hasToken = getJsonValue(top[F("token")], cfgToken);
      configComplete &= hasToken;
      if (!hasToken && hasLoadedConfigOnce) {
        // Left out of a live save: wsToken, NVS and tokenPlainOnDisk stay as they are.
      } else if (!hasToken || isAsterisksOnly(cfgToken.c_str(), 65)) {
        // Left out at boot (cfg.json without the key), or unchanged: the token is in NVS.
        // (The mask came back from Settings or a config restore.)
        wsToken = loadTokenFromNvs();
        tokenInNvs = true;
        tokenPlainOnDisk = false;
        if (wsToken.length() == 0) Serial.println(F("glowline: cfg.json says a token is stored, but the board has none -- enter it in Settings"));
      } else {
        // A new or cleared token, or one saved in plaintext by older firmware: move it to NVS.
        wsToken = cfgToken;
        tokenInNvs = saveTokenToNvs(wsToken);
        if (!tokenInNvs) Serial.println(F("glowline: could not store the token on the board, keeping it in cfg.json"));
        // At boot, setup() decides once the OTA state is known; later saves know it already.
        tokenPlainOnDisk = wsToken.length() > 0 && (!hasLoadedConfigOnce || otaPendingVerify || !tokenInNvs);
      }
#ifdef GLOWLINE_BENCH_HOST_OVERRIDE
      benchSavedHost = wsHost;
      benchSavedPort = wsPort;
#endif

      // Build defaults (see LUMEN_DEVICE_HOST). An empty host counts as "not set" -- older
      // firmware already wrote host="" into cfg.json on never-set-up boards, so a missing-key-only
      // default would never reach them. A saved host with port 0 gets the default port so a
      // half-configured board never dials port 0.
      bool appliedDefault = false;
      hostMigrationPending = false;
#ifdef LUMEN_LEGACY_HOST
      // Exact, case-sensitive match (String::equals); persisted only by confirmHostMigration().
      if (strlen(LUMEN_DEVICE_HOST) > 0 && wsHost.equals(F(LUMEN_LEGACY_HOST))) {
        legacyPort = wsPort;
        wsHost = F(LUMEN_DEVICE_HOST);
        wsPort = LUMEN_DEVICE_PORT;
        hostMigrationPending = true;
        appliedDefault = true;
      } else
#endif
      if (wsHost.length() == 0 && strlen(LUMEN_DEVICE_HOST) > 0) {
        wsHost = F(LUMEN_DEVICE_HOST);
        wsPort = LUMEN_DEVICE_PORT;
        appliedDefault = true;
      } else if (wsHost.length() > 0 && wsPort == 0) {
        wsPort = LUMEN_DEVICE_PORT;
        appliedDefault = true;
      }
      if (appliedDefault) {
        Serial.print(F("glowline: applied build default host/port -> "));
        Serial.print(wsHost);
        Serial.print(':');
        Serial.println(wsPort);
      }

#ifdef GLOWLINE_BENCH_FORCE_DEFAULT_HOST
      wsHost = F(LUMEN_DEVICE_HOST);
      wsPort = LUMEN_DEVICE_PORT;
      Serial.print(F("glowline: BENCH -- host forced (not saved) -> "));
      Serial.print(wsHost);
      Serial.print(':');
      Serial.println(wsPort);
#endif

#ifdef GLOWLINE_OTA_TEST_FORCE_BAD_HOST
      // OTA rollback bench-testing only: ignore whatever host is actually saved in Settings ->
      // Usermods (that config lives in cfg.json on the filesystem partition, which an OTA app
      // update never touches -- a real "broken" OTA build would otherwise just keep using the
      // correct, already-working host and never actually fail). example.com resolves and
      // completes a TLS handshake, so beginConnect() gets past DNS/TCP/TLS, but it isn't a
      // WebSocket server, so pollHandshake() never sees a 101 and CONNECTED never fires --
      // mark-valid never runs, and the rollback timeout in loop() eventually fires for real.
      // In memory only: addToConfig() writes back the saved host (GLOWLINE_BENCH_HOST_OVERRIDE), so
      // a config save during the test can't leave the rolled-back image dialing example.com.
      // With a badssl.com GLOWLINE_OTA_TEST_BAD_HOST_NAME the failure is earlier: the certificate
      // is rejected, so TLS never completes.
      // NEVER define this flag in a build meant to run for real.
      wsHost = F(GLOWLINE_OTA_TEST_BAD_HOST_NAME);
      wsPort = 443;
#endif

      // Apply new settings: drop any existing connection and reconnect
      // immediately, whether this is the initial boot load or a change
      // saved from Settings -> Usermods.
      resetAndScheduleImmediateConnect();

      // Only a live save (the second-and-later call) counts as "a config
      // change" for the success signal -- not the initial boot-time load of
      // whatever was already saved.
      if (hasLoadedConfigOnce) successSignalPending = true;
      hasLoadedConfigOnce = true;

      return configComplete;
    }
};

static GlowlineUsermod glowline;
REGISTER_USERMOD(glowline);

#ifdef GLOWLINE_SERIAL_PROVISION
// Called by WLED's serial handler (wled00/wled_serial.cpp) for a {"lumen":{...}} line, with the JSON
// buffer locked. Serial only: see GlowlineUsermod::serialCommand().
void glowlineSerialCommand(JsonObject cmd) {
  glowline.serialCommand(cmd);
}
#endif

#ifdef GLOWLINE_BLANK_CUT_LEDS
// Called by WLED's loop (wled00/wled.cpp) right before it rebuilds the LED outputs after a settings
// change. See GlowlineUsermod::blankCutLeds().
void glowlineBeforeBusInit() {
  glowline.blankCutLeds();
}
#endif
