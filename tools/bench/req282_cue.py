#!/usr/bin/env python3
"""REQ-282 bench: play cues on one strip through the dev server while reading the strip over the LAN.

A cue must change nothing the strip reports, so /json/state is read four times a second before, during
and after each one and compared. The key is asked for and never shown, saved or passed on the command line.

  python3 tools/bench/req282_cue.py --host lumen-b4170c.local            # the four patterns
  python3 tools/bench/req282_cue.py --host lumen-b4170c.local --soak 10  # 10 cues a minute for 10 minutes
"""
import argparse, getpass, json, sys, time, urllib.error, urllib.request

CUES = [("pulse", [255, 160, 0], 3000), ("breathe", [255, 255, 255], 5000),
        ("chase", [0, 0, 255], 3000), ("sweep", [0, 255, 0], 3000)]

ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument("--host", required=True, help="the strip on this Wi-Fi, name or IP")
ap.add_argument("--server", default="https://glowline-app-dev.cedericfrank.workers.dev")
ap.add_argument("--soak", type=int, metavar="MINUTES", default=0)
args = ap.parse_args()


def fetch(url, key=None, body=None):
    headers = {"User-Agent": "lumen-bench/1.0", "Content-Type": "application/json"}
    if key: headers["Authorization"] = "Bearer " + key
    req = urllib.request.Request(url, json.dumps(body).encode() if body else None, headers)
    with urllib.request.urlopen(req, timeout=10) as r: return json.load(r)


def info(): return fetch(f"http://{args.host}/json/info")["lumen"]


def state():
    s = fetch(f"http://{args.host}/json/state")
    s.get("nl", {}).pop("rem", None)  # a sleep timer's seconds left
    return s


def play(key, device, pattern, rgb, ms):
    """Sends one cue and watches the strip until it is over. True: delivered, and nothing changed."""
    before = state()
    try:
        sent = fetch(f"{args.server}/v1/devices/{device}/cues", key, {"pattern": pattern, "rgb": rgb, "durationMs": ms})
    except urllib.error.HTTPError as e:
        print(f"  {pattern}: the server said {e.code} {e.read().decode()[:200]}")
        return False
    if not sent.get("delivered"):
        print(f"  {pattern}: not played, reason {sent.get('reason')}")
        return False
    end, reads = time.time() + ms / 1000 + 1.5, 0
    while time.time() < end:
        now = state()
        reads += 1
        if now != before:
            diff = [k for k in set(now) | set(before) if now.get(k) != before.get(k)]
            print(f"  {pattern}: CHANGED {', '.join(f'{k}: {before.get(k)} -> {now.get(k)}' for k in diff)[:400]}")
            return False
        time.sleep(0.25)
    print(f"  {pattern}: played, state the same in {reads} reads")
    return True


start = info()
print(f"{args.host}: firmware {start['fw']}, last start {start['reset']}, lowest free memory {start['heap_min']}")
key = getpass.getpass("Lumen API key (not shown): ").strip()
ok = fails = 0
if args.soak:
    for i in range(args.soak * 10):
        began = time.time()
        good = play(key, start["device"], *CUES[i % 4][:2], 1500)
        ok, fails = ok + good, fails + (not good)
        if i % 10 == 9: print(f"minute {i // 10 + 1}: lowest free memory {info()['heap_min']}")
        time.sleep(max(0, 6.2 - (time.time() - began)))
else:
    for c in CUES:
        good = play(key, start["device"], *c)
        ok, fails = ok + good, fails + (not good)
        time.sleep(1)
end = info()
print(f"after: last start {end['reset']}, lowest free memory {end['heap_min']} (was {start['heap_min']})")
print(f"{'PASS' if not fails else 'FAIL'}: {ok} of {ok + fails} cues played and changed nothing")
sys.exit(1 if fails else 0)
