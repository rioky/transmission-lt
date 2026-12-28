# Settings parity inventory

`settings.json` keys tracked against their effect in `transmission-lt`.
The `Settings` struct mirrors upstream Transmission's keys; unknown
keys are preserved verbatim on save. `session-get` / `session-set`
cover the same set (see `docs/rpc-parity.md` §3–4).

Status legend:

- **full** — really applied (libtorrent `settings_pack`, per-torrent
  params, `TorrentStore` state, or the HTTP layer).
- **approx** — applied, but with a libtorrent difference (see note).
- **stored** — loaded, kept, reported by `session-get` / settable via
  `session-set`, but no runtime effect yet.

84 known keys: 74 full, 5 approx, 3 stored (82 table rows; two keys share a row).

**Spellings.** Upstream writes `settings.json` in two styles: Tr4
(hyphenated keys, some values as ints) and Tr5 (snake_case keys).
Load normalizes both: snake_case keys become hyphenated, legacy
`ratio-limit` / `peer-socket-tos` fold in, and int enum forms become
strings (`message-level` 0–6, `preallocation` 0–2, `encryption`
0–2, `alt-speed-time-day` as a `TR_SCHED_*` bitmask,
`preferred-transports` as `[0=utp, 1=tcp]`, `peer-socket-diffserv`
as a name, `umask` / `rpc-socket-mode` as octal strings). Save
writes the upstream-canonical forms back (int enums, both key
spellings where upstream accepts either), so files written here
round-trip through upstream. `session-set` accepts hyphenated,
snake_case and camelCase spellings, plus the same int forms;
`session-get` reports `alt-speed-time-day` and
`preferred-transports` as ints.

## Session settings

