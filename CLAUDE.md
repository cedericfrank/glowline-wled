# CLAUDE.md

Fork of WLED with a custom usermod (`usermods/glowline/`). This repo is **public**: everything
committed here is published. See `AGENTS.md` for WLED coding conventions.

## Session start

Follow the lumen-shared session protocol (end of this file); it outranks anything else here about session start, reporting
and lumen-shared edits. If `~/dev/lumen-shared` is not in your working directories, stop and ask the maintainer to restart
with it attached. State and priorities live there, never in this public repo. `docs/PLAN.md` (local-only, never committed)
holds the technical design. This repo owns `lumen-shared/contracts/firmware.md`.

## Rules

1. **"Continue" means start:** the next request in `lumen-shared/requests/`, then the ROADMAP's current milestone. Stop for
   the maintainer's go at Rule 5, where a request or the ROADMAP says so, or when asked for a plan. Nothing under the
   ROADMAP's "Later" starts without one: bench stability beats features.
2. Stay in this repository. Exception: the attached lumen-shared directory, edited per the session
   protocol.
3. **Keys:** never open, print, copy or `cat` anything in `~/.lumen-keys/`. The signing script
   reads keys by path from `$LUMEN_OTA_KEY_DIR`; it may be run, but its output must never contain
   key material. Never commit keys or signed binaries.
4. **Never flash, erase, or push OTA to any device.** Build only; the maintainer does every device
   operation.
5. **Frozen** unless a change is justified first and approved: the embedded OTA public keys, the OTA rollback logic
   (including the `extern "C" verifyRollbackLater()` override), the partition table, the usermod's WLED usermod ID, and
   EUPL/WLED copyright notices. One approved exception (2026-10-12, REQ-060): the stock `markOTAvalid()` rollback fix; see
   `lumen-shared/decisions/glowline-wled.md` "Firmware".
6. One variable per release: no upstream WLED merges, platform upgrades, or refactors.
7. Verify WLED, ESP-IDF and Arduino-ESP32 specifics against source or official docs; cite file and
   line when reporting.
8. Small commits, conventional-commit messages.

## Toolchain

- PlatformIO CLI (`brew install platformio`) with `pioarduino/platform-espressif32`
  (selected per env in `platformio_override.ini`); Node.js for the web UI build.
- Target: ESP32-S3, 16MB flash + PSRAM.

## Build

```bash
npm ci && npm run build                          # web UI headers; required before any pio build
pio run -e esp32s3_lumen_prod                    # release env; esp32s3_lumen_dev for the dev Worker
```

Always pass `-e` explicitly. Firmware version is set per build via
`PLATFORMIO_BUILD_FLAGS='-D GLOWLINE_FW_VERSION=\"x.y.z\"'` (changing it wipes `.pio/build`).
Signing: `usermods/glowline/readme.md` ("Signing a release (macOS)").
Envs containing `BENCH` / `DO_NOT_SHIP`, and the `GLOWLINE_OTA_TEST_FORCE_BAD_HOST` flag, are for
bench rollback tests only; never ship their output.

## Tests

`npm test` needs no board. Never run it beside a build: `tools/cdata-test.js` rewrites the `wled00/html_*.h` headers the
build reads. A request's acceptance tests go in `usermods/glowline/test/acceptance/REQ-nnn/`; what only a strip can show
is a bench check, named in the request before the build.

@../lumen-shared/SESSION-PROTOCOL.md
