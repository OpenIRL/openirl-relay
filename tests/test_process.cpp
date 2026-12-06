// The relay binary as a black box: command line, exit codes, signals.
#include "test_support.hpp"
#include "util/bytes.hpp"

#include <gtest/gtest.h>
#include <httplib.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <csignal>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

extern char** environ;

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

// A port the OS just handed out; free again once the probe socket closes.
int free_port(int type) {
    const int fd = ::socket(AF_INET, type, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    socklen_t len = sizeof(addr);
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
    ::close(fd);
    return ntohs(addr.sin_port);
}

// Two different free ports of the same type.
std::pair<int, int> free_port_pair(int type) {
    const int first = free_port(type);
    int second = free_port(type);
    while (second == first) second = free_port(type);
    return {first, second};
}

struct RelayProcess {
    fs::path dir = fs::temp_directory_path() /
                   ("relay-process-test-" + relay::util::to_hex(relay::util::random_bytes(8)));
    fs::path config = dir / "relay.toml";
    fs::path log = dir / "relay.log";
    std::pair<int, int> tcp_ports = free_port_pair(SOCK_STREAM);
    std::pair<int, int> udp_ports = free_port_pair(SOCK_DGRAM);
    int api_port = tcp_ports.first;
    int public_port = tcp_ports.second;
    pid_t pid = -1;

    RelayProcess() {
        fs::create_directories(dir);
        std::ofstream(config) << "[server.srt]\n"
                              << "ingest_port = " << udp_ports.first << "\n"
                              << "egress_port = " << udp_ports.second << "\n"
                              << "[server.srtla]\nenabled = false\n"
                              << "[api]\nbind = \"127.0.0.1\"\nport = " << api_port << "\n"
                              << "[public]\nbind = \"127.0.0.1\"\nport = " << public_port
                              << "\n"
                              << "[database]\npath = \"" << (dir / "relay.db").string()
                              << "\"\n"
                              << "[plugins]\ndir = \"" << (dir / "plugins").string() << "\"\n";
    }
    ~RelayProcess() {
        if (pid > 0) {
            ::kill(pid, SIGKILL);
            ::waitpid(pid, nullptr, 0);
        }
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    void spawn(std::vector<std::string> args) {
        args.insert(args.begin(), RELAY_BINARY_PATH);
        std::vector<char*> argv;
        for (auto& a : args) argv.push_back(a.data());
        argv.push_back(nullptr);

        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, log.c_str(),
                                         O_WRONLY | O_CREAT | O_TRUNC, 0644);
        posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO, STDERR_FILENO);
        // Start from default dispositions and an empty mask, as a shell
        // would; the test runner itself ignores SIGPIPE.
        posix_spawnattr_t attr;
        posix_spawnattr_init(&attr);
        sigset_t all, none;
        sigfillset(&all);
        sigemptyset(&none);
        posix_spawnattr_setsigdefault(&attr, &all);
        posix_spawnattr_setsigmask(&attr, &none);
        posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
        ASSERT_EQ(posix_spawn(&pid, argv[0], &actions, &attr, argv.data(), environ), 0);
        posix_spawnattr_destroy(&attr);
        posix_spawn_file_actions_destroy(&actions);
    }

    void start() { spawn({"-c", config.string()}); }

    // Exit status, or nullopt if still running after `timeout`.
    std::optional<int> wait_exit(std::chrono::milliseconds timeout = 10s) {
        std::optional<int> code;
        relay::test::wait_until(
            [&] {
                int status = 0;
                if (::waitpid(pid, &status, WNOHANG) != pid) return false;
                pid = -1;
                code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
                return true;
            },
            timeout);
        return code;
    }

    bool healthy() {
        httplib::Client client("127.0.0.1", api_port);
        client.set_connection_timeout(1s);
        auto res = client.Get("/health");
        return res && res->status == 200;
    }

    bool wait_healthy() { return relay::test::wait_until([&] { return healthy(); }, 10s); }

    std::string output() const {
        std::ifstream in(log);
        std::stringstream ss;
        ss << in.rdbuf();
        return ss.str();
    }
};

} // namespace

