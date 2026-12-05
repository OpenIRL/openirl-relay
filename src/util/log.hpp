// Thin logging wrapper around spdlog with component labels.
#pragma once

#include <spdlog/spdlog.h>

#include <memory>
#include <string>

namespace relay::log {

// Configure the global logger. `level`: fatal|error|warn|info|debug|trace.
// `file`: path or "/dev/stdout".
void init(const std::string& level, const std::string& file);

// A component-labelled logger ("[srt-ingest] ...").
std::shared_ptr<spdlog::logger> for_component(const std::string& component);

} // namespace relay::log
