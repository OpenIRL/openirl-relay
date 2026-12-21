# Licensing

Required Notice: Copyright (c) 2026 sr digital / servusrene

OpenIRL is a project of sr digital / servusrene, the licensor of OpenIRL Relay.

OpenIRL Relay uses **two source licenses**. Neither is an OSI open-source
license; both make the source available.

## 1. Base: PolyForm Perimeter 1.0.1

Everything in this repository **except** the files listed under section 2 is
licensed under **PolyForm Perimeter 1.0.1**, full text in
[`LICENSE.md`](LICENSE.md).

In short: you may use, modify and redistribute Relay for any purpose, including
commercial use (e.g. streaming or selling your own content), at any scale. The
one thing the license does not allow is providing to others a product that
competes with Relay, such as a relay or relay-hosting service, or reselling
Relay itself. That requires a separate commercial license from
sr digital / servusrene. The license does not expire and does not convert to
another license.

When you redistribute Relay, pass on the license terms and the `Required
Notice:` line above.

## 2. License enforcement: Elastic License 2.0

The files that check licenses and plugin signatures are licensed under the
**Elastic License 2.0**, full text in
[`LICENSES/Elastic-2.0.txt`](LICENSES/Elastic-2.0.txt). Each carries the SPDX
header `Elastic-2.0`:

- `src/license/verifier.{hpp,cpp}`: credential and lease verification
- `src/license/license_context.{hpp,cpp}`: entitlement state
- `src/license/activation.{hpp,cpp}`: online activation client
- `src/plugin/plugin_host.{hpp,cpp}`: entitlement gate and plugin signature check

In short: you may use, copy, modify and distribute these files, but you may not
circumvent or disable the license-key functionality, remove functionality it
protects, remove licensing or copyright notices, or provide the software to
third parties as a hosted or managed service.

What this means in practice:

1. The enforcement code is public and auditable. Its only network call is the
   activation request, sent only when you install a credential, to the
   activation endpoint built into the release. `GET /api/v1/license` shows
   it.
   There is no telemetry.
2. Without a credential, Relay runs with all base features and contacts no
   server.

## 3. Contributions

Code contributions require a Contributor License Agreement, so that the licensor
can keep offering commercial licenses. The agreement is not published yet. Until it
is, pull requests cannot be merged: please open an issue instead.

## 4. Third-party components

### Built into the relay binary

| Component | License |
|-----------|---------|
| [OpenIRL SRT fork](https://github.com/OpenIRL/srt) (libsrt, `srt` submodule) | MPL-2.0, SRTLA receiver: see below |
| [spdlog](https://github.com/gabime/spdlog) with bundled [fmt](https://github.com/fmtlib/fmt) | MIT |
| [nlohmann/json](https://github.com/nlohmann/json) | MIT |
| [toml++](https://github.com/marzer/tomlplusplus) | MIT |
| [cpp-httplib](https://github.com/yhirose/cpp-httplib) | MIT |
| [GoogleTest](https://github.com/google/googletest) | BSD-3-Clause, tests only, not shipped |

**libsrt.** The SRT library is Haivision SRT under MPL-2.0. Its source,
including any changes, is the `srt` submodule; each release names the fork tag
it is built from. The SRTLA receiver in that fork (`srtcore/srtla_rec.*`) is
OpenIRL's own code, published there under AGPL-3.0-only. As its copyright
holder, sr digital / servusrene also licenses those files as part of OpenIRL
Relay under the terms in sections 1 and 2. The AGPL does not apply to Relay.

### Shipped in the Docker image

The image adds unmodified Alpine Linux packages, linked dynamically. Their
sources are available through Alpine's
[aports](https://gitlab.alpinelinux.org/alpine/aports):

| Package | License |
|---------|---------|
| libsodium | ISC |
| SQLite | public domain |
| OpenSSL 3 | Apache-2.0 |
| libstdc++ | GPL-3.0 with GCC Runtime Library Exception |
| libcurl | curl (MIT-style), used by plugins |
| FFmpeg libavformat, libavcodec, libavutil | LGPL-2.1-or-later, used by plugins; no GPL components, replaceable |

### Premium plugins

Plugins may statically link permissive third-party code. For example,
`openirl.ingest.rist` includes librist (BSD-2-Clause), mbedTLS (Apache-2.0),
lz4 and xxHash (BSD-2-Clause) and cJSON (MIT). Each plugin ships a
`THIRD_PARTY_LICENSES.md` with the required notices.

### Where the notices are in the image

- `/usr/share/licenses/openirl-relay/`: this file, `LICENSE.md` and `LICENSES/`
- `/usr/share/licenses/openirl-relay/third-party/`: license files of the
  components built into the binary, and of libsrt
- `/usr/share/licenses/openirl-relay-plugins/`: the plugins' notices
