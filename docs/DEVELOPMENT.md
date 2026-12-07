# Development

The **image build** happens via Docker (multi-stage, Alpine). The patched
libsrt fork lives in the **`srt` git submodule** and is passed to the build as a
named build context. Clone with submodules (or initialise them after cloning):

```sh
git clone --recurse-submodules git@github.com:OpenIRL/openirl-relay.git
# or, in an existing checkout:
git submodule update --init
```

To move the pinned fork to its latest revision:

```sh
git submodule update --remote srt
git add srt && git commit -m "chore: bump libsrt fork"
```

## Native build & tests

Unit tests run natively (no Docker): in CI on the GitHub Actions runner
(`.github/workflows/ci.yml`), locally on any Linux with the dependencies
installed (ninja, pkg-config, libssl-dev, libsodium-dev, libsqlite3-dev):

```sh
# once: build + install the fork (from the ./srt submodule)
cmake -S srt -B build/srt -G Ninja -DCMAKE_INSTALL_PREFIX=/opt/srt \
  -DENABLE_APPS=OFF -DENABLE_UNITTESTS=OFF
cmake --build build/srt -j && sudo cmake --install build/srt

# relay + tests
PKG_CONFIG_PATH=/opt/srt/lib/pkgconfig cmake -S . -B build/relay -G Ninja \
  -DRELAY_BUILD_TESTS=ON -DCMAKE_PREFIX_PATH=/opt/srt
cmake --build build/relay -j
ctest --test-dir build/relay --output-on-failure
```

Build options:

| Option | Default | Effect |
|--------|---------|--------|
| `RELAY_BUILD_TESTS` | `ON` | build `relay_tests` |
| `RELAY_WERROR` | `OFF` | warnings are errors (CI sets `ON`) |
| `RELAY_SANITIZE` | empty | `"address;undefined"` or `"thread"` |
| `RELAY_COVERAGE` | `OFF` | `--coverage` instrumentation |
| `RELAY_OFFICIAL` | `OFF` | bake the committed vendor key, forbid overrides |

## Test suite

`relay_tests` is one GoogleTest binary. Besides unit tests it contains:

- `SrtEndToEnd.*`: real libsrt callers against the SRT ingest and egress
  adapters over loopback.
- `RelayProcess.*`: starts the `relay` binary with a temporary config and
  checks exit codes, signal handling and the first-start bootstrap key.
- `PluginHost*`: loads a fixture plugin. Linux only; skipped elsewhere.

CI runs the suite in a release build, under ASan+UBSan and under TSan, then
once more shuffled and repeated:

```sh
build/relay/tests/relay_tests --gtest_shuffle --gtest_repeat=3 --gtest_brief=1
```

## Build the image

```sh
docker compose build                   # -> ghcr.io/openirl/openirl-relay:dev
```

The fork reaches the build as a named context (`additional_contexts: srt=./srt`),
so run `git submodule update --init` first. For a build outside compose:

```sh
docker build --build-context srt=./srt -t ghcr.io/openirl/openirl-relay:dev .
```

## Compose

- `docker-compose.yml` — local development: **relay only**, built from this
  checkout (fork via `additional_contexts: srt=./srt`); publishes the
  management API on `127.0.0.1:8081` (dev convenience). OpenIRL Console, the
  management UI, is developed in its own repo and pointed at that port.
- `docker-compose.prod.yml` — production: Traefik (ACME) + relay + OpenIRL Console on an
  internal network; management listener never published; configuration via
  `.env` (see the header comment in the file).

## CI & releases (GitHub Actions)

- **CI** (`ci.yml`, push/PR): builds the fork + relay natively on the runner
  and runs the GoogleTest suite as release, ASan+UBSan and TSan; a second job verifies the Alpine image still
  builds (no push).
- **Release** (`release.yml`, published GitHub release): builds the `linux/amd64`
  image natively (no QEMU), injects the release tag as the version, pushes to
  `ghcr.io/<owner>/<repo>:<version>` and `:latest`.
- Both workflows check out the `srt` submodule (`submodules: recursive`) and
  build the fork from the pinned revision.

## End-to-end smoke test

Publishes generated A/V with ffmpeg over SRT ingest, pulls from SRT egress,
checks media flow and the `/stats/{key}` contract. Requires the image from
`docker compose build`:

```sh
./scripts/e2e-srt.sh
```

## Run locally

```sh
docker compose up --build        # relay only, built from source
```

On first start the log prints the **bootstrap management API key** exactly
once. The management listener (`:8081`, `/api/v1/*` + `/health`) must stay
internal; the public listener (`:8080`) may be exposed.

## Plugins & the vendor trust root

Plugins are vendor-signed, license-gated shared libraries. The relay only loads
a plugin whose signature verifies against a **trusted vendor public key** baked
into `build_info.hpp` and whose entitlement the current lease grants.

The build bakes the committed production vendor key by default. To trust a
different (e.g. local dev) key instead, override it — this marks the build
**non-official** (`kOfficialBuild=false`, a startup warning) and is rejected
when `RELAY_OFFICIAL=ON`:

```sh
# native build
cmake -S . -B build/relay -DRELAY_VENDOR_PUBKEYS="v1:<64-hex>" …
# image build
docker build --build-arg RELAY_VENDOR_PUBKEYS="v1:<64-hex>" …   # ';'-separated for rotation
```

Official release images are built with `RELAY_OFFICIAL=ON`, which bakes the
committed key and forbids any override. The plugin-host pipeline itself (sign →
encrypt → entitlement gate → decrypt → verify → load) is covered by
`tests/test_plugin_host.cpp`, which needs no key material or services.

## Management routes: built-in vs. plugin

Two disjoint path spaces share the management listener:

| Space | Owner | Mounted |
|-------|-------|---------|
| `/api/v1/system`, `/license`, `/streams…`, `/keys…` | `AdminController` | before the listener starts |
| `/api/v1/plugins/<plugin name>/…` | plugins, via `api::PluginRouter` | namespace before start, routes at plugin load / reload |

Rules (enforced in `src/api/plugin_routes.cpp`, covered by `tests/test_http.cpp`):

- A plugin passes `register_api_route` a pattern **relative** to its namespace
  (`/streams/:stream_id`); the host prefixes `/api/v1/plugins/<plugin name>`,
  the manifest id without `openirl.` and, for feature plugins, without
  `feature.` (`openirl.feature.kick` → `/api/v1/plugins/kick/…`,
  `openirl.ingest.rtmp` → `/api/v1/plugins/ingest.rtmp/…`). An absolute path is
  refused and fails the plugin's `init`; so does a name another plugin owns.
- **Never add a built-in route under `/api/v1/plugins/`**, and never route
  anything *below* `/api/v1/streams/<id>`: that route captures greedily, so
  every path below it answers the same `not_found`. Built-in routes address a
  stream by its id, never by a key: keys are credentials and stay out of
  paths and access logs.
- A stream is addressed by its id (`:stream_id`), never by its key. The host
  resolves the id, adds `ingest_key` to the route's params and answers an
  unknown id with 404 itself; a pattern that captures `ingest_key` is refused.
- Do not add routes to the httplib table after `HttpServer::start()`; it is
  not safe to modify while serving. That is what the `PluginRouter` is for.

## Notes

- **Threading:** each media connection runs a dedicated service thread (ingest
  read loop / egress drain loop). An epoll worker model is a planned
  optimisation once profiling justifies it; `server.worker_threads` is parsed
  and reserved for it.
- **SIGHUP** re-scans plugins and re-applies the current lease; listener/port
  changes still need a restart.
