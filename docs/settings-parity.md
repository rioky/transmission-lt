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

84 known keys: ~73 full, ~3 approx, ~8 stored.

## Session settings

| Key | Default | Status | Handling |
|---|---|---|---|
| `announce-ip` | `""` | full | `settings_map` → `announce_ip` |
| `announce-ip-enabled` | `false` | full | `settings_map` (with `announce-ip`) |
| `bind-address-ipv4` | `""` | full | `listen_interfaces` / `outgoing_interfaces` |
| `bind-address-ipv6` | `""` | full | `listen_interfaces` / `outgoing_interfaces` |
| `blocklist-enabled` | `false` | full | `update_blocklist()` on start / `blocklist-update` |
| `blocklist-url` | `http://www.example.com/blocklist` | full | file / `http://` / `https://` fetch |
| `cache-size-mb` | 4 | full | disk-cache size in MiB (RAM cache for blocks read while seeding); `cache-size-mib` is the fallback spelling, both written on save |
| `cache-size-mib` | — | full | alias of `cache-size-mb` |
| `dht-enabled` | `true` | full | `settings_map` → `enable_dht` |
| `download-dir` | user Downloads | full | default `save_path` on add |
| `download-queue-enabled` | `true` | full | own download queue policy |
| `download-queue-size` | 5 | full | own download queue slots |
| `encryption` | `preferred` | approx | `required`/`preferred` → RC4, `allowed` → plain |
| `idle-seeding-limit` | 30 min | full | sweep (modes 0/1/2) |
| `idle-seeding-limit-enabled` | `false` | full | sweep gate |
| `incomplete-dir` | user Downloads | full | `save_path` until complete, then move |
| `incomplete-dir-enabled` | `false` | full | incomplete-dir gate |
| `ip-endpoints-ipv4` | `https://ip4.transmissionbt.com/` | stored | no libtorrent equivalent (`announce-ip` only) |
| `ip-endpoints-ipv6` | `https://ip6.transmissionbt.com/` | stored | no libtorrent equivalent |
| `lpd-enabled` | `true` | full | `settings_map` → `enable_lsd` |
| `message-level` | `info` | full | mapped onto `alert_mask` (off / critical / error / warn / info / trace) |
| `peer-congestion-algorithm` | `""` | stored | no direct libtorrent 2.0.16 knob (only uTP gain factors) |
| `peer-limit-global` | 200 | full | `connections_limit` |
| `peer-limit-per-torrent` | 50 | full | default `set_max_connections()` on add |
| `peer-port` | 51413 | full | `listen_interfaces`; `session-set` re-applies live |
| `peer-port-random-high` | 65535 | full | port picked uniformly in `[low, high]` at start and on `session-set` |
| `peer-port-random-low` | 49152 | full | port picked uniformly in `[low, high]` at start and on `session-set` |
| `peer-port-random-on-start` | `false` | full | listens on port 0 |
| `peer-socket-diffserv` | `0x04` | full | `settings_map` → `peer_dscp` |
| `pex-enabled` | `true` | full | explicit plugin set at session construction (`ut_pex` only when enabled) |
| `port-forwarding-enabled` | `true` | full | UPnP + NAT-PMP |
| `preallocation` | `sparse` | full | per-torrent `storage_mode_t` |
| `preferred-transports` | `["utp", "tcp"]` | approx | µTP on/off only; order beyond first ignored |
| `proxy-url` | absent | full | `proxy_hostname` / `proxy_port` / `proxy_type` |
| `queue-stalled-enabled` | `true` | full | sweep demotes stalled queued torrents |
| `queue-stalled-minutes` | 30 | full | sweep threshold |
| `rename-partial-files` | `true` | stored | no `incomplete_files_ext` in 2.0.16; rename on pause instead |
| `reqq` | 2000 | full | `max_out_request_queue` |
| `scrape-paused-torrents-enabled` | `true` | stored | no flag in libtorrent 2.0.16; no separate scrape timer |
| `seed-queue-enabled` | `false` | full | own seed queue policy |
| `seed-queue-size` | 10 | full | own seed queue slots |
| `seed-ratio-limit` | 2.0 | full | sweep (modes 0/1/2) |
| `seed-ratio-limited` | `false` | full | sweep gate |
| `sleep-per-seconds-during-verify` | 100 ms | stored | field kept, not throttled |
| `speed-limit-down` | 100 KiB/s | full | `download_rate_limit` |
| `speed-limit-down-enabled` | `false` | full | applied only when enabled |
| `speed-limit-up` | 100 KiB/s | full | `upload_rate_limit` |
| `speed-limit-up-enabled` | `false` | full | applied only when enabled |
| `tcp-enabled` | `true` | approx | derived from `preferred-transports` |
| `torrent-added-verify-mode` | `fast` | full | `fast` trusts resume `have_pieces`; `full` clears them on restore for a full recheck |
| `torrent-complete-verify-enabled` | `false` | full | `force_recheck()` on `torrent_finished_alert` (guarded against the recheck's own finish) |
| `trash-original-torrent-files` | `false` | full | deletes the source `.torrent` after add |
| `umask` | `022` | stored | POSIX `umask()` not applied |
| `upload-slots-per-torrent` | 8 | full | `set_max_uploads()` on add |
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
| `rpc-bind-address` | `0.0.0.0` | full | HTTP listen address |
| `rpc-enabled` | `false` (daemon default: `true`) | full | whether the HTTP server starts |
| `rpc-host-whitelist` | `""` | full | addresses / CIDR ranges / `*`, one per line |
| `rpc-host-whitelist-enabled` | `true` | full | whitelist gate (empty list disables) |
| `rpc-password` | `""` | full | plain or 40-char SHA1 hex digest |
| `rpc-port` | 9091 | full | HTTP listen port (0 = ephemeral) |
| `rpc-socket-mode` | `0750` | stored | HTTP only, no unix socket |
| `rpc-url` | `/transmission/rpc` | full | prefix: `/transmission/` and `/transmission/rpc` both served |
| `rpc-username` | `""` | full | HTTP Basic auth gate |
| `rpc-whitelist` | `127.0.0.1,::1` | stored | legacy spelling; `session-get` only |
| `rpc-whitelist-enabled` | `true` | stored | legacy spelling; `session-get` only |

## Scripts

| Key | Default | Status | Handling |
|---|---|---|---|
| `script-torrent-added-enabled` / `script-torrent-added-filename` | `false` / `""` | full | `TR_TORRENT_*` env on add |
| `script-torrent-done-enabled` / `script-torrent-done-filename` | `false` / `""` | full | on finish |
| `script-torrent-done-seeding-enabled` / `script-torrent-done-seeding-filename` | `false` / `""` | full | on seeding complete |

## Other

| Key | Default | Status | Handling |
|---|---|---|---|
| `default-trackers` | `""` | full | tiered list appended on add |
| `sequential-download` | `false` | full | default `sequential_download` on add |
| `start-added-torrents` | `true` | full | default `paused` on add |

## Gaps to close (in rough priority order)

1. `rename-partial-files` — libtorrent 2.0.16 has no
   `incomplete_files_ext`; rename files on pause instead.
2. `umask`, `sleep-per-seconds-during-verify`,
   `scrape-paused-torrents-enabled`, `ip-endpoints-*`,
   `peer-congestion-algorithm` — small or cosmetic; keep stored.
