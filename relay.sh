#!/usr/bin/env bash
# OpenIRL Relay — production installer / runtime manager.
#
#   curl -Lso relay.sh https://raw.githubusercontent.com/OpenIRL/openirl-relay/refs/heads/main/relay.sh
#   chmod 700 relay.sh && ./relay.sh install
set -euo pipefail

COMPOSE_FILE="docker-compose.prod.yml"
ENV_FILE=".env.prod"
COMPOSE_URL="https://raw.githubusercontent.com/OpenIRL/openirl-relay/refs/heads/main/${COMPOSE_FILE}"
BCRYPT_IMAGE="httpd:alpine"
DEFAULT_UI_PORT=7443

if [ -t 1 ]; then
    R=$'\e[31m'; G=$'\e[32m'; Y=$'\e[33m'; B=$'\e[1m'; N=$'\e[0m'
else
    R=""; G=""; Y=""; B=""; N=""
fi
info() { printf '%s\n' "$*"; }
ok()   { printf '%s\n' "${G}$*${N}"; }
warn() { printf '%s\n' "${Y}$*${N}" >&2; }
die()  { printf '%s\n' "${R}$*${N}" >&2; exit 1; }

# --- docker ------------------------------------------------------------------

DC=""
detect_compose() {
    docker info >/dev/null 2>&1 || die "Docker is not running (or this user lacks access — try: sudo usermod -aG docker $USER, then re-login)."
    if docker compose version >/dev/null 2>&1; then DC="docker compose"
    elif command -v docker-compose >/dev/null 2>&1; then DC="docker-compose"
    else die "Docker Compose not found. Install it: https://docs.docker.com/compose/install/"
    fi
}

dc() { $DC -f "$COMPOSE_FILE" --env-file "$ENV_FILE" "$@"; }

# --- helpers -----------------------------------------------------------------

public_ip() {
    local ip
    for url in https://api.ipify.org https://ifconfig.me/ip https://icanhazip.com; do
        ip=$(curl -4 -fsS --max-time 5 "$url" 2>/dev/null | tr -d '[:space:]') || continue
        [[ $ip =~ ^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$ ]] && { printf '%s' "$ip"; return 0; }
    done
    return 1
}

# 203.0.113.7 -> 203-0-113-7.sslip.io
sslip_host() { printf '%s.sslip.io' "${1//./-}"; }

random_hex() {
    if command -v openssl >/dev/null 2>&1; then openssl rand -hex 32
    else head -c 32 /dev/urandom | od -An -tx1 | tr -d ' \n'
    fi
}

bcrypt() {
    docker run --rm "$BCRYPT_IMAGE" htpasswd -nbBC 12 "" "$1" 2>/dev/null | cut -d: -f2 | tr -d '\r\n'
}

port_busy() {
    if command -v ss >/dev/null 2>&1; then ss -Hltn "sport = :$1" 2>/dev/null | grep -q .
    elif command -v netstat >/dev/null 2>&1; then netstat -ltn 2>/dev/null | grep -qE "[:.]$1 "
    else return 1
    fi
}

ask() {  # ask <prompt> <default> -> stdout
    local reply
    read -r -p "$1 [${2}]: " reply </dev/tty
    printf '%s' "${reply:-$2}"
}

ask_required() {
    local reply
    while :; do
        read -r -p "$1: " reply </dev/tty
        [ -n "$reply" ] && { printf '%s' "$reply"; return; }
        warn "  Required."
    done
}

fetch_compose() {
    [ -f "$COMPOSE_FILE" ] && return 0
    info "Downloading ${COMPOSE_FILE} ..."
    curl -Lfso "$COMPOSE_FILE" "$COMPOSE_URL" || die "Could not download $COMPOSE_FILE"
}

# --- install -----------------------------------------------------------------

write_env() {  # write_env <api_key>
    umask 077
    cat > "$ENV_FILE" <<EOF
# Written by relay.sh on $(date -u '+%Y-%m-%dT%H:%M:%SZ'). Secrets — keep 600.
UI_HOSTNAME=$UI_HOSTNAME
STATS_HOSTNAME=$STATS_HOSTNAME
RELAY_PUBLIC_HOST=$RELAY_PUBLIC_HOST
UI_PORT=$UI_PORT
ACME_EMAIL=$ACME_EMAIL
# single-quoted: compose interpolation would eat the \$ signs and truncate it
UI_PASSWORD_HASH='$UI_PASSWORD_HASH'
SESSION_SECRET=$SESSION_SECRET
RELAY_API_KEY=$1
EOF
    chmod 600 "$ENV_FILE"
}

# The relay prints its bootstrap key once, on a database with no keys yet.
capture_bootstrap_key() {
    local key deadline=$((SECONDS + 90))
    while [ $SECONDS -lt $deadline ]; do
        key=$(dc logs relay 2>/dev/null | grep -oE 'rk_[0-9a-f]{64}' | head -1) || true
        [ -n "$key" ] && { printf '%s' "$key"; return 0; }
        sleep 2
    done
    return 1
}

