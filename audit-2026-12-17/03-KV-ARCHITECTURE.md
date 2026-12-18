# 3. KV store: hardware polling separated from API reads

## Before

The API script, the CLI, the UniFi agent and the daemon all read and wrote `/proc/power/*` directly.
Every web request caused about 8 SPI transfers to the meter chips, in parallel with the daemon's own
polling. Nobody could tell whether a value was fresh.

## Now

```
                      writes one line, waits for "ok" / "err <code> <text>"
  web API (CGI) ──┐   ┌──────────────────────────────────────────────┐
  mfi-ctl (CLI) ──┼──▶│ /var/run/mfid.sock  (root only)              │
  cron schedules ─┤   └──────────────────────┬───────────────────────┘
  UniFi agent ────┘                          ▼
        ▲                         ┌──────────────────────┐   SPI / GPIO
        │ read only               │        mfid          │◀────────────▶ meters, relays
        │                         │ the only hardware    │
  ┌─────┴──────────────────────┐  │ owner; polls every   │
  │ KV store in RAM (tmpfs)    │◀─│ 2 s; safety checks   │
  │ /var/run/mfi-cache.kv      │  └──────────────────────┘
  │ /var/run/mfi-cache.json    │   written to a temporary file, then renamed:
  │ /var/run/mfi-sys.kv        │   a reader sees the old or the new file, never half of one
  └────────────────────────────┘
```

- **One owner.** Only `mfid` touches `/proc/power`, the relays and the meter chips.
- **Readers** (`GET`, `mfi-ctl status`, the UniFi agent) open the KV file and nothing else.
  `mfi-cache.json` is the ready-made API answer; `mfi-cache.kv` is the same data as `key=value` lines
  for shell scripts and the agent; `mfi-sys.kv` holds slow system facts (model, memory, meter signature).
- **Writers** send one text line to the socket, for example `set-outlet 8 on`. `mfid` checks lock and
  trip state, writes the hardware, refreshes the KV store, then answers. So the next read after a
  successful write already shows the new state.
- **Fresh or stale.** The store carries `uptime_ms` from the monotonic clock. A reader calls it stale
  when it is older than `3 x interval + 4 s` (10 s at the default 2 s). The API then answers
  `"stale": true`, and writes answer `503`. Clock changes by NTP do not affect this.
- **If the daemon is down**, schedules can still switch with `mfi-ctl --direct`, so a cron job is not lost.

Sample of `/var/run/mfi-cache.kv`:

```
updated=1797551479
uptime_ms=712882
interval=2
count=8
total.power=0.000
outlet.1.relay=0
outlet.1.lock=0
outlet.1.voltage=0.000
outlet.1.current=0.0000
outlet.1.power=0.000
outlet.1.pf=0.0000
outlet.1.energy=0.000
outlet.1.monthly_wh=0.0000
outlet.1.tripped=0
...
```

## Measured effect (same device)

| | Before | After |
|---|---|---|
| Extra SPI transfers per `GET` | 7.9 | 0.1 (noise) |
| SPI rate, idle / under API load | 18 / 51 per s | 17 / 17 per s |
| Median time to switch an outlet | 142 ms | 51 ms |
| Stale data flagged | no | yes |
| Daemon wake-ups in 20 s | 17 | 14 |

## Limits

- The store lives in RAM and is rebuilt after boot; energy counters are saved to flash hourly by `mfid`.
- Under very heavy load (seen with the broken build, load about 10) `mfid` itself can be delayed.
  Readers then report stale data instead of wrong data.
- The socket is root-only. uhttpd runs CGI as root on this image; a non-root web server would need a group.
