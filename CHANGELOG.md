# Changelog

All notable changes to this project are documented in this file.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and the project uses [Semantic Versioning](https://semver.org/).

## [Unreleased]

### Security

- HTTP: a request path longer than 2048 characters is answered `414` before
  any route is matched, and the HTTP workers run on a 4 MiB stack. Before, a
  long `/stats/` path overflowed the 128 KiB default thread stack of the
  Alpine image in the route regex and crashed the relay.
- HTTP: request bodies are limited, to 1 MiB on the management listener. The
  public listener answers anything but `GET` and `HEAD` with `405` before a
  body is read. Before, any body was read into memory in full.
- Management API: `/health` is open for `GET` and `HEAD` only.
- cpp-httplib is updated from 0.18.3 to 0.72.0, which contains the fixes for
  published advisories against the versions in between.
- SRT players are limited in total, per stream and per player key
  (`[server.srt]` `max_players = 500`, `max_players_per_stream = 100`,
  `max_players_per_key = 20`; 0 = no limit). A player over a limit is refused
  in the handshake (reject reason 1429) and reported as
  `connection.refused` with reason `limit`. Before, one play key could open
  players until threads or memory ran out.
- SRT: when no thread can be started for a new publisher or player, that
  connection is refused. Before, the uncaught exception ended the process.
- Logs name a stream and a player key by id instead of by key. Before, the
  SRT adapters and the stream registry wrote ingest and player keys to the
  log at `info`.
- License activation: an unexpected activation response counts as a failed
  attempt and is retried. Before, an envelope with a non-string `kid`, or a
  signed payload with a field of the wrong type, ended the process at every
  start.
- With a license credential installed, connections are refused from the
  start of the listeners until the first activation attempt and the plugin
  scan are done. Before, a client that an access rule would block was
  admitted on its key alone until the plugins had loaded. When a plugin with
  admission rules is unloaded (for example when the lease lapses), the relay
  now logs a warning that its rules are no longer enforced.
- HTTP rate limit: behind the reverse proxy, the last `X-Forwarded-For`
  element (the address the proxy saw) keys the bucket, and only when it is
  an IP address. Before, the first element was used, which the client
  chooses itself behind a proxy that appends to the header. The limiter
  tracks at most 10000 callers per minute; further callers share one
  bucket.
- SRT: a player whose key is revoked while it connects is dropped. Before,
  one that registered just after the revoke sweep kept playing until it
  disconnected.

## [2.1.0] - 2026-12-08

### Changed

- **Breaking (plugin ABI):** an admission filter's `admit` takes the id of
  the player key a player presented (`player_key_id`, after `stream_id`; 0 for
  a publisher or an unknown key). Plugins with an admission filter must be
  rebuilt.
- **Breaking:** the management API addresses a stream by its id:
  `GET`/`PATCH`/`DELETE /api/v1/streams/<id>` instead of
  `/api/v1/streams/<ingest key>`. Stream responses carry the `id`. Ingest keys
  are credentials and no longer appear in request paths, so they stay out of
  proxy and access logs. A key in the path now answers `404 not_found`.
- Stream ids are never reused: an existing database is upgraded on start, and
  every stream keeps its id.
- **Breaking:** plugin routes address a stream by its id as well. A pattern
  takes `:stream_id`; the host resolves it, passes the plugin `stream_id` and
  `ingest_key`, and answers an unknown id with 404. Patterns that capture
  `ingest_key` (`/streams/:ingest_key+`) are refused, so plugins built for 2.0
  that register such a route fail to load.

- A key is now resolved before the admission filters run. A client they block
  is still answered "not authorized", whether its key exists or not.
- Bundled plugins: OpenIRL Relay plugins 1.0.0.

### Added

- `/stats` reports `delivered` for SRT and SRTLA publishers: the share of the
  last second's packets that reached the player in time. It stands beside
  `quality`, which counts the packets that arrived on the first try — a weak
  link in a bond lowers `quality` while `delivered` stays at 100. An ingest
  plugin reports it through `RelayPublisherStats.delivered` (plugin ABI,
  appended; `-1` omits it), so RIST reports it too. The ABI now documents
  `quality` as that first-try share, as the Relay has always used it.

- Plugins can read a live stream in-process by its id (`stream_tap_open`,
  then `consumer_next` / `consumer_close`), for analysis without a key or a
  network hop. A tap is no player: it is not counted in `players` or the
  stats and does not keep a stream alive.
- Plugins can drop the players of one player key (`kick_player_key`, by the
  stream's and the key's ids); the key stays valid.
- Player keys have ids: a stream answers `player_keys: [{"id", "key"}]` next
  to `egress_keys`. A key keeps its id while it stays on the stream; changing
  the keys no longer replaces the ones that stay, and an id is never handed
  out again (an existing database is upgraded on start, keeping every id).
  Keys are listed in the order they were added.
- The image ships the tz database (`tzdata`), so plugins can judge wall-clock
  times in a named zone such as `Europe/Berlin`, daylight saving time
  included.
- Plugins can keep runtime settings: one JSON document per plugin, stored in
  the database and editable through the plugin's own management routes, e.g.
  from OpenIRL Console. A plugin reaches only its own document. Every change is
  recorded in the audit trail (`plugin.settings.updated`/`.deleted`), which
  names the plugin but never the document.
- Protocol plugins can pass the client's IP when they authorize a key
  (`authorize_ingest_from`/`authorize_egress_from`), so access rules also
  apply to RTMP and RIST.
- Admission filters learn which stream a key belongs to, by ingest key and by
  stream id, so access rules can be set per stream, player keys included.
- Observer plugins get events: one `on_event` callback replaces
  `on_stream_started`/`on_stream_stopped`/`on_admin_action`. An event has a
  type, an actor, the stream's id and key, and JSON data. Types today:
  `stream.created`/`.updated`/`.deleted`, `stream.online`/`.offline` (with
  `reason` `disconnected` or `kicked`), `apikey.created`/`.deleted` and
  `plugin.settings.updated`/`.deleted`. New types come without an ABI change.
  Event data never holds a key, and a deleted stream's id lets plugins drop
  what they keep for it (access rules). Stats samples carry the stream id too.
  Plugins must be rebuilt against the new header.
- An event names who caused it: the API key whose request it came from, as
  `<key name> (#<key id>)`, kicks included; `""` when the Relay itself acted
  (a publisher connecting or leaving).
- `stream.updated` says what changed: the name from and to, and how many
  player keys were added and removed (never the keys themselves).
- Plugins can raise events of their own (`events_open`/`emit_event`), so the
  audit trail shows what they changed, for example a new access rule. The
  Relay names each event after its plugin (`access_control.rule.created`), so a
  plugin can speak neither for the Relay nor for another plugin.

- SRT and SRTLA ask the admission filters (access control) in the handshake,
  for unknown keys too: a denied publisher or player is refused before its
  connection exists, and a filter sees every attempt, a guessed key included.
- Every connection attempt is an event: `connection.accepted` when a
  publisher or player gets in, `connection.refused` with the reason
  (`unknown_key`, `denied`, `busy`, `not_live`, `malformed`, `latency`) when
  not, both with the client's IP and never the key. Refusals are delivered
  from a bounded queue, so a flood of attempts cannot slow the Relay down.

### Fixed

- SRT and SRTLA passed `ip:port` to admission filters, which match on the IP
  alone, so access rules never matched an SRT client.

## [2.0.1] - 2026-12-06

### Changed

- Bundled plugins updated.
- The installer and the compose file name the management UI OpenIRL Console.

## [2.0.0] - 2026-12-05

### Added

- First release of OpenIRL Relay. One relay binary replaces the SRT Live
  Server and SRTLA receiver containers of the earlier `srtla-receiver` stack.
  The management UI is now OpenIRL Console.
- SRT ingest, SRTLA ingest (bonded uplinks) and SRT egress.
- Per-stream publish and play keys, managed through a management API with
  SQLite persistence.
- Public stats endpoint per play key, compatible with NOALBS 2.14.0 and newer.
- Signed, license-gated plugin system for optional extensions.
- Installer and runtime manager `relay.sh` with automatic HTTPS.
- `relay.sh migrate` imports stream IDs from an `srtla-receiver` installation.
  API keys are not migrated.

### Changed

- The container image is `ghcr.io/openirl/openirl-relay`. The old
  `srtla-receiver` image is no longer updated.
- SRT ports are swapped against `srtla-receiver`: publish on 4000, play on 4001.
- Built on the OpenIRL SRT fork `v1.5.7+openirl.0` (Haivision SRT 1.5.7).


[Unreleased]: https://github.com/OpenIRL/openirl-relay/compare/2.1.0...HEAD
[2.1.0]: https://github.com/OpenIRL/openirl-relay/compare/2.0.1...2.1.0
[2.0.1]: https://github.com/OpenIRL/openirl-relay/compare/2.0.0...2.0.1
[2.0.0]: https://github.com/OpenIRL/openirl-relay/releases/tag/2.0.0
