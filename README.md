# OpenIRL Relay

A low-latency live media **relay**. A publisher pushes one stream in over some
transport; Relay buffers it and serves it to many consumers, optionally over a
*different* transport, at sub-second latency. No transcoding — same codec in and
out; the only adaptation is container remuxing when an egress protocol requires
it.

Every stream follows the **streamid principle**: one key authorises ingest, a
different key authorises playback.

## Features

- **Ingest:** SRT, SRTLA (bonded uplinks).
- **Egress:** SRT — a consumer connects and pulls the stream.
- Live **stats** per publisher, and per-peer for bonded ingest.
- A minimal **management API** + SQLite persistence for key mappings.
- A **signed, license-gated plugin system** for optional extensions.

## Install

You need an **x86-64** Linux server with a public IP and **Docker** installed. A
domain is optional — see below. ARM servers are not supported: the image is
`linux/amd64`, and real-time media does not survive emulation.

```sh
curl -Lso relay.sh https://raw.githubusercontent.com/OpenIRL/openirl-relay/refs/heads/main/relay.sh
chmod 700 relay.sh
./relay.sh install
```

The installer asks for a handful of things (domain or not, a password for
[OpenIRL Console](https://github.com/OpenIRL/openirl-console), the management
UI; an e-mail for Let's Encrypt), then writes `.env.prod`, fetches
[`docker-compose.prod.yml`](docker-compose.prod.yml) and starts everything. It
prints your URLs at the end.

Everything is served over HTTPS with real Let's Encrypt certificates. **Port 80
must be reachable from the internet**, otherwise certificates cannot be issued.

### No domain? That works too

If you answer "no" when asked about a domain, the installer derives a hostname
from your server's IP using [sslip.io](https://sslip.io), which resolves
`203-0-113-7.sslip.io` back to `203.0.113.7`. Let's Encrypt issues a normal
certificate for that name, so you get proper HTTPS with no DNS setup and no
browser warnings.

Note that media URLs still use the raw IP, so a stream in progress never depends
on sslip.io being reachable.

### Where things listen

OpenIRL Console is deliberately **not** on port 443 — that port serves only
the public stats endpoint. Console gets its own port:

| URL | What |
|-----|------|
| `https://<your-host>:7443` | OpenIRL Console (login required) |
| `https://<your-host>/stats/<play-key>` | public stats for one stream |

Change Console's port with `UI_PORT` in `.env.prod` if 7443 clashes with something.

## Your first stream

1. Open OpenIRL Console and log in with the password you set during install.
2. Add a stream. You get two keys: a **publish key** and a **play key**.
3. Console shows the ready-made connection URLs for both.

### Sending a stream

| Protocol | URL |
|----------|-----|
| SRTLA (bonded) | `srtla://<host>:5000?streamid=<publish-key>` |
| SRT | `srt://<host>:4000?streamid=<publish-key>` |
| RIST *(plugin)* | `rist://<host>:1968?cname=<publish-key>` |
| RTMP *(plugin)* | `rtmp://<host>/live/<publish-key>` (port 1935) |

### Receiving a stream

| Protocol | URL |
|----------|-----|
| SRT | `srt://<host>:4001?streamid=<play-key>` |
| RTMP *(plugin)* | `rtmp://<host>:1936/<play-key>` |

Give the publish key only to whoever sends the stream, and the play key to
whoever plays it. They are not interchangeable.

## Stats and NOALBS

Each stream exposes a read-only stats endpoint, addressed by its **play key**:

```
https://<your-host>/stats/<play-key>
```

While a publisher is connected over a single link:

```json
{
  "status": "ok",
  "publisher": {
    "dropped_pkts": 30,
    "rtt": 15.5,
    "buffer": 2920,
    "bitrate": 8000,
    "throughput": 8300,
    "uptime": 3600,
    "latency": 3000
  }
}
```

| Field | Unit | |
|-------|------|---|
| `dropped_pkts` | count | always present |
| `buffer` | ms | always present |
| `bitrate` | kbit/s | always present |
| `throughput` | kbit/s | always present |
| `uptime` | s | always present |
| `rtt` | ms | single link only — replaced by `peers` when bonded |
| `latency` | ms | omitted when the protocol negotiates none (e.g. RIST) |
| `quality`, `jitter` | %, ms | only when the transport measures them; `quality` is the share that arrived on the first try (SRT, SRTLA, RIST), so a weak link in a bond lowers it even when the player gets everything |
| `delivered` | % | SRT, SRTLA, RIST: the share of the last second's packets that reached the player in time, retransmissions included (not lost or dropped as too late). Absent for RTMP: TCP loses nothing, it delays |

With a **bonded** ingest (SRTLA, RIST) there is no connection-level `rtt`.
Per-link values move into `peers` instead:

```json
{
  "status": "ok",
  "publisher": {
    "dropped_pkts": 30,
    "buffer": 2920,
    "bitrate": 8000,
    "throughput": 8300,
    "uptime": 3600,
    "latency": 3000,
    "peers": [
      {"connection_id": "a3f2b1c0", "bitrate": 5000, "throughput": 5200,
       "rtt": 12.0, "jitter": 1.2, "uptime": 3600},
      {"connection_id": "b7e4d9f1", "bitrate": 3000, "throughput": 3100,
       "rtt": 28.5, "jitter": 2.4, "uptime": 3400}
    ]
  }
}
```

When nobody is streaming, the response is still `200 ok` — the `publisher` key
is simply absent (not `null`):

```json
{"status": "ok", "message": "Publisher is currently not streaming"}
```

An unknown play key gives `{"status": "error", "message": "unknown player key"}`.

For [NOALBS](https://github.com/NOALBS/nginx-obs-automatic-low-bitrate-switching)
scene switching:

```json
{
  "streamServer": {
    "type": "OpenIRL",
    "statsUrl": "https://<your-host>/stats/<play-key>"
  },
  "name": "Stream",
  "priority": 0,
  "enabled": true
}
```

Requires **NOALBS 2.14.0 or newer**. The older `SrtLiveServer` stats format
(`?legacy=1`) is not served by Relay.

## Ports

Open these in your firewall. UDP matters — media will not flow otherwise.

| Port | Protocol | Purpose | Expose? |
|------|----------|---------|---------|
| `80` | tcp | Let's Encrypt challenge, redirect to HTTPS | **yes, required** |
| `443` | tcp | public stats | yes |
| `7443` | tcp | OpenIRL Console (`UI_PORT`) | yes |
| `4000` | udp | SRT ingest | yes |
| `4001` | udp | SRT egress | yes |
| `5000` | udp | SRTLA ingest | yes |
| `1968` | udp | RIST ingest *(plugin)* | if used |
| `1935` | tcp | RTMP ingest *(plugin)* | if used |
| `1936` | tcp | RTMP egress *(plugin)* | if used |
| `8080` | tcp | public stats | not directly — reached through 443 |
| `8081` | tcp | management API + `/health` | **no** — control plane, stays internal |

In the production stack, 8080 and 8081 are never published to the host; Console
and Traefik reach them over the internal Docker network.

## Upgrading from srtla-receiver

Relay replaces the `srtla-receiver` stack (SRT Live Server, `srtla_rec` and the
management UI). Install Relay as described above, then import your stream IDs:

```sh
./relay.sh migrate /path/to/srtla-receiver/data/streams.db
```

The command stops the relay, backs up its database, copies every publisher and
player key and starts the relay again. Keys that Relay does not accept or that
already exist are skipped and listed. Encoders and players keep their keys.

What changes:

- **API keys are not migrated.** Create new ones in OpenIRL Console: the old
  stack sent them over plain HTTP.
- **SRT ports are swapped.** Publish on `4000` (was `4001`), play on `4001`
  (was `4000`). SRTLA stays on `5000`.
- **Stats** are served over HTTPS at `https://<your-host>/stats/<play-key>`
  instead of `http://<your-ip>:8080/stats/<play-key>`. The legacy format
  (`?legacy=1`) is gone.

Stop the old stack before installing Relay: both use the same ports.

## Managing the server

```sh
./relay.sh status          # container status and your URLs
./relay.sh logs relay      # follow logs (relay | ui | traefik; ui is Console)
./relay.sh update          # pull newer images and recreate
./relay.sh migrate <db>    # import stream IDs from srtla-receiver
./relay.sh stop            # stop
./relay.sh start           # start
```

Secrets live in `.env.prod` (mode 600): Console's password hash, the session
secret, and the management API key. Back that file up — and never commit it.

## Editions & licensing

The **base is source-available** under **PolyForm Perimeter 1.0.1**: free for
**any use, including commercial** (e.g. streaming or selling your own content),
at any scale. **Reselling Relay, or offering it as a competing relay or
relay-hosting service, is not permitted under this license and requires a
separate, paid commercial license.**

Optional extensions ship as **signed, license-gated plugins** made by OpenIRL.
Without a license, Relay runs all base features and contacts no server.

See [`LICENSING.md`](LICENSING.md) for the details, including the Elastic
License 2.0 terms of the license-enforcement files and the third-party
components.

## Extensions

Optional functions, delivered as signed, license-gated plugins:

**Transports**
- **RTMP egress** — serve the stream as RTMP to a pulling consumer
- **RIST ingest** — ingest over RIST (bonded)

**Access & control**
- **Access control** — admission rules for ingest/egress keys
- **Kick** — disconnect a live publisher without deleting its key

**Observability**
- **Webhooks** — push stream-lifecycle events to your endpoints
- **Stats history** — retain and query historical per-stream stats
- **Metering** — usage metering
- **Audit log** — record management-API actions

## Configuration

Two files, with different jobs:

- [`.env.prod`](.env.prod.example) — deployment: hostnames, ports, secrets. Written
  by `relay.sh install`; see [`.env.prod.example`](.env.prod.example) for every
  variable.
- [`relay.toml`](relay.toml) — the relay itself: listen ports, buffer sizing,
  rate limits, database path, plugin dir, logging. Uncomment the mount in
  `docker-compose.prod.yml` to override the built-in defaults.

If you change a listen port in `relay.toml`, publish the same port in the
compose file — Relay advertises its configured ports to Console, so the two must
match.

## Building & development

Relay depends on the patched **libsrt** fork (SRTLA demux lives inside it),
vendored as the **`srt` git submodule** and passed to the Docker build as a
named build context. Clone with `--recurse-submodules` (or run
`git submodule update --init` afterwards).

```sh
git clone --recurse-submodules git@github.com:OpenIRL/openirl-relay.git
cd openirl-relay
docker compose up --build
```

This builds Relay from source and publishes the management API on
`127.0.0.1:8081`. On first start the log prints a **bootstrap management API
key** exactly once:

```sh
docker compose logs relay | grep bootstrap
```

OpenIRL Console, the management UI, lives in
[its own repository](https://github.com/OpenIRL/openirl-console) and runs from
there, pointed at that port. See [`docs/DEVELOPMENT.md`](docs/DEVELOPMENT.md)
for the image/CI/release
flow and the end-to-end smoke test.

## Contributing

Bug reports and pull requests are welcome. Read [`CONTRIBUTING.md`](CONTRIBUTING.md)
first; it covers the build, the test suite and the commit format. Notable
changes are listed in [`CHANGELOG.md`](CHANGELOG.md).

## Security

Do not open a public issue for a vulnerability. See [`SECURITY.md`](SECURITY.md).

## License

Base: [PolyForm Perimeter 1.0.1](LICENSE.md). License-enforcement files:
[Elastic License 2.0](LICENSES/Elastic-2.0.txt). See
[`LICENSING.md`](LICENSING.md).
