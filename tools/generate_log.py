#!/usr/bin/env python3
"""Emit a synthetic logfmt stream on stdout.

    python3 tools/generate_log.py [LINES] > sample/app.log

The distribution is what makes this a useful test input rather than random
noise: a handful of message shapes carry most of the volume (a power law, as in
any real service), each shape appears with thousands of distinct ids and IP
addresses, and a small tail of rare errors hides underneath. That is exactly the
shape of data the agent's normalisation and hash map exist to handle — uniform
random messages would make both look far better than they are.
"""

from __future__ import annotations

import random
import sys

SEED = 20260818

SERVICES = [
    ("payments-api", 0.34),
    ("gateway", 0.26),
    ("auth-service", 0.18),
    ("batch-worker", 0.14),
    ("reporting-api", 0.08),
]

# (weight, level, template). Templates are formatted with random ids so the
# agent has to normalise them back down to one shape each.
TEMPLATES = [
    (0.30, "info",  'charge authorised order_id={id} customer={id}'),
    (0.18, "info",  'request completed path=/v1/{word}/{id} status=200'),
    (0.12, "info",  'cache hit key={word}:{id}'),
    (0.09, "warn",  'slow query took {ms}ms table={word} rows={id}'),
    (0.07, "warn",  'retrying downstream call attempt={small} upstream={word}'),
    (0.06, "info",  'session {uuid} refreshed for user {id}'),
    (0.05, "warn",  'Connection is not available, pool exhausted active={small}'),
    (0.04, "error", 'HTTP 503 returned to caller order_id={id} upstream={word}'),
    (0.03, "error", 'connection refused from {ip} port {small}'),
    (0.025, "error", 'timeout calling user {id} from {ip} after {ms}ms'),
    (0.015, "error", 'java.lang.IllegalStateException: shard {small} is read-only'),
    (0.005, "fatal", 'java.lang.OutOfMemoryError: Java heap space heap_mb={id}'),
]

WORDS = ["ledger", "billing", "settle", "orders", "profile", "invoice", "audit"]


def main() -> int:
    lines = int(sys.argv[1]) if len(sys.argv) > 1 else 100_000
    rng = random.Random(SEED)

    service_names = [s for s, _ in SERVICES]
    service_weights = [w for _, w in SERVICES]
    template_weights = [w for w, _, _ in TEMPLATES]

    out = sys.stdout
    second = 0
    for index in range(lines):
        if index % 40 == 0:
            second += 1

        service = rng.choices(service_names, service_weights)[0]
        _, level, template = rng.choices(TEMPLATES, template_weights)[0]

        message = template.format(
            id=rng.randint(1000, 9_999_999),
            small=rng.randint(1, 64),
            ms=rng.randint(5, 9000),
            word=rng.choice(WORDS),
            ip=f"10.0.{rng.randint(0, 255)}.{rng.randint(1, 254)}",
            uuid=f"{rng.getrandbits(32):08x}-{rng.getrandbits(16):04x}-"
                 f"{rng.getrandbits(16):04x}-{rng.getrandbits(16):04x}-"
                 f"{rng.getrandbits(48):012x}",
        )

        out.write(
            f'ts=2026-08-18T{second // 3600 % 24:02d}:'
            f'{second // 60 % 60:02d}:{second % 60:02d}Z '
            f'level={level} service={service} host=ip-10-0-{rng.randint(1, 9)}-'
            f'{rng.randint(1, 250)} msg="{message}" '
            f'latency_ms={max(1, int(rng.lognormvariate(3.4, 1.1)))}\n'
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
