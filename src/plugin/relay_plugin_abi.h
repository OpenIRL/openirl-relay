/* relay_plugin_abi.h — the ONLY header shared with plugin authors (i.e. the
 * vendor's private plugin monorepo). Everything crossing the boundary is C:
 * opaque handles, byte buffers, ints, UTF-8 strings — never STL types.
 *
 * Ownership rule: caller owns, callee copies. Strings are
 * valid only for the duration of the call.
 */
#ifndef RELAY_PLUGIN_ABI_H
#define RELAY_PLUGIN_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RELAY_ABI_VERSION 1u

/* ---- log levels (host-owned logger) ------------------------------------- */
#define RELAY_LOG_ERROR 0
#define RELAY_LOG_WARN  1
#define RELAY_LOG_INFO  2
#define RELAY_LOG_DEBUG 3

/* ---- engine access ------------------------------------------------------ */

/* Opaque handles owned by the host. */
typedef struct RelayStream RelayStream;
typedef struct RelayConsumer RelayConsumer;
/* A plugin's own settings document (RelayHostApi::settings_open). */
typedef struct RelaySettings RelaySettings;
typedef struct RelayEventSource RelayEventSource;

/* Typed denials (mirror of core::DenyReason). */
#define RELAY_DENY_NOT_FOUND      1
#define RELAY_DENY_NOT_AUTHORIZED 2
#define RELAY_DENY_NOT_LIVE       3
#define RELAY_DENY_ALREADY_ACTIVE 4

/* ---- adapter vtables (plugin -> host registration) ----------------------
 * A protocol plugin owns its listener/socket machinery and uses the host's
 * authorize/push/consume calls for everything stream-related, so buffering,
 * stats and teardown are inherited from the engine.
 */
typedef struct RelayIngestVtable {
    /* Create an adapter instance; return an opaque self pointer or NULL. */
    void* (*create)(void);
    /* Bind listeners; 0 = ok. */
    int (*start)(void* self);
    void (*stop)(void* self);
    void (*destroy)(void* self);
} RelayIngestVtable;

typedef struct RelayEgressVtable {
    void* (*create)(void);
    int (*start)(void* self);
    void (*stop)(void* self);
    void (*destroy)(void* self);
} RelayEgressVtable;

/* Alternative authorization/registry backend. While one is
 * registered the local stream-id CRUD is disabled. */
typedef struct RelayAuthorizerVtable {
    void* (*create)(void);
    void (*destroy)(void* self);
    /* 0 = allowed (ingest_key_out receives the canonical stream identity,
     * NUL-terminated, buffer of ingest_key_cap bytes); otherwise a
     * RELAY_DENY_* code. */
    int (*authorize_ingest)(void* self, const char* key, char* ingest_key_out,
                            size_t ingest_key_cap);
    int (*authorize_egress)(void* self, const char* key, char* ingest_key_out,
                            size_t ingest_key_cap);
    /* Cache invalidation hooks; may be NULL. */
    void (*on_stream_started)(void* self, const char* ingest_key);
    void (*on_stream_stopped)(void* self, const char* ingest_key);
} RelayAuthorizerVtable;

/* ---- feature-plugin hooks -------------------------------------
 * Observers and management API routes let the openirl.feature.* plugins
 * add capability without touching base internals. Registered in init().
 */

/* A ~1 s stats sample for one live stream (mirrors core::PublisherStats).
 * `peers_json` is a JSON array string for bonded ingest, or NULL for a single
 * path: one object per link, the `peers` shape of /stats/{key},
 *   {"connection_id":"a3f2b1c0","bitrate":5000,"throughput":5200,
 *    "rtt":38.5,"jitter":1.2,"uptime":120}
 * where a number the transport does not measure is omitted (never 0).
 * Strings valid only for the call. */
typedef struct RelayStatsSample {
    const char* ingest_key;
    int64_t stream_id;        /* 0 when a remote authorizer owns the streams */
    uint32_t bitrate_kbps;    /* usable payload (group total when bonded) */
    uint32_t throughput_kbps; /* incl. retransmits */
    double rtt_ms;            /* <0 when bonded (per-peer in peers_json) */
    uint64_t dropped_pkts;
    uint64_t uptime_s;
    int consumer_count;       /* current players on this stream */
    const char* peers_json;   /* JSON array or NULL */
} RelayStatsSample;