TEST(RelayProcess, HelpExitsZero) {
    RelayProcess relay;
    relay.spawn({"--help"});
    EXPECT_EQ(relay.wait_exit(), 0);
    EXPECT_NE(relay.output().find("usage: relay"), std::string::npos);
}

TEST(RelayProcess, UnknownArgumentExitsTwo) {
    RelayProcess relay;
    relay.spawn({"--bogus"});
    EXPECT_EQ(relay.wait_exit(), 2);
}

TEST(RelayProcess, MissingConfigFileExitsOne) {
    RelayProcess relay;
    relay.spawn({"-c", (relay.dir / "missing.toml").string()});
    EXPECT_EQ(relay.wait_exit(), 1);
}

TEST(RelayProcess, InvalidConfigExitsOneAndNamesTheKey) {
    RelayProcess relay;
    std::ofstream(relay.config) << "[server.srt]\ningest_port = 0\n";
    relay.start();
    EXPECT_EQ(relay.wait_exit(), 1);
    EXPECT_NE(relay.output().find("server.srt.ingest_port"), std::string::npos);
}

TEST(RelayProcess, StartsAndShutsDownCleanlyOnSigterm) {
    RelayProcess relay;
    relay.start();
    ASSERT_TRUE(relay.wait_healthy()) << relay.output();

    ::kill(relay.pid, SIGTERM);

    EXPECT_EQ(relay.wait_exit(), 0);
    EXPECT_NE(relay.output().find("shut down"), std::string::npos);
}

TEST(RelayProcess, SigintShutsDownCleanly) {
    RelayProcess relay;
    relay.start();
    ASSERT_TRUE(relay.wait_healthy()) << relay.output();

    ::kill(relay.pid, SIGINT);

    EXPECT_EQ(relay.wait_exit(), 0);
}

TEST(RelayProcess, SighupReloadsAndKeepsServing) {
    RelayProcess relay;
    relay.start();
    ASSERT_TRUE(relay.wait_healthy()) << relay.output();

    ::kill(relay.pid, SIGHUP);

    EXPECT_TRUE(relay::test::wait_until(
        [&] { return relay.output().find("reload") != std::string::npos; }, 5s));
    EXPECT_TRUE(relay.healthy());
    EXPECT_FALSE(relay.wait_exit(200ms).has_value());
}

TEST(RelayProcess, PrintsBootstrapKeyOnceOnFirstStart) {
    RelayProcess relay;
    relay.start();
    ASSERT_TRUE(relay.wait_healthy()) << relay.output();
    ::kill(relay.pid, SIGTERM);
    ASSERT_EQ(relay.wait_exit(), 0);
    EXPECT_NE(relay.output().find("bootstrap management API key"), std::string::npos);

    relay.start();
    ASSERT_TRUE(relay.wait_healthy()) << relay.output();
    EXPECT_EQ(relay.output().find("bootstrap management API key"), std::string::npos);
}

// main ignores SIGPIPE before any thread starts; the embedded HTTP server
// does too, so this checks the outcome, not which of the two set it.
TEST(RelayProcess, SigpipeIsIgnored) {
#ifndef __linux__
    GTEST_SKIP() << "reads the signal mask from /proc";
#else
    RelayProcess relay;
    relay.start();
    ASSERT_TRUE(relay.wait_healthy()) << relay.output();

    std::ifstream status("/proc/" + std::to_string(relay.pid) + "/status");
    std::string line;
    unsigned long long ignored = 0;
    while (std::getline(status, line))
        if (line.rfind("SigIgn:", 0) == 0) ignored = std::stoull(line.substr(7), nullptr, 16);
    EXPECT_TRUE(ignored & (1ULL << (SIGPIPE - 1)));
#endif
}
