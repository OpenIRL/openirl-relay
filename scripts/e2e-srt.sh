#!/usr/bin/env bash
# End-to-end smoke test: publish with ffmpeg to the SRT ingest
# port, pull from the SRT egress port, assert media flows and stats populate.
# Everything runs in Docker; requires the image built by `docker compose build`.
set -euo pipefail

IMAGE="${IMAGE_TAG:-ghcr.io/openirl/openirl-relay:dev}"
FFMPEG_IMAGE="${FFMPEG_IMAGE:-linuxserver/ffmpeg:latest}"
NET="relay-e2e-$$"
RELAY="relay-e2e-relay-$$"
MGMT_PORT=8081   # management listener (bearer auth, /health)
PUBLIC_PORT=8080 # public listener (/stats)

cleanup() {
  docker rm -f "$RELAY" >/dev/null 2>&1 || true
  docker network rm "$NET" >/dev/null 2>&1 || true
  rm -f /tmp/relay-e2e-config-$$.toml
}
trap cleanup EXIT

docker network create "$NET" >/dev/null

cat > /tmp/relay-e2e-config-$$.toml <<'EOF'
[server.srt]
ingest_port = 4000
egress_port = 4001
latency_min_ms = 0

[server.srtla]
enabled = true

[api]
bind = "0.0.0.0"   # e2e only — never do this in production
port = 8081

[public]
bind = "0.0.0.0"
port = 8080

[database]
path = "/tmp/relay-e2e.db"

[log]
level = "debug"
EOF

docker run -d --name "$RELAY" --network "$NET" \
  -v /tmp/relay-e2e-config-$$.toml:/etc/relay/relay.toml:ro \
  "$IMAGE" >/dev/null

sleep 2
docker logs "$RELAY" 2>&1 | grep -q "up — SRT ingest" || {
  echo "FAIL: relay did not start"; docker logs "$RELAY"; exit 1;
}

# Bootstrap API key is printed once on first start.
API_KEY=$(docker logs "$RELAY" 2>&1 | sed -n 's/.*bootstrap management API key (shown once): \(rk_[0-9a-f]*\).*/\1/p' | head -1)
[ -n "$API_KEY" ] || { echo "FAIL: no bootstrap key in logs"; exit 1; }

# Create a stream mapping via the management API.
CREATE=$(docker run --rm --network "$NET" curlimages/curl:latest \
  -s -X POST "http://$RELAY:$MGMT_PORT/api/v1/streams" \
  -H "Authorization: Bearer $API_KEY" \
  -H 'Content-Type: application/json' \
  -d '{"name":"e2e"}')
echo "created: $CREATE"
INGEST_KEY=$(echo "$CREATE" | sed -n 's/.*"ingest_key":"\([^"]*\)".*/\1/p')
EGRESS_KEY=$(echo "$CREATE" | sed -n 's/.*"egress_keys":\["\([^"]*\)".*/\1/p')
[ -n "$INGEST_KEY" ] && [ -n "$EGRESS_KEY" ] || { echo "FAIL: stream create"; exit 1; }

# Publisher: 60 s of generated A/V as MPEG-TS over SRT (1 s GOP so a
# mid-stream join sees a keyframe quickly).
PUB="relay-e2e-pub-$$"
cleanup2() { docker rm -f "$PUB" >/dev/null 2>&1 || true; cleanup; }
trap cleanup2 EXIT
docker run -d --rm --name "$PUB" --network "$NET" "$FFMPEG_IMAGE" \
  -re -f lavfi -i "testsrc2=size=640x360:rate=25" \
  -f lavfi -i "sine=frequency=440" \
  -t 60 -c:v libx264 -preset ultrafast -g 25 -b:v 800k -c:a aac \
  -f mpegts "srt://$RELAY:4000?streamid=$INGEST_KEY" >/dev/null

sleep 4

# Player: pull 3 s from egress (passthrough copy) and count the bytes.
BYTES=$(docker run --rm --network "$NET" "$FFMPEG_IMAGE" \
  -t 3 -i "srt://$RELAY:4001?streamid=$EGRESS_KEY" \
  -c copy -f mpegts - 2>/dev/null | wc -c || true)
echo "pulled bytes: $BYTES"
[ "$BYTES" -gt 10000 ] || { echo "FAIL: no media flowed"; docker logs "$RELAY"; exit 1; }

# Stats must populate on the public listener (open, no token).
STATS=$(docker run --rm --network "$NET" curlimages/curl:latest \
  -s "http://$RELAY:$PUBLIC_PORT/stats/$EGRESS_KEY")
echo "stats: $STATS"
echo "$STATS" | grep -q '"publisher"' || { echo "FAIL: stats not populated"; exit 1; }

# /health lives on the MANAGEMENT listener (auth-exempt).
HEALTH=$(docker run --rm --network "$NET" curlimages/curl:latest \
  -s "http://$RELAY:$MGMT_PORT/health")
echo "health: $HEALTH"
echo "$HEALTH" | grep -q '"ok"' || { echo "FAIL: health"; exit 1; }

# Advertised endpoints must surface in /api/v1/system.
SYSTEM=$(docker run --rm --network "$NET" curlimages/curl:latest \
  -s -H "Authorization: Bearer $API_KEY" "http://$RELAY:$MGMT_PORT/api/v1/system")
echo "$SYSTEM" | grep -q '"endpoint"' || { echo "FAIL: no endpoint info"; exit 1; }

echo "E2E OK"
