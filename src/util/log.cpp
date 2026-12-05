#include "util/log.hpp"

#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>

#include <mutex>

namespace relay::log {
namespace {

// Time only — no date (container logs carry their own timestamps).
constexpr const char* kPattern = "%H:%M:%S.%e %^%-8l%$ [%n] %v";

std::mutex g_mutex;
spdlog::sink_ptr g_sink;

spdlog::level::level_enum parse_level(const std::string& level) {
    if (level == "fatal") return spdlog::level::critical;
    if (level == "error") return spdlog::level::err;
    if (level == "warn") return spdlog::level::warn;
    if (level == "info") return spdlog::level::info;
    if (level == "debug") return spdlog::level::debug;
    if (level == "trace") return spdlog::level::trace;
    return spdlog::level::info;
}

} // namespace

void init(const std::string& level, const std::string& file) {
    std::lock_guard lock(g_mutex);
    if (file.empty() || file == "/dev/stdout") {
        g_sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
    } else {
        g_sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(file);
    }
    spdlog::set_level(parse_level(level));
    spdlog::set_pattern(kPattern);
}

std::shared_ptr<spdlog::logger> for_component(const std::string& component) {
    std::lock_guard lock(g_mutex);
    if (auto existing = spdlog::get(component)) return existing;
    if (!g_sink) g_sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
    auto logger = std::make_shared<spdlog::logger>(component, g_sink);
    logger->set_level(spdlog::get_level());
    // spdlog applies the global pattern only to factory-created loggers;
    // manually registered ones need it set explicitly.
    logger->set_pattern(kPattern);
    spdlog::register_logger(logger);
    return logger;
}

} // namespace relay::log
