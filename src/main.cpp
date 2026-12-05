// Entry point: config, trust/license, plugins, wiring,
// signals.
#include "build_info.hpp"
#include "config/config.hpp"
#include "engine/engine.hpp"
#include "util/log.hpp"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>

namespace {

void print_banner() {
    std::printf(R"(
   ____                   ____ ____  __
  / __ \____  ___  ____  /  _/ __ \/ /
 / / / / __ \/ _ \/ __ \ / // /_/ / /
/ /_/ / /_/ /  __/ / / // // _, _/ /___
\____/ .___/\___/_/ /_/___/_/ |_/_____/
    /_/
)");
    std::printf("  %s %s — low-latency SRT/SRTLA relay\n\n",
                std::string(relay::build_info::kProductName).c_str(),
                std::string(relay::build_info::kVersion).c_str());
    std::fflush(stdout);
}

void usage() {
    std::cerr << "usage: relay [-c <config.toml>] [--license <credential.json>]\n";
}

std::string read_text_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// Credential source priority: --license, RELAY_LICENSE_FILE,
// RELAY_LICENSE (inline), config default. None → free base.
relay::engine::CredentialInput resolve_credential(const std::string& cli_path,
                                                  const relay::config::Config& cfg) {
    if (!cli_path.empty()) return {read_text_file(cli_path), "file"};
    if (const char* env_file = std::getenv("RELAY_LICENSE_FILE"); env_file && *env_file)
        return {read_text_file(env_file), "file"};
    if (const char* env_inline = std::getenv("RELAY_LICENSE"); env_inline && *env_inline)
        return {env_inline, "env"};
    if (!cfg.license.credential.empty())
        return {read_text_file(cfg.license.credential), "file"};
    return {"", ""};
}

} // namespace

int main(int argc, char** argv) {
    print_banner();

    std::string config_path = "/etc/relay/relay.toml";
    std::string license_path;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            config_path = argv[++i];
        } else if (std::strcmp(argv[i], "--license") == 0 && i + 1 < argc) {
            license_path = argv[++i];
        } else if (std::strcmp(argv[i], "-h") == 0 || std::strcmp(argv[i], "--help") == 0) {
            usage();
            return 0;
        } else {
            usage();
            return 2;
        }
    }

    relay::config::Config cfg;
    std::vector<std::string> warnings;
    try {
        cfg = relay::config::load_file(config_path, &warnings);
    } catch (const std::exception& e) {
        std::cerr << "fatal: " << e.what() << "\n";
        return 1;
    }

    relay::log::init(cfg.log.level, cfg.log.file);
    auto logger = relay::log::for_component("main");
    for (const auto& w : warnings) logger->warn("{}", w);

    if constexpr (!relay::build_info::kOfficialBuild) {
        logger->warn("NON-OFFICIAL BUILD: the vendor trust root was overridden at "
                     "build time (RELAY_VENDOR_PUBKEYS). This binary trusts a "
                     "non-production signing key — dev/test only, do NOT run in "
                     "production.");
    }

    // A write to a socket whose peer already left must fail with EPIPE, not
    // kill the process: plugins write to TCP peers, and a plugin that forgets
    // MSG_NOSIGNAL would otherwise take every stream down with it.
    std::signal(SIGPIPE, SIG_IGN);

    // Block signals before any thread spawns so they are delivered to the
    // sigwait loop below, not to a worker.
    sigset_t sigs;
    sigemptyset(&sigs);
    sigaddset(&sigs, SIGINT);
    sigaddset(&sigs, SIGTERM);
    sigaddset(&sigs, SIGHUP);
    pthread_sigmask(SIG_BLOCK, &sigs, nullptr);

    relay::engine::Engine engine(cfg);
    try {
        engine.start(resolve_credential(license_path, cfg));
    } catch (const std::exception& e) {
        logger->critical("startup failed: {}", e.what());
        return 1;
    }

    for (;;) {
        int sig = 0;
        if (sigwait(&sigs, &sig) != 0) break;
        if (sig == SIGHUP) {
            engine.reload();
            continue;
        }
        logger->info("signal {} — shutting down", sig);
        break;
    }

    engine.stop();
    return 0;
}
