#pragma once

// Settings -> libtorrent::settings_pack mapping (libtorrent 2.0).
//
// apply_settings_to_pack() fills a settings_pack with every
// session-wide setting that has a direct libtorrent equivalent.
// apply_alt_speed() (re)applies only the two rate limits, so the
// alt-speed schedule / toggle can be refreshed without rebuilding
// the whole pack. make_settings_pack() is the convenience wrapper
// for session construction.
//
// Verified against libtorrent v2.0.11
// (include/libtorrent/settings_pack.hpp, default
// TORRENT_ABI_VERSION == 1). The 2.0 names differ from the 1.x ones
// in several places the old code guessed at:
//
//   * set_int(int, int) / set_bool(int, bool) / set_str(int, std::string)
//     only -- there is no set_enum() and no single `encryption` int.
//     Encryption is out_enc_policy / in_enc_policy (enc_policy) plus
//     allowed_enc_level (enc_level).
//   * peer_limit_global -> connections_limit (not max_connections);
//     peer_limit_per_torrent / upload_slots_per_torrent are per-torrent
//     (add_torrent_params::max_connections / ::max_uploads, or
//     torrent_handle::set_max_connections() / set_max_uploads()),
//     not session settings.
//   * proxy_url -> proxy_hostname (not proxy_host), proxy_port,
//     proxy_type (proxy_type_t), proxy_username / proxy_password.
//   * cache_size_mib -> cache_size, in 16 KiB blocks (MiB * 64), and
//     only under TORRENT_ABI_VERSION == 1; see "Uncertain" below.
//   * transports are enable_incoming/outgoing_{utp,tcp}; there is no
//     prefer_utp / enable_incoming_connections.
//   * peer_port / bind_address_* -> listen_interfaces (and
//     outgoing_interfaces when a bind address is set), built by
//     build_listen_interfaces(). A specific (non-wildcard) bind
//     address pins that family; an empty or wildcard bind
//     address ("0.0.0.0" / "::") means wildcard for that
//     family. When BOTH binds are empty-or-wildcard, the interfaces are
//     enumerated and every interface except the first suitable
//     one per family is marked `l` (listen, no tracker announce),
//     so only one socket per family announces.
//
// Units: Transmission KiB/s -> libtorrent bytes/s (*1024); a
// disabled limit is 0 (unlimited). seed_ratio_limit -> percent
// (*100, rounded). peer_socket_diffserv -> peer_dscp verbatim.
//
// Engine-only settings (no settings_pack entry -- do not invent one):
//   * download_dir / incomplete_dir (+ incomplete_dir_enabled):
//     add_torrent_params::save_path, decided per torrent.
//   * peer_limit_per_torrent, upload_slots_per_torrent: per torrent.
//   * pex_enabled: the ut_pex plugin plus per-torrent
//     torrent_flags::disable_pex.
//   * sequential_download: per-torrent torrent_flags::sequential_download
//     (auto_sequential below is only the high-availability heuristic).
//   * preallocation: per-torrent storage_mode_t (see
//     should_allocate_all_files()).
//   * download_queue_* / seed_queue_*: libtorrent queues via
//     active_downloads / active_seeds / active_limit + auto_managed
//     torrents; the engine owns the policy.
//   * blocklist_*: session::set_ip_filter(), loaded from blocklist_url.
//   * ip_endpoints_*: Transmission IP-discovery URLs; libtorrent has
//     no equivalent (announce_ip is the only tracker-IP knob).
//   * peer_congestion_algorithm (mapped onto utp_gain_factor only),
//     message_level (alert_mask is a
//     category bitmask, not a verbosity level), umask,
//     torrent_complete_verify_enabled, torrent_added_verify_mode,
//     idle_seeding_limit(_enabled), queue_stalled_*,
//     start_added_torrents, trash_original_torrent_files,
//     rename_partial_files,
//     scrape_paused_torrents_enabled, script_*, default_trackers.
//   * All rpc_* / anti_brute_force_* keys: the HTTP server, not the
//     session. All alt_speed_time_* keys: the engine's schedule.
//
// Uncertain / verify at build time:
//   * cache_size is gone in TORRENT_ABI_VERSION >= 2 (only a
//     deprecated_cache_size placeholder), where the disk cache is
//     auto-sized. It is guarded with TORRENT_ABI_VERSION == 1.
//   * file_checks_delay_per_block (sleep_per_seconds_during_verify,
//     milliseconds, verbatim) is likewise gone in
//     TORRENT_ABI_VERSION >= 2 (only a
//     deprecated_file_checks_delay_per_block placeholder). It is
//     guarded with TORRENT_ABI_VERSION == 1.
//   * share_ratio_limit == -1 meaning "no limit" (the libtorrent
//     convention for share_ratio_limit / seed_time_*_limit).
//   * Encryption "tolerated": outgoing pe_disabled / incoming
//     pe_enabled is an approximation of Transmission's
//     plain-preferred semantics. "allowed" and "preferred" collapse
//     (both pe_enabled): libtorrent has no plain-first vs
//     encrypted-first ordering.
//   * reqq -> max_out_request_queue and max_allowed_in_request_queue.
//   * proxy https is treated as http; socks5 resolves hostnames
//     locally, socks5h via the proxy; missing ports default to
//     80/443/1080.
//   * A bind address is applied to both listen_interfaces and
//     outgoing_interfaces (Transmission's bind-address affects
//     both listen and outgoing sockets).
//   * peer_port_random_on_start listens on port 0 (OS-chosen). The
//     random low/high range has no libtorrent setting: the engine
//     must pick a port in range itself and re-apply if it wants one.

