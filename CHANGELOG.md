# Changelog

All notable changes to this project are documented in this file.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and the project uses [Semantic Versioning](https://semver.org/).

## [Unreleased]

### Added

- At log level `debug`, SRT and SRTLA publishers and players log what goes
  wrong while they are connected, and only that: data or a track (video,
  audio) that stops and comes back, packets lost on the way or dropped as too
  late, timestamp jumps, a player falling behind, and bonded links that join,
  fall silent or leave. Each incident is one line, however long it lasts;
  each connection ends with a one-line summary. They name a connection by its
  number and stream id, never by key or address.

### Fixed

- Stuttering audio after a publisher restarted its encoder within
  `publisher_exit_delay_s`: players stayed connected while the timestamps
  started over. The Relay now ends the players' connections in that case, so
  they reconnect to the new stream. A publisher that only lost its connection
  and carries on its timestamps still keeps its players.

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
