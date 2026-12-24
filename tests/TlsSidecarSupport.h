#pragma once
// Run the stunnel configurations deploy/tls ships, with this run's addresses
// and certificates in place of theirs: shared by the sidecar tests
// (GatewayTlsSidecarTest, ReplicationSidecarMtlsTest).

#include "TempPath.h"

#include <arpa/inet.h>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <netinet/in.h>
#include <set>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace tlstest {

inline std::string g_dir;      // this run's certificates, configs and logs
inline std::string g_stunnel;  // stunnel4 or stunnel
inline std::vector<pid_t> g_children;

inline void stopChildren() {
    for (const pid_t p : g_children) {
        kill(p, SIGKILL);
        waitpid(p, nullptr, 0);
    }
    g_children.clear();
}

inline int sh(const std::string& cmd) {
    const int st = std::system(cmd.c_str());
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

// A failed check must not leak the engine or a stunnel, so no plain assert.
inline void require(bool ok, const std::string& what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    if (sh("tail -n 15 '" + g_dir + "'/*.log 1>&2") != 0) std::fprintf(stderr, "(no logs)\n");
    stopChildren();
    std::exit(1);
}

inline std::string readFile(const std::string& path) {
    std::ifstream in(path);
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

inline bool onPath(const char* tool) {
    return sh(std::string("command -v ") + tool + " >/dev/null 2>&1") == 0;
}

// A port nothing listens on, and none this run was given before. Below the range
// the kernel hands to outgoing connections (32768 up on Linux): a port out of
// that range, free when looked at, could be some connection's own end by the
// time stunnel bound it.
inline uint16_t freePort() {
    constexpr int kFirst = 27000, kSpan = 2000;
    static int next = static_cast<int>(::getpid()) * 50 % kSpan;   // two tests at once start apart
    for (int tried = 0; tried < kSpan; ++tried) {
        const int port = kFirst + next;
        next = (next + 1) % kSpan;
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(static_cast<uint16_t>(port));
        a.sin_addr.s_addr = htonl(INADDR_ANY);   // some configurations listen on every address
        const bool ok = fd >= 0 && ::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
        if (fd >= 0) ::close(fd);
        if (ok) return static_cast<uint16_t>(port);
    }
    require(false, "could not find a free port");
    return 0;
}

// This host's address on its outbound interface, or "" if it has none off
// loopback. A UDP connect() picks the interface without sending anything.
inline std::string hostAddress() {
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(9);
    inet_pton(AF_INET, "192.0.2.1", &a.sin_addr);
    std::string ip;
    socklen_t n = sizeof a;
    if (fd >= 0 && ::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0 &&
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &n) == 0) {
        char buf[INET_ADDRSTRLEN] = {};
        if (inet_ntop(AF_INET, &a.sin_addr, buf, sizeof buf)) ip = buf;
    }
    if (fd >= 0) ::close(fd);
    return ip.rfind("127.", 0) == 0 ? std::string{} : ip;
}

inline bool connects(const std::string& ip, uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    inet_pton(AF_INET, ip.c_str(), &a.sin_addr);
    const bool ok = fd >= 0 && ::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
    if (fd >= 0) ::close(fd);
    return ok;
}

inline std::string trim(const std::string& s) {
    const size_t b = s.find_first_not_of(" \t");
    const size_t e = s.find_last_not_of(" \t");
    return b == std::string::npos ? std::string{} : s.substr(b, e - b + 1);
}

// `file` with every `key = value` line whose key is in `values` set to that
// value, uncommenting a `;key = ...` line. Each key must have a line: the
// documented switch going missing from the file fails this.
inline std::string configFrom(const std::string& file, const std::map<std::string, std::string>& values) {
    std::ifstream in(file);
    require(in.good(), "cannot read " + file);
    std::string out, line;
    std::set<std::string> seen;
    while (std::getline(in, line)) {
        const size_t eq = line.find('=');
        std::string key = eq == std::string::npos ? std::string{} : trim(line.substr(0, eq));
        if (!key.empty() && key[0] == ';') key = trim(key.substr(1));
        if (const auto it = values.find(key); it != values.end()) {
            line = key + " = " + it->second;
            seen.insert(key);
        }
        out += line + "\n";
    }
    for (const auto& kv : values) require(seen.count(kv.first) == 1, file + " has no line for " + kv.first);
    return out;
}

// stunnel with `conf`, once its accept port takes a connection.
inline void startStunnel(const std::string& name, const std::string& conf, uint16_t acceptPort) {
    const std::string confPath = g_dir + "/" + name + ".conf";
    const std::string log = g_dir + "/" + name + ".log";
    std::ofstream(confPath) << conf;
    const pid_t pid = fork();
    if (pid == 0) {
        const int fd = ::open(log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd >= 0) {
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
        }
        execlp(g_stunnel.c_str(), g_stunnel.c_str(), confPath.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    require(pid > 0, "fork failed");
    g_children.push_back(pid);
    for (int i = 0; i < 600; ++i) {  // up to 30 s
        int status = 0;
        require(waitpid(pid, &status, WNOHANG) != pid, "stunnel exited with " + name + ".conf");
        if (connects("127.0.0.1", acceptPort)) return;
        usleep(50 * 1000);
    }
    require(false, "stunnel never listened with " + name + ".conf");
}

}  // namespace tlstest
