#!/usr/bin/env bash
# Tests `relay.sh migrate` against an srtla-receiver (SLS) database. Needs sqlite3.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT

# shellcheck source=../relay.sh
source "$ROOT/relay.sh"

# Old database: the SLS schema of srtla-receiver.
sqlite3 "$T/streams.db" <<'SQL'
CREATE TABLE stream_ids (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    publisher TEXT NOT NULL,
    player TEXT NOT NULL UNIQUE,
    description TEXT,
    created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
    updated_at DATETIME DEFAULT CURRENT_TIMESTAMP,
    UNIQUE(publisher, player)
);
CREATE TABLE api_keys (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    key_hash TEXT UNIQUE NOT NULL,
    name TEXT NOT NULL,
    permissions TEXT NOT NULL,
    created_at DATETIME DEFAULT CURRENT_TIMESTAMP,
    last_used DATETIME,
    active BOOLEAN DEFAULT 1
);
INSERT INTO stream_ids (publisher, player, description, created_at) VALUES
  ('live_alice', 'play_alice', 'Alice', '2025-06-01 10:00:00'),
  ('live_alice', 'play_alice_2', 'Alice', '2025-06-02 11:00:00'),
  ('live_bob', 'play_bob', NULL, '2025-07-01 12:00:00'),
  ('live bad', 'play_bad', 'space in key', '2025-07-01 12:00:00'),
  ('live_taken', 'play_taken', 'publisher already in relay', '2025-07-01 12:00:00'),
  ('live_carol', 'play_used', 'player already in relay', '2025-07-01 12:00:00'),
  ('live_carol', 'play_carol', 'Carol', '2025-07-01 12:00:00');
INSERT INTO api_keys (key_hash, name, permissions) VALUES ('00', 'admin', 'admin');
SQL

# New database: the relay's schema, taken from the source. The columns of
# stream_mappings and egress_keys are constants (the id upgrade reuses them).
SRC="$ROOT/src/ids/sqlite_storage.cpp"
columns() {  # columns <constant>: the column list of a table, "( ... );"
    sed -n "/$1 = R\"sql(/,/)sql\";/p" "$SRC" | sed -e '1s/.*R"sql(//' -e '$s/)sql";//'
}
{
    echo "CREATE TABLE IF NOT EXISTS stream_mappings $(columns kStreamMappingsColumns)"
    echo "CREATE TABLE IF NOT EXISTS egress_keys $(columns kEgressKeysColumns)"
    sed -n '/^CREATE TABLE IF NOT EXISTS api_keys/,/^)sql"/p' "$SRC" | sed '$d'
} | sqlite3 "$T/relay.db"
for table in stream_mappings egress_keys api_keys; do
    [ "$(sqlite3 "$T/relay.db" "SELECT count(*) FROM sqlite_master WHERE name = '$table'")" = 1 ] \
        || { echo "FAIL schema: $table not found in $SRC"; exit 1; }
done
sqlite3 "$T/relay.db" <<'SQL'
INSERT INTO stream_mappings (ingest_key, name, created_at) VALUES ('live_taken', 'existing', '2026-01-01T00:00:00Z');
INSERT INTO egress_keys (mapping_id, egress_key, created_at) VALUES (1, 'play_used', '2026-01-01T00:00:00Z');
SQL

out=$(migrate_sql | sed "s|/tmp/old/streams.db|$T/streams.db|" | sqlite3 "$T/relay.db")
printf '%s\n' "$out"

fail=0
check() {  # check <description> <expected> <sql>
    local got; got=$(sqlite3 "$T/relay.db" "$3")
    if [ "$got" = "$2" ]; then echo "ok   $1"; else echo "FAIL $1: expected '$2', got '$got'"; fail=1; fi
}
check "streams"            "live_alice|Alice|2025-06-01T10:00:00Z
live_bob||2025-07-01T12:00:00Z
live_carol|Carol|2025-07-01T12:00:00Z
live_taken|existing|2026-01-01T00:00:00Z" \
      "SELECT ingest_key, name, created_at FROM stream_mappings ORDER BY ingest_key"
check "players"            "live_alice|play_alice
live_alice|play_alice_2
live_bob|play_bob
live_carol|play_carol
live_taken|play_used" \
      "SELECT m.ingest_key, e.egress_key FROM egress_keys e JOIN stream_mappings m ON m.id = e.mapping_id ORDER BY e.egress_key"
check "no api keys"        "0" "SELECT count(*) FROM api_keys"
for line in "streams 3 players 4" "skipped live bad (invalid key)" "skipped live_taken (already in use)" "skipped play_used (already in use)"; do
    if grep -qxF "$line" <<<"$out"; then echo "ok   output: $line"; else echo "FAIL output: $line"; fail=1; fi
done

# A second run changes nothing.
migrate_sql | sed "s|/tmp/old/streams.db|$T/streams.db|" | sqlite3 "$T/relay.db" >/dev/null
check "idempotent"         "4|5" "SELECT (SELECT count(*) FROM stream_mappings) || '|' || (SELECT count(*) FROM egress_keys)"
exit $fail
