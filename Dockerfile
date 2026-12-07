# syntax=docker/dockerfile:1.7
# Multi-stage build, Alpine-based. Tests are NOT part of the
# image build — they run natively in CI (.github/workflows/ci.yml).
#
# The patched libsrt fork is supplied as a NAMED BUILD CONTEXT, sourced from
# the ./srt git submodule:
#
#   git submodule update --init
#   docker build --build-context srt=./srt -t openirl-relay .

ARG RELAY_VERSION=2.1.0

# ---------------------------------------------------------------------------
# 1. Builder: patched libsrt fork, then relay
# ---------------------------------------------------------------------------
FROM alpine:3.22 AS builder
RUN apk add --no-cache \
      build-base cmake ninja pkgconf git ca-certificates linux-headers \
      openssl-dev libsodium-dev sqlite-dev

# --- patched libsrt (SRT + SRTLA demux) ---
COPY --from=srt . /src/srt
RUN cmake -S /src/srt -B /build/srt -G Ninja \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_INSTALL_PREFIX=/opt/srt \
      -DENABLE_APPS=OFF -DENABLE_UNITTESTS=OFF \
 && cmake --build /build/srt -j 2 \
 && cmake --install /build/srt

# --- relay ---
ARG RELAY_VERSION
# Override the committed vendor trust root (dev/test only).
ARG RELAY_VENDOR_PUBKEYS=""
# Override the committed activation endpoint (dev/test only).
ARG RELAY_ACTIVATION_URL=""
# Official build: forbid the overrides (set by release.yml).
ARG RELAY_OFFICIAL=OFF
COPY . /src/relay
RUN PKG_CONFIG_PATH=/opt/srt/lib/pkgconfig:/opt/srt/lib64/pkgconfig \
    cmake -S /src/relay -B /build/relay -G Ninja \
      -DCMAKE_BUILD_TYPE=Release \
      -DRELAY_VERSION=${RELAY_VERSION} \
      -DRELAY_VENDOR_PUBKEYS="${RELAY_VENDOR_PUBKEYS}" \
      -DRELAY_ACTIVATION_URL="${RELAY_ACTIVATION_URL}" \
      -DRELAY_OFFICIAL=${RELAY_OFFICIAL} \
      -DRELAY_WERROR=ON \
      -DRELAY_BUILD_TESTS=OFF \
      -DCMAKE_PREFIX_PATH=/opt/srt \
      -DCMAKE_INSTALL_PREFIX=/opt/relay \
 && cmake --build /build/relay -j 2 \
 && cmake --install /build/relay

# License files of the code built into the binary.
RUN d=/licenses \
 && mkdir -p $d/libsrt $d/spdlog $d/fmt $d/nlohmann-json $d/tomlplusplus $d/cpp-httplib \
 && cp /src/srt/LICENSE /src/srt/LICENSING.md $d/libsrt/ \
 && cp /build/relay/_deps/spdlog-src/LICENSE $d/spdlog/ \
 && cp /build/relay/_deps/spdlog-src/include/spdlog/fmt/bundled/fmt.license.rst $d/fmt/ \
 && cp /build/relay/_deps/nlohmann_json-src/LICENSE.MIT $d/nlohmann-json/ \
 && cp /build/relay/_deps/tomlplusplus-src/LICENSE $d/tomlplusplus/ \
 && cp /build/relay/_deps/httplib-src/LICENSE $d/cpp-httplib/

# ---------------------------------------------------------------------------
# 2. Runtime: minimal Alpine image
# ---------------------------------------------------------------------------
FROM alpine:3.22 AS runtime
# Shared libs the baked plugins dlopen: FFmpeg (RTMP egress) and libcurl
# (webhooks). Plugins that need other native libraries static-link them, so
# nothing here comes from the edge/community repos. tzdata: plugins read
# /usr/share/zoneinfo for time windows in a named zone (feature-availability).
RUN apk add --no-cache libsodium sqlite-libs libssl3 libcrypto3 libstdc++ ca-certificates \
      libcurl ffmpeg-libavformat ffmpeg-libavcodec ffmpeg-libavutil tzdata \
 && mkdir -p /var/lib/relay /etc/relay /usr/lib/relay/plugins

# musl's default loader path includes /usr/local/lib — no ldconfig needed.
COPY --from=builder /opt/srt/lib*/ /usr/local/lib/
COPY --from=builder /opt/relay/bin/relay /usr/local/bin/relay
COPY relay.toml /etc/relay/relay.toml
COPY LICENSE.md LICENSING.md /usr/share/licenses/openirl-relay/
COPY LICENSES/ /usr/share/licenses/openirl-relay/LICENSES/
COPY --from=builder /licenses/ /usr/share/licenses/openirl-relay/third-party/
# Signed+encrypted plugin blobs; empty in a base build, filled by release.yml.
COPY plugins-dist/ /usr/lib/relay/plugins/
# Third-party attribution for code the plugins static-link (e.g. ingest-rist ->
# librist/mbedTLS/lz4/cJSON, all permissive). It ships next to each blob; move
# it into the licenses dir so the plugin loader only sees .enc/.sig/.desc.json.
# The `|| true` keeps base builds (no plugins) working.
RUN mkdir -p /usr/share/licenses/openirl-relay-plugins \
 && mv /usr/lib/relay/plugins/*.THIRD_PARTY_LICENSES.md \
       /usr/share/licenses/openirl-relay-plugins/ 2>/dev/null || true

# SRT/SRTLA media ports (UDP), management + public HTTP (TCP)
EXPOSE 4000/udp 4001/udp 5000/udp 8080/tcp 8081/tcp
# 8080 = public stats (exposable), 8081 = management (keep internal)

VOLUME ["/var/lib/relay"]
CMD ["relay", "-c", "/etc/relay/relay.toml"]
