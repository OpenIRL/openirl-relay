// IngestAdapter / EgressAdapter — the extension points.
// Base protocols implement these directly; plugins implement the C ABI which
// the host bridges to these.
#pragma once

#include <string>

namespace relay::engine {
class Engine;
}

namespace relay::core {

// An ingest adapter owns a listener for one protocol and turns accepted
// publisher connections into producers feeding a Stream. It authorizes the
// ingest key through the engine facade and pushes media units until
// disconnect.
class IngestAdapter {
public:
    virtual ~IngestAdapter() = default;
    virtual std::string protocol_id() const = 0; // "srt", "srtla", "rist"
    virtual void start() = 0;                    // bind listener(s); throws on failure
    virtual void stop() = 0;
};

// An egress adapter owns a listener for one protocol and turns accepted
// consumer connections into consumers reading from a Stream.
class EgressAdapter {
public:
    virtual ~EgressAdapter() = default;
    virtual std::string protocol_id() const = 0; // "srt", "rtmp"
    virtual void start() = 0;
    virtual void stop() = 0;
};

} // namespace relay::core