/* Something that happened in the Relay, handed to every observer in the order
 * it happened. Strings valid only for the call.
 *
 *   type           data_json                      when
 *   stream.created {"name"}                       a stream was created (API)
 *   stream.updated {"name"}                       its name or keys changed (API)
 *   stream.deleted {"name"}                       it was deleted (API); its id is
 *                                                 never handed out again, so a
 *                                                 plugin drops what it keeps for it
 *   stream.online  {}                             a publisher attached
 *   stream.offline {"reason":"disconnected"|"kicked"}
 *                                                 the publisher left or was dropped
 *   connection.accepted {"direction","remote_addr"}
 *                                                 a publisher ("ingest") or player
 *                                                 ("egress") got in; for a
 *                                                 publisher before stream.online
 *   connection.refused {"direction","reason","remote_addr"}
 *                                                 an attempt was refused; reason:
 *                                                 unknown_key, denied (an
 *                                                 admission filter), busy,
 *                                                 not_live, malformed, latency,
 *                                                 limit (a player limit).
 *                                                 stream_id 0 for an unknown key
 *   apikey.created {"id","name"}                  a management API key was made
 *   apikey.deleted {"id"}                         ... and revoked
 *   plugin.settings.updated {"plugin"}            a plugin stored its settings
 *   plugin.settings.deleted {"plugin"}            ... or deleted them
 *   <plugin>.<type>         the plugin's own      a plugin said what it changed
 *                                                 (emit_event), e.g.
 *                                                 access_control.rule.created
 *
 * stream.updated also carries "changes": {"name":{"from","to"}} when it was
 * renamed and {"egress_keys":{"added","removed"}} (counts) when its player
 * keys changed; {} when nothing did.
 *
 * connection.refused reaches observers through a bounded queue on a thread of
 * its own (a client can cause it at will): it may overtake or trail other
 * events, and under a flood of attempts some are dropped. remote_addr is the
 * client's IP alone, "" when the adapter supplied none.
 *
 * New types and new data fields may appear in later releases without an ABI
 * change: ignore what you do not know. data_json never holds a key or another
 * plugin's settings. */
typedef struct RelayEvent {
    const char* type;
    /* Who caused it: the management API key whose request it came from, as
     * "<key name> (#<key id>)" (a stream change, a kick, a plugin's change
     * through its routes); "" for the Relay itself (a publisher connecting or
     * leaving). Plain text for people to read. */
    const char* actor;
    /* The stream it concerns; 0 for none, or when a remote authorizer owns the
     * streams (then only ingest_key names it). */
    int64_t stream_id;
    /* That stream's ingest key, "" for none. Use it to match stats samples;
     * it is a credential, so never pass it on (webhook payloads, logs or pages
     * others read): name the stream by its id. */
    const char* ingest_key;
    /* The type's own fields as a JSON object; "{}" when it has none. */
    const char* data_json;
} RelayEvent;

/* Passive observer (feature-audit-log, -metering, -webhooks, -stats-history,
 * -access-control). Every callback may be NULL. The host owns the calling
 * thread; keep callbacks prompt and never block on network I/O without a
 * timeout. */
typedef struct RelayObserverVtable {
    void* (*create)(void);
    void (*destroy)(void* self);
    /* Every event (see RelayEvent), synchronously, in order. */
    void (*on_event)(void* self, const RelayEvent* event);
    /* Periodic sample for every live stream (~1 s cadence). */
    void (*on_stats_sample)(void* self, const RelayStatsSample* sample);
} RelayObserverVtable;

/* One management-API request handed to a plugin route. Strings/buffers are
 * valid only for the duration of handle(). `params_json` carries the pattern's
 * captured path params as a JSON object (e.g. {"ingest_key":"cam1"}; a
 * ":name+" capture keeps its slashes: {"ingest_key":"publish/live/cam1"}). */
typedef struct RelayApiRequest {
    const char* method;      /* "GET", "POST", ... */
    const char* path;        /* concrete request path */
    const char* query;       /* raw query string, "" when none */
    const char* params_json; /* captured path params as a JSON object */
    const char* body;        /* request body ("" when none) */
    size_t body_len;
} RelayApiRequest;

/* The plugin calls this exactly once from handle() to emit its response; the
 * host copies the body (caller-owns rule). */
typedef void (*relay_api_respond_fn)(void* resp_token, int status,
                                     const char* content_type, const char* body,
                                     size_t body_len);

typedef struct RelayApiRouteVtable {
    void* (*create)(void);
    void (*destroy)(void* self);
    void (*handle)(void* self, const RelayApiRequest* req,
                   relay_api_respond_fn respond, void* resp_token);
} RelayApiRouteVtable;