#include <string>
#include <utility>
#include <vector>

#include "settings.hpp"

#include <libtorrent/enum_net.hpp>
#include <libtorrent/settings_pack.hpp>

// Fills `pack` with the session-wide mapping of `settings`, then
// applies the effective rate limits via apply_alt_speed(). Safe to
// call repeatedly on the same pack; set_* overwrite previous values.
void apply_settings_to_pack(libtorrent::settings_pack& pack, const Settings& settings);

// Sets upload_rate_limit / download_rate_limit from the effective
// limits: the alt-speed values when alt_speed_enabled, otherwise the
// normal speed limits (0 = unlimited when disabled). Idempotent;
// call it on alt-speed toggles and schedule boundaries instead of
// re-running apply_settings_to_pack().
void apply_alt_speed(libtorrent::settings_pack& pack, const Settings& settings);

// Convenience wrapper: a fresh pack built from `settings`.
libtorrent::settings_pack make_settings_pack(const Settings& settings);

// Pure decision behind build_listen_interfaces()'s
// both-binds-empty-or-wildcard path: filters `interfaces` to
// state up/unknown, preferred,
// up-flagged, non-unspecified addresses (de-duplicated by address,
// input order preserved) and marks exactly the first suitable
// interface per address family as announcing. Suitable means
// non-loopback, non-link-local, and with an internet route
// (lt::has_internet_route). Returns (address string, announce?)
// pairs; build_listen_interfaces() formats them with the `l`
// suffix on the non-announcing ones. No io_context needed, so
// tests can drive it with synthetic vectors.
std::vector<std::pair<std::string, bool>> choose_announcing_interfaces(
    std::vector<libtorrent::ip_interface> const& interfaces,
    std::vector<libtorrent::ip_route> const& routes);

// True when `address` means "all interfaces" for its family:
// empty (after trimming whitespace) or the wildcard spelling for
// that family -- "0.0.0.0" for IPv4, "::" for IPv6. The other
// family's wildcard spelling is a specific address, not a
// wildcard. Used by build_listen_interfaces() to decide whether
// a bind address pins its family.
bool is_wildcard_bind(const std::string& address, bool is_v6);

// Builds the libtorrent listen_interfaces value for `settings`:
// with a specific (non-wildcard) bind address set for a family,
// that address is used for its family and an empty-or-wildcard
// bind address stays wildcard for the other family (explicit user
// choice wins). When BOTH bind addresses are empty-or-wildcard,
// interfaces are enumerated via
// lt::enum_net_interfaces() / lt::enum_routes() and every kept
// interface is listed explicitly -- the first suitable one per
// family as `addr:<port>`, all others as `addr:<port>l` (listen
// only, not announced to trackers). Enumeration failure / empty
// results fall back to "0.0.0.0:<port>,[::]:<port>".
// <port> is 0 when peer_port_random_on_start, else peer_port.
// This is what apply_settings_to_pack() sets.
std::string build_listen_interfaces(const Settings& settings);

// true only for preallocation == "full". The engine maps this to
// libtorrent::storage_mode_allocate; "sparse" and "none" both map
// to storage_mode_sparse (libtorrent has no "none" mode).
bool should_allocate_all_files(const Settings& settings);
