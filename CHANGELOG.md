# Changelog

All notable changes to this project are documented in this file.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and the project uses [Semantic Versioning](https://semver.org/).

## [Unreleased]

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


[Unreleased]: https://github.com/OpenIRL/openirl-relay/compare/2.0.1...HEAD
[2.0.1]: https://github.com/OpenIRL/openirl-relay/compare/2.0.0...2.0.1
[2.0.0]: https://github.com/OpenIRL/openirl-relay/releases/tag/2.0.0