/* Admission filter (feature-access-control): consulted at the adapter
 * admission point once the key is resolved and BEFORE a Stream is opened or a
 * player attached, so a denied origin never gets in. Once per connection
 * attempt, unknown keys included: SRT and SRTLA ask in the handshake, before
 * the connection exists. `direction` is "ingest"
 * or "egress"; `key` is the key the client presented; `ingest_key` is the
 * stream it resolves to (the ingest key itself for a publisher, the mapped
 * stream for a player key; "" when the key is unknown); `stream_id` is that stream's id
 * (the one /api/v1/streams/{id} and the :stream_id routes take), 0 when the
 * key is unknown or a remote authorizer owns the streams; `player_key_id` is
 * the id of the player key a player presented (as in the stream's
 * "player_keys"), 0 for a publisher, an unknown key or a remote authorizer;
 * `remote_addr` is the
 * peer IP alone, IPv4 dotted or IPv6 text without a port ("" if the adapter
 * did not supply one — see authorize_ingest_from / authorize_egress_from).
 * Return 0 to allow, non-zero to deny (fail closed). Filters run in
 * registration order; the first deny wins. A denied client is answered
 * RELAY_DENY_NOT_AUTHORIZED whether its key exists or not. */
typedef struct RelayAdmissionVtable {
    void* (*create)(void);
    void (*destroy)(void* self);
    int (*admit)(void* self, const char* direction, const char* key, const char* ingest_key,
                 int64_t stream_id, int64_t player_key_id, const char* remote_addr);
} RelayAdmissionVtable;

/* ---- publisher stats (plugin -> host) -----------------------------------
 * A ~1 s sample from an ingest plugin, mirroring core::PublisherStats field
 * for field: same names, same units (kbps, ms).
 */

/* One bonded link (SRTLA / multipath RIST). Every number omits its field when
 * negative: a transport that cannot measure one (librist reports no per-link
 * payload rate or jitter) leaves it out rather than reporting a 0. */
typedef struct RelayPublisherPeerStats {
    const char* connection_id; /* stable per link, 8-hex, anonymized */
    int64_t bitrate_kbps;      /* usable payload, this link */
    int64_t throughput_kbps;   /* incl. retransmits, this link */
    double rtt_ms;
    double jitter_ms;
    int64_t uptime_s;
} RelayPublisherPeerStats;

typedef struct RelayPublisherStats {
    uint64_t dropped_pkts;
    double rtt_ms;            /* <0 omits it (bonded: the peers carry theirs) */
    int64_t buffer_ms;
    uint32_t bitrate_kbps;    /* usable payload (group total when bonded) */
    uint32_t throughput_kbps; /* incl. retransmits */
    uint64_t uptime_s;
    int64_t latency_ms;       /* <0 omits it (protocol negotiates none) */
    double quality;           /* link quality in %: the share that arrived on the
                                 first try, retransmissions not counted; <0 omits it */
    double jitter_ms;         /* connection-level; <0 omits it */
    const RelayPublisherPeerStats* peers; /* NULL unless bonded */
    size_t peer_count;
    /* Delivered share in %: of the packets due in this interval, those that
     * reached the player in time, retransmissions included (not lost or
     * dropped as too late). <0 omits it. A plugin that measures neither must
     * set this and `quality` to -1: a zeroed struct reports 0 %. */
    double delivered;
} RelayPublisherStats;

/* ---- advertised endpoint (plugin -> host) -------------------------------
 * What clients connect to, served through GET /api/v1/system so the
 * UI builds connection URLs without knowing any protocol. `url_template`
 * carries the protocol's key carrier; the UI fills in {host}, {port} and
 * {key}. Example: "rtmp://{host}:{port}/live/{key}".
 */
typedef struct RelayEndpoint {
    const char* protocol_id;  /* as registered, e.g. "rtmp" */
    const char* direction;    /* "ingest" | "egress" */
    int port;                 /* bound listen port, 1..65535 */
    const char* url_template; /* must contain {key} */
    const char* description;  /* one line for the UI, or NULL */
} RelayEndpoint;

