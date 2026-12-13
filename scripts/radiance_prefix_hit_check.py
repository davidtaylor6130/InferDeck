#!/usr/bin/env python3
"""Radiance #1056 check through the InferDeck gateway: a prefix-cache hit must answer exactly like the cold run.
Each cycle uses a new seeded text, so the first request is cold (cached 0) and the second is a hit.
  GATEWAY_URL (default http://127.0.0.1:11434), GATEWAY_MODEL (default qwen4-35b-a3b), GATEWAY_API_KEY
  python radiance_prefix_hit_check.py [cycles]      exit 1 when any hit differs or a first run was not cold"""
import json, os, random, sys, urllib.request
BASE = os.environ.get("GATEWAY_URL", "http://127.0.0.1:11434").rstrip("/")
MODEL = os.environ.get("GATEWAY_MODEL", "qwen4-35b-a3b")
H = {"Content-Type": "application/json"}
if os.environ.get("GATEWAY_API_KEY"): H["Authorization"] = "Bearer " + os.environ["GATEWAY_API_KEY"]
WORDS = "record header offset stream sector table property container shape vertex polygon byte field".split()
TA = "alpha bravo charlie delta echo foxtrot golf hotel india juliet kilo lima"
Q = "\n\nRepeat the last twelve words of the text above exactly, separated by single spaces, and write nothing else."
def ask(P):
    body = {"model": MODEL, "max_tokens": 200, "temperature": 0, "top_k": 1, "reasoning_effort": "none",
            "messages": [{"role": "user", "content": "Text:\n" + P + " " + TA + Q}]}
    req = urllib.request.Request(BASE + "/v1/chat/completions", json.dumps(body).encode(), H, method="POST")
    with urllib.request.urlopen(req, timeout=900) as r: j = json.loads(r.read())
    u = j.get("usage") or {}
    return j["choices"][0]["message"].get("content") or "", (u.get("prompt_tokens_details") or {}).get("cached_tokens"), u.get("prompt_tokens")
N = int(sys.argv[1]) if len(sys.argv) > 1 else 10
seed = int(os.environ.get("REPRO_SEED") or random.randrange(1 << 30))
print(f"REPRO_SEED={seed}")
bad = 0
for c in range(N):
    rnd = random.Random(seed + c)
    P = " ".join(rnd.choice(WORDS) for _ in range(14000 if c % 2 == 0 else 28000))
    cold, k0, pt = ask(P); hit, k1, _ = ask(P)
    d = cold != hit or not k1 or (k0 or 0) * 2 > (pt or 0); bad += d
    print(f"cycle {c}: prompt {pt} tok | cold cached {k0} | hit cached {k1} | {'DIFF' if d else 'same'}", flush=True)
    if d: print(f"    cold {cold[:70]!r}\n    hit  {hit[:70]!r}", flush=True)
print(f"{N} cycles: hit != cold in {bad}")
sys.exit(1 if bad else 0)
