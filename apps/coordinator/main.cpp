#include "admission_fabric/coordinator.hpp"
#include "admission_fabric/policy.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

// A port number, or -1 when `text` is none.
static int parse_port(const char* text) {
    char* end = nullptr;
    const long v = std::strtol(text, &end, 10);
    return (end != text && *end == '\0' && v >= 0 && v <= 65535) ? static_cast<int>(v) : -1;
}

int main(int argc, char** argv) {
    using namespace admission_fabric;
    std::string host = "127.0.0.1";
    std::uint16_t port = 7777;
    if (argc >= 2) {
        const int port_arg = parse_port(argv[1]);
        if (port_arg < 0) { std::fprintf(stderr, "invalid port: %s\n", argv[1]); return 2; }
        port = static_cast<std::uint16_t>(port_arg);
    }
    if (argc >= 3) host = argv[2];

    Coordinator c;
    Status s = c.bind(host, port);
    if (!s.ok()) { std::fprintf(stderr, "bind failed: %s\n", s.message().c_str()); return 1; }
    // Install a sane default policy so evaluations are authoritative.
    AdmissionPolicy p;
    p.name = "coordinator-default";
    p.max_snapshot_age = Seconds(30);
    Status sp = c.engine().install_policy(p);
    (void)sp;
    std::printf("LISTENING %s %u\n", host.c_str(), static_cast<unsigned>(c.port()));
    std::fflush(stdout);
    Status r = c.run();
    if (!r.ok()) { std::fprintf(stderr, "coordinator exited: %s\n", r.message().c_str()); return 1; }
    return 0;
}