do_install() {
    detect_compose
    fetch_compose

    if [ -f "$ENV_FILE" ]; then
        local overwrite
        overwrite=$(ask "${ENV_FILE} exists. Reconfigure from scratch? (y/n)" "n")
        [[ $overwrite =~ ^[Yy] ]] || { info "Keeping existing config. Use './relay.sh start'."; exit 0; }
    fi

    printf '\n%s\n' "${B}OpenIRL Relay — setup${N}"

    # --- hostnames
    local ip="" have_domain
    have_domain=$(ask "Do you have your own domain pointing at this server? (y/n)" "n")
    if [[ $have_domain =~ ^[Yy] ]]; then
        UI_HOSTNAME=$(ask_required "  Hostname for OpenIRL Console (e.g. console.example.com)")
        STATS_HOSTNAME=$(ask_required "  Hostname for public stats (e.g. stats.example.com)")
        RELAY_PUBLIC_HOST=$(ask "  Host advertised in SRT/SRTLA URLs" "$STATS_HOSTNAME")
    else
        info "  Detecting public IP ..."
        ip=$(public_ip) || ip=$(ask_required "  Could not detect it. Enter this server's public IPv4")
        UI_HOSTNAME=$(sslip_host "$ip")
        STATS_HOSTNAME=$UI_HOSTNAME
        # raw IP: media must not depend on sslip.io resolving mid-stream
        RELAY_PUBLIC_HOST=$ip
        ok "  Using ${UI_HOSTNAME} (sslip.io resolves it to ${ip}, so Let's Encrypt can certify it)."
    fi

    # --- ports
    UI_PORT=$(ask "Port for OpenIRL Console (not 443 — that serves public stats)" "$DEFAULT_UI_PORT")
    for p in 80 443 "$UI_PORT"; do
        port_busy "$p" && warn "  Warning: port $p is already in use — the stack will fail to bind it."
    done

    # --- acme
    ACME_EMAIL=$(ask_required "E-mail for Let's Encrypt expiry notices")

    # --- ui password
    local pw pw2
    while :; do
        read -rs -p "Password for OpenIRL Console: " pw </dev/tty; echo
        read -rs -p "Repeat password: " pw2 </dev/tty; echo
        [ -z "$pw" ] && { warn "  Must not be empty."; continue; }
        [ "$pw" != "$pw2" ] && { warn "  Does not match."; continue; }
        [ ${#pw} -lt 8 ] && warn "  Note: shorter than 8 characters."
        break
    done
    info "Hashing password ..."
    UI_PASSWORD_HASH=$(bcrypt "$pw")
    [[ $UI_PASSWORD_HASH == \$2* ]] || die "bcrypt hashing failed (could not run $BCRYPT_IMAGE)."
    unset pw pw2

    SESSION_SECRET=$(random_hex)

    # --- first start: relay alone, to read its bootstrap key
    write_env "pending"
    info "Starting the relay to obtain its management API key ..."
    dc up -d relay
    local api_key
    if api_key=$(capture_bootstrap_key); then
        ok "  Got the bootstrap key."
    else
        warn "  No bootstrap key in the logs — this database already had one."
        api_key=$(ask_required "  Paste an existing management API key (rk_...)")
    fi
    write_env "$api_key"

    info "Starting the full stack ..."
    dc up -d
    print_summary
}

print_summary() {
    # shellcheck disable=SC1090
    set -a; . "./$ENV_FILE"; set +a
    cat <<EOF

$(ok "Relay is up.")

  ${B}OpenIRL Console${N} https://${UI_HOSTNAME}:${UI_PORT}
  ${B}Public stats${N}    https://${STATS_HOSTNAME}/stats/<play-key>

Open Console and log in with the password you chose. Certificates are issued on
first request — give it a few seconds. Create an ingest there; it shows the
publish and play URLs for every enabled protocol.

Ports that must be open in your firewall:
  80/tcp   Let's Encrypt challenge (required, or certificates fail)
  443/tcp  public stats
  ${UI_PORT}/tcp  OpenIRL Console
  5000/udp SRTLA ingest    4000/udp SRT ingest    4001/udp SRT egress
Only with a license that includes them:
  1968/udp RIST ingest     1935/tcp RTMP ingest   1936/tcp RTMP egress

Secrets live in ${ENV_FILE} (mode 600). Back it up.
EOF
}

# --- migration from srtla-receiver -------------------------------------------

# SQL run against relay.db with the old SLS database attached as "old". Keys the
# relay would reject or that are already taken are skipped and listed.
migrate_sql() {
    cat <<'SQL'
.bail on
.mode list
ATTACH '/tmp/old/streams.db' AS old;
BEGIN IMMEDIATE;
CREATE TEMP TABLE taken AS
  SELECT ingest_key AS k FROM stream_mappings UNION SELECT egress_key FROM egress_keys;
CREATE TEMP TABLE src AS
  SELECT publisher, player, COALESCE(description, '') AS description,
         COALESCE(strftime('%Y-%m-%dT%H:%M:%SZ', created_at), strftime('%Y-%m-%dT%H:%M:%SZ', 'now')) AS created_at
  FROM old.stream_ids;
CREATE TEMP TABLE skipped (key TEXT, reason TEXT);
INSERT INTO skipped
  SELECT DISTINCT publisher, 'invalid key' FROM src
  WHERE length(publisher) NOT BETWEEN 1 AND 512 OR publisher GLOB '*[^A-Za-z0-9._/-]*';
INSERT INTO skipped
  SELECT DISTINCT publisher, 'already in use' FROM src
  WHERE publisher IN (SELECT k FROM taken) AND publisher NOT IN (SELECT key FROM skipped);
INSERT INTO skipped
  SELECT DISTINCT publisher, 'also used as a player key' FROM src
  WHERE publisher IN (SELECT player FROM src) AND publisher NOT IN (SELECT key FROM skipped);
DELETE FROM src WHERE publisher IN (SELECT key FROM skipped);
INSERT INTO skipped
  SELECT player, 'invalid key' FROM src
  WHERE length(player) NOT BETWEEN 1 AND 512 OR player GLOB '*[^A-Za-z0-9._/-]*';
INSERT INTO skipped
  SELECT player, 'already in use' FROM src
  WHERE player IN (SELECT k FROM taken) AND player NOT IN (SELECT key FROM skipped);
DELETE FROM src WHERE player IN (SELECT key FROM skipped);
INSERT INTO stream_mappings (ingest_key, name, created_at)
  SELECT publisher, MAX(description), MIN(created_at) FROM src GROUP BY publisher;
INSERT INTO egress_keys (mapping_id, egress_key, created_at)
  SELECT m.id, s.player, s.created_at FROM src s JOIN stream_mappings m ON m.ingest_key = s.publisher;
COMMIT;
SELECT 'streams ' || count(DISTINCT publisher) || ' players ' || count(*) FROM src;
SELECT 'skipped ' || key || ' (' || reason || ')' FROM skipped;
SQL
}

do_migrate() {
    local old="${1:-}"
    [ -n "$old" ] || die "Usage: ./relay.sh migrate <path to the old streams.db>"
    [ -f "$old" ] || die "$old not found. The srtla-receiver stack keeps it in its data directory (./data/streams.db)."
    require_installed
    docker inspect openirl-relay >/dev/null 2>&1 || die "The relay container does not exist yet. Run './relay.sh start' once first."

    local dir name stamp out
    dir=$(cd "$(dirname "$old")" && pwd)
    name=$(basename "$old")
    stamp=$(date +%Y%m%d-%H%M%S)

    info "Stopping the relay..."
    dc stop relay >/dev/null
    out=$(migrate_sql | docker run --rm -i --volumes-from openirl-relay -v "$dir:/old:ro" \
            -e NAME="$name" -e STAMP="$stamp" alpine:3 sh -euc '
        apk add -q --no-cache sqlite >/dev/null
        test -f /var/lib/relay/relay.db || { echo "relay.db not found: start the relay once first" >&2; exit 1; }
        mkdir -p /tmp/old
        for suf in "" -wal -shm; do
            if [ -f "/old/$NAME$suf" ]; then cp "/old/$NAME$suf" "/tmp/old/streams.db$suf"; fi
        done
        cp /var/lib/relay/relay.db "/var/lib/relay/relay.db.before-migration-$STAMP"
        sqlite3 /var/lib/relay/relay.db
    ') || { dc start relay >/dev/null; die "Migration failed; nothing was changed."; }
    dc start relay >/dev/null

    printf '%s\n' "$out" | sed 's/^/  /'
    ok "Migrated. Backup of the previous database: relay.db.before-migration-$stamp (in the relay-data volume)."
    warn "API keys are not migrated: create new ones in OpenIRL Console."
}

# --- runtime -----------------------------------------------------------------

require_installed() {
    detect_compose
    [ -f "$COMPOSE_FILE" ] || die "$COMPOSE_FILE not found. Run './relay.sh install' first."
    [ -f "$ENV_FILE" ] || die "$ENV_FILE not found. Run './relay.sh install' first."
}

usage() {
    cat <<EOF
OpenIRL Relay

  ./relay.sh install    interactive setup, writes ${ENV_FILE} and starts the stack
  ./relay.sh start      start
  ./relay.sh stop       stop
  ./relay.sh restart    restart
  ./relay.sh status     container status and configured endpoints
  ./relay.sh logs [svc] follow logs (relay | ui | traefik)
  ./relay.sh update     pull newer images and recreate
  ./relay.sh migrate <streams.db>
                        import stream IDs from an srtla-receiver installation
EOF
}

[ "${BASH_SOURCE[0]}" = "$0" ] || return 0

case "${1:-}" in
    install)  do_install ;;
    start)    require_installed; dc up -d; print_summary ;;
    stop)     require_installed; dc down ;;
    restart)  require_installed; dc restart ;;
    status)   require_installed; dc ps; print_summary ;;
    logs)     require_installed; dc logs -f --tail 100 ${2:+"$2"} ;;
    update)   require_installed; dc pull; dc up -d; ok "Updated." ;;
    migrate)  do_migrate "${2:-}" ;;
    ""|-h|--help|help) usage ;;
    *)        usage; exit 1 ;;
esac