/* ---- host API (host -> plugin, handed to init) -------------------------- */
typedef struct RelayHostApi {
    uint32_t abi_version;

    /* logging (host owns the logger) */
    void (*log)(int level, const char* component, const char* msg);

    /* read-only config access ("server.srt.ingest_port" style dotted keys);
     * returns NULL when unknown. The string is valid until the next call on
     * the same thread. */
    const char* (*config_get)(const char* key);

    /* adapter registration */
    int (*register_ingest)(const char* protocol_id, const RelayIngestVtable* vt);
    int (*register_egress)(const char* protocol_id, const RelayEgressVtable* vt);
    int (*register_authorizer)(const RelayAuthorizerVtable* vt);

    /* controlled engine access (C shims over the stream registry):
     * publisher path */
    int (*authorize_ingest)(const char* key, const char* description, RelayStream** out);
    /* Only for handles from authorize_ingest; -1 otherwise or once kicked. */
    int (*stream_push)(RelayStream* stream, const uint8_t* data, size_t len);
    void (*stream_release)(RelayStream* stream); /* publisher disconnect */
    /* Publisher stats for a stream held via authorize_ingest; without it
     * /stats/{key} reports the publisher as offline. Copied during the call. */
    void (*stream_update_stats)(RelayStream* stream, const RelayPublisherStats* stats);

    /* consumer path */
    int (*authorize_egress)(const char* key, RelayStream** out);
    RelayConsumer* (*consumer_open)(RelayStream* stream);
    /* >0: bytes copied into buf; 0: timeout; <0: stream ended. */
    int (*consumer_next)(RelayConsumer* consumer, uint8_t* buf, size_t cap, int timeout_ms);
    void (*consumer_close)(RelayConsumer* consumer);

    /* feature-plugin hooks. 0 = ok, non-zero = registration failed. */
    int (*register_observer)(const RelayObserverVtable* vt);
    /* Mount a route on the MANAGEMENT listener (bearer-authed like every
     * /api/v1 route) inside the plugin's own namespace. The host serves it at
     *   /api/v1/plugins/<plugin name><path_pattern>
     * where <plugin name> is the manifest id without "openirl." and, for a
     * feature plugin, without "feature." (openirl.feature.kick -> kick,
     * openirl.ingest.rtmp -> ingest.rtmp). `path_pattern` is therefore
     * RELATIVE ("/entries", never "/api/v1/..."): a plugin can neither shadow
     * a built-in route nor be shadowed by one. Only valid during init().
     * `method` is GET, POST, PUT, PATCH or DELETE. Pattern segments:
     *   literal     [A-Za-z0-9._~-]+
     *   :name       exactly one path segment
     *   :name+      the rest of the path, '/' included; last segment only
     *   :stream_id  a stream by its id ("/streams/:stream_id")
     * Captures land in RelayApiRequest.params_json. A stream is addressed by
     * its id, never by its key (keys are credentials and stay out of paths):
     * the host resolves :stream_id and adds "ingest_key" to params_json; an
     * unknown id is answered 404 without calling the route. A pattern cannot
     * capture "ingest_key" itself. Non-zero when the route is rejected. */
    int (*register_api_route)(const char* method, const char* path_pattern,
                              const RelayApiRouteVtable* vt);
    /* Admission filter (feature-access-control). */
    int (*register_admission_filter)(const RelayAdmissionVtable* vt);
    /* Forcibly drop the publisher of a live stream (feature-kick). Consumers
     * end as the Stream tears down. Returns 1 if a publisher was dropped, 0 if
     * the stream was not live, <0 on error. */
    int (*kick_stream)(const char* ingest_key);
    /* Advertise an adapter's public endpoint, from its start() once the
     * listener is bound. Replaces an earlier advertisement with the same
     * protocol_id + direction. An adapter that advertises nothing gets no
     * connection URL. Copied during the call. 0 = ok, non-zero = rejected. */
    int (*advertise_endpoint)(const RelayEndpoint* endpoint);
    /* Times this consumer fell behind the stream buffer and was moved forward
     * to the oldest retained unit, skipping everything in between. When the
     * count grows across a consumer_next call, the skipped data lies right
     * before the bytes that call returned. */
    uint64_t (*consumer_lag_events)(RelayConsumer* consumer);

    /* Persistent settings: what an operator changes at runtime (through the
     * plugin's own management routes, e.g. from the console), as opposed to
     * the static config_get view. Every plugin owns exactly ONE document, a
     * JSON object the host persists (the Relay in SQLite) under the plugin's
     * manifest id. No call takes an id or a key path: a plugin reaches its
     * own document only, never another plugin's.
     *
     * settings_open: only during the plugin's init(); returns the handle bound
     * to that plugin, the same one on every call within one init(). NULL
     * outside init() or when the host cannot persist settings. The handle stays
     * valid until the plugin is unloaded; a reloaded plugin opens a new one,
     * and any other handle (stale, foreign, made up) is rejected. */
    RelaySettings* (*settings_open)(void);
    /* The stored document, or NULL when none is stored (or the handle is
     * rejected). Valid until the next settings_load on the same thread. */
    const char* (*settings_load)(RelaySettings* settings);
    /* Replace the document with `json`, a JSON object of at most 1 MiB, or
     * delete it when `json` is NULL. 0 = durably stored/deleted; non-zero =
     * nothing changed (rejected handle, not a JSON object, too large, or a
     * storage error). */
    int (*settings_store)(RelaySettings* settings, const char* json);

    /* authorize_ingest / authorize_egress plus the peer's IP address, which
     * the admission filters (feature-access-control) match on: IPv4 dotted
     * or IPv6 text, no port; NULL or "" when unknown. An adapter that knows
     * its peer's address uses these, so access rules cover its protocol;
     * without an address, allow-lists fail closed and deny-lists cannot
     * match. Same results as the calls without an address. */
    int (*authorize_ingest_from)(const char* key, const char* description,
                                 const char* remote_addr, RelayStream** out);
    int (*authorize_egress_from)(const char* key, const char* remote_addr, RelayStream** out);

    /* Plugin events: tell the other plugins (the audit log, webhooks, ...)
     * what this plugin changed. The host names the event after the plugin,
     *   <plugin name>.<type>     (the namespace of its routes, see
     *                             register_api_route: access_control.rule.created)
     * so a plugin can speak neither for the Relay nor for another plugin. The
     * actor is the API key whose request the plugin is serving, "" otherwise.
     * Observers receive it like any RelayEvent, the emitting plugin included.
     * The plugin decides what data_json reveals: never a key, a secret or
     * anything another plugin must not read.
     *
     * events_open: only during the plugin's init(); the handle bound to that
     * plugin, the same one on every call within one init(). NULL outside
     * init() or when the host takes no events. Valid until the plugin is
     * unloaded; any other handle is rejected. */
    RelayEventSource* (*events_open)(void);
    /* `type`: 1..64 of [a-z0-9_] in dot-separated parts ("rule.created").
     * `stream_id`: the stream it concerns, 0 for none. `data_json`: a JSON
     * object of at most 8 KiB, NULL for {}. Delivered synchronously before the
     * call returns; an event raised while handling events more than a few
     * levels deep is dropped. 0 = emitted, non-zero = rejected. */
    int (*emit_event)(RelayEventSource* source, const char* type, int64_t stream_id,
                      const char* data_json);

    /* Drop the players connected with one player key of a stream (the ids of
     * GET /api/v1/streams/{id} "player_keys"); the key stays valid, so a
     * plugin that refuses it in admission keeps them out. Returns the number
     * of players dropped (0: none connected), <0 when the stream has no such
     * key or a remote authorizer owns the streams. */
    int (*kick_player_key)(int64_t stream_id, int64_t player_key_id);

    /* Read a live stream in-process by its id (quality analysis), from the
     * newest data on, like a player but not counted as one: it is not in
     * "players" or the stats, and a stream with only taps left is torn down
     * as if nobody watched. Read and close it with consumer_next /
     * consumer_lag_events / consumer_close; consumer_next answers <0 once
     * the publisher is gone for good. NULL when the stream has no publisher
     * (or the id is unknown). No key is involved. */
    RelayConsumer* (*stream_tap_open)(int64_t stream_id);
} RelayHostApi;

/* ---- the single exported entry point ------------------------------------ */
typedef struct RelayPluginManifest {
    uint32_t abi_version;              /* must equal RELAY_ABI_VERSION */
    const char* id;                    /* e.g. "openirl.egress.rtmp" */
    const char* name;                  /* human readable */
    const char* version;               /* plugin semver */
    const char** required_entitlements; /* NULL-terminated array */
    int (*init)(const RelayHostApi* host); /* register adapters; 0 = ok */
    void (*shutdown)(void);            /* cleanup on server stop / unload */
} RelayPluginManifest;

/* Host calls this; plugin returns a static manifest. Pure data, no side
 * effects. Returns NULL if host_abi_version is unsupported. */
const RelayPluginManifest* relay_plugin_entry(uint32_t host_abi_version);

typedef const RelayPluginManifest* (*relay_plugin_entry_fn)(uint32_t);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* RELAY_PLUGIN_ABI_H */
