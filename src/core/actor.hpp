// Who causes what the current thread does. A management API request runs as
// the API key that authenticated it ("<name> (#<id>)"); everything else, a
// publisher connecting or leaving for instance, is the Relay itself (""). An
// event takes its actor from here, so a kick or a settings change made while
// serving a request names the key that asked for it.
#pragma once

#include <cstdint>
#include <string>
#include <utility>

namespace relay::core {

namespace detail {
inline std::string& actor_slot() {
    thread_local std::string actor;
    return actor;
}
} // namespace detail

inline const std::string& current_actor() { return detail::actor_slot(); }

// For a thread that serves one request after another (the HTTP workers): set
// at the start of each request, cleared at its end.
inline void set_current_actor(std::string actor) { detail::actor_slot() = std::move(actor); }

// The actor an API key stands for.
inline std::string api_key_actor(std::int64_t id, const std::string& name) {
    return name + " (#" + std::to_string(id) + ")";
}

// Sets the actor for a scope and restores the previous one after it.
class ActorScope {
public:
    explicit ActorScope(std::string actor)
        : previous_(std::exchange(detail::actor_slot(), std::move(actor))) {}
    ~ActorScope() { detail::actor_slot() = std::move(previous_); }
    ActorScope(const ActorScope&) = delete;
    ActorScope& operator=(const ActorScope&) = delete;

private:
    std::string previous_;
};

} // namespace relay::core