| Key | Default | Status | Handling |
|---|---|---|---|
| `announce-ip` | `""` | full | `settings_map` → `announce_ip` |
| `announce-ip-enabled` | `false` | full | `settings_map` (with `announce-ip`) |
| `bind-address-ipv4` | `""` | full | `listen_interfaces` / `outgoing_interfaces` |
| `bind-address-ipv6` | `""` | full | `listen_interfaces` / `outgoing_interfaces` |
| `blocklist-enabled` | `false` | full | `update_blocklist()` on start / `blocklist-update` |
| `blocklist-url` | `http://www.example.com/blocklist` | full | file / `http://` / `https://` fetch |
| `cache-size-mb` | 4 | stored | disk-cache size in MiB (RAM cache for blocks read while seeding); mapped to `cache_size`, but libtorrent 2.0.16 has no consumer for it; `cache-size-mib` is the fallback spelling, both written on save |
| `cache-size-mib` | — | stored | alias of `cache-size-mb` |
| `dht-enabled` | `true` | full | `settings_map` → `enable_dht` |
| `download-dir` | user Downloads | full | default `save_path` on add |
| `download-queue-enabled` | `true` | full | own download queue policy |
| `download-queue-size` | 5 | full | own download queue slots |
| `encryption` | `preferred` | approx | `required` → RC4 only, `preferred`/`allowed` → RC4 first, `tolerated` → plain out |
| `idle-seeding-limit` | 30 min | full | sweep (modes 0/1/2) |
| `idle-seeding-limit-enabled` | `false` | full | sweep gate |
| `incomplete-dir` | user Downloads | full | `save_path` until complete, then move |
| `incomplete-dir-enabled` | `false` | full | incomplete-dir gate |
| `ip-endpoints-ipv4` | `https://ip4.transmissionbt.com/` | full | fetch when `announce-ip` empty + enabled, at startup and on `session-set` (re-fetch); no libtorrent equivalent |
| `ip-endpoints-ipv6` | `https://ip6.transmissionbt.com/` | full | fallback fetch when `announce-ip` empty + enabled, at startup and on `session-set` (re-fetch); no libtorrent equivalent |
| `lpd-enabled` | `true` | full | `settings_map` → `enable_lsd` |
| `message-level` | `info` | full | mapped onto `alert_mask` (off / critical / error / warn / info / trace) |
| `peer-congestion-algorithm` | `""` | approx | no TCP knob (OS handles it); mapped onto `utp_gain_factor` (bbr/htcp/westwood 4, cubic 3, reno 2; empty/unknown leaves libtorrent default 3000) |
| `peer-limit-global` | 200 | full | `connections_limit` |
| `peer-limit-per-torrent` | 50 | full | `set_max_connections()` on add and on `session-set` (torrents with an own `peer-limit` keep theirs) |
| `peer-port` | 51413 | full | `listen_interfaces`; `session-set` re-applies live |
| `peer-port-random-high` | 65535 | full | port picked uniformly in `[low, high]` once, when the flag turns on |
| `peer-port-random-low` | 49152 | full | port picked uniformly in `[low, high]` once, when the flag turns on |
| `peer-port-random-on-start` | `false` | full | picked port kept across later `session-set` calls |
| `peer-socket-diffserv` | `0x04` | full | `settings_map` → `peer_dscp`; name (`"le"`, `"ef"`, …) or int on load |
| `pex-enabled` | `true` | full | explicit plugin set at construction; live via per-torrent `disable_pex` on `session-set` |
| `port-forwarding-enabled` | `true` | full | UPnP + NAT-PMP |
| `preallocation` | `sparse` | full | per-torrent `storage_mode_t` |
| `preferred-transports` | `["utp", "tcp"]` | approx | µTP on/off only; order beyond first ignored; int codes `[0, 1]` in RPC / file |
| `proxy-url` | absent | full | `proxy_hostname` / `proxy_port` / `proxy_type`; `socks5` resolves locally, `socks5h` via proxy |
| `queue-stalled-enabled` | `true` | full | sweep demotes stalled queued torrents |
| `queue-stalled-minutes` | 30 | full | sweep threshold |
| `rename-partial-files` | `true` | full | `.part` suffix on pause, stripped on resume / completion |
| `reqq` | 2000 | full | `max_out_request_queue` + `max_allowed_in_request_queue` |
| `scrape-paused-torrents-enabled` | `true` | full | 15 s sweep calls `scrape_tracker(-1)` for paused torrents, at most once per 1800 s (libtorrent auto-scrapes only `auto_managed` torrents) |
| `seed-queue-enabled` | `false` | full | own seed queue policy |
| `seed-queue-size` | 10 | full | own seed queue slots |
| `seed-ratio-limit` | 2.0 | full | sweep (modes 0/1/2) |
| `seed-ratio-limited` | `false` | full | sweep gate |
| `sleep-per-seconds-during-verify` | 100 ms | stored | mapped to `file_checks_delay_per_block`, but no consumer in libtorrent 2.0.16 |
| `speed-limit-down` | 100 KiB/s | full | `download_rate_limit` |
| `speed-limit-down-enabled` | `false` | full | applied only when enabled |
| `speed-limit-up` | 100 KiB/s | full | `upload_rate_limit` |
| `speed-limit-up-enabled` | `false` | full | applied only when enabled |
| `tcp-enabled` | `true` | approx | derived from `preferred-transports` |
| `torrent-added-verify-mode` | `fast` | full | `fast` trusts resume `have_pieces`; `full` clears them on restore for a full recheck |
| `torrent-complete-verify-enabled` | `false` | full | `force_recheck()` on `torrent_finished_alert` (guarded against the recheck's own finish) |
| `trash-original-torrent-files` | `false` | full | deletes the source `.torrent` after add |
| `umask` | `022` | full | POSIX `umask()` at construction and on `session-set` |
| `upload-slots-per-torrent` | 8 | full | `set_max_uploads()` on add and on `session-set` |
| `utp-enabled` | `true` | approx | derived from `preferred-transports` |

## Alt-speed settings

| Key | Default | Status | Handling |
|---|---|---|---|
| `alt-speed-down` | 50 KiB/s | full | schedule sweep toggles session limits |
| `alt-speed-enabled` | `false` | full | alt limits override normal limits |
| `alt-speed-time-begin` | 540 (09:00) | full | schedule sweep |
| `alt-speed-time-day` | `all` | full | `all` / `weekdays` / `weekends` / weekday list |
| `alt-speed-time-enabled` | `false` | full | schedule gate |
| `alt-speed-time-end` | 1020 (17:00) | full | schedule sweep |
| `alt-speed-up` | 50 KiB/s | full | schedule sweep toggles session limits |

## RPC settings

| Key | Default | Status | Handling |
|---|---|---|---|
| `anti-brute-force-enabled` | `false` | full | pause after N failed logins per address |
| `anti-brute-force-threshold` | 100 | full | failure count before the pause |
| `rpc-authentication-required` | `false` | full | HTTP Basic auth gate |
| `rpc-bind-address` | `0.0.0.0` | full | HTTP listen address; a filesystem path starting with `/` (POSIX) binds an `AF_UNIX` socket instead of TCP, `actual_port()` 0 |
| `rpc-enabled` | `false` (daemon default: `true`) | full | whether the HTTP server starts |
| `rpc-host-whitelist` | `""` | full | addresses / CIDR ranges / `*`, one per line |
| `rpc-host-whitelist-enabled` | `true` | full | whitelist gate (empty list disables) |
| `rpc-password` | `""` | full | plain or 40-char SHA1 hex digest |
| `rpc-port` | 9091 | full | HTTP listen port (0 = ephemeral) |
| `rpc-socket-mode` | `0750` | full | `chmod()` on the unix socket only (POSIX); octal string on load; no effect on a TCP bind |
| `rpc-url` | `/transmission/rpc` | full | prefix: `/transmission/` and `/transmission/rpc` both served |
| `rpc-username` | `""` | full | HTTP Basic auth gate |
| `rpc-whitelist` | `127.0.0.1,::1` | full | exact / CIDR / IPv4 wildcards (`192.168.1.*`) / `*` |
| `rpc-whitelist-enabled` | `true` | full | whitelist gate (empty list disables) |

## Scripts

| Key | Default | Status | Handling |
|---|---|---|---|
| `script-torrent-added-enabled` / `script-torrent-added-filename` | `false` / `""` | full | `TR_TORRENT_*` env on add |
| `script-torrent-done-enabled` / `script-torrent-done-filename` | `false` / `""` | full | on finish |
| `script-torrent-done-seeding-enabled` / `script-torrent-done-seeding-filename` | `false` / `""` | full | on seeding complete |

## Other

| Key | Default | Status | Handling |
|---|---|---|---|
| `default-trackers` | `""` | full | tiered list appended on add and re-applied to existing torrents on `session-set` (tier 0, deduped) |
| `sequential-download` | `false` | full | `sequential_download` flag on add and on `session-set` (session-set is authoritative for existing torrents) |
| `start-added-torrents` | `true` | full | default `paused` on add |

## Gaps to close (in rough priority order)

1. `cache-size-mb` / `sleep-per-seconds-during-verify` — mapped but
   without a consumer in libtorrent 2.0.16; keep stored.
