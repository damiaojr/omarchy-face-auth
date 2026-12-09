#include "daemon/server.hpp"

#include <csignal>
#include <iostream>
#include <string>

namespace {

omarchy::face::FaceDaemonServer* g_server = nullptr;

void handle_signal(int /*sig*/) {
    if (g_server) {
        g_server->request_stop();
    }
}

void print_usage(const char* argv0) {
    std::cerr << "Usage: " << argv0 << " [options]\n"
              << "Options:\n"
              << "  --socket <path>      Unix socket path (default: "
              << omarchy::face::kDefaultSocketPath << ")\n"
              << "  --data-dir <path>    Data directory (default: "
              << omarchy::face::kDefaultDataDir << ")\n"
              << "  --models-dir <path>  ONNX models directory (default: "
              << omarchy::face::kDefaultModelsDir << ")\n"
              << "  --user-mode          Allow running as non-root for own UID only\n"
              << "  --help               Show this help\n";
}

}  // namespace

int main(int argc, char** argv) {
    omarchy::face::DaemonOptions opts{};

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 0;
        } else if (arg == "--socket" && i + 1 < argc) {
            opts.socket_path = argv[++i];
        } else if (arg == "--data-dir" && i + 1 < argc) {
            opts.data_dir = argv[++i];
        } else if (arg == "--models-dir" && i + 1 < argc) {
            opts.models_dir = argv[++i];
        } else if (arg == "--user-mode") {
            opts.user_mode = true;
        } else {
            std::cerr << "Unknown or incomplete argument: " << arg << "\n";
            print_usage(argv[0]);
            return 2;
        }
    }

    std::signal(SIGPIPE, SIG_IGN);

    omarchy::face::FaceDaemonServer server(std::move(opts));
    std::string err;
    if (!server.start(err)) {
        std::cerr << "omarchy-faced: failed to start: " << err << "\n";
        return 1;
    }

    g_server = &server;
    struct sigaction sa{};
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    ::sigaction(SIGINT, &sa, nullptr);
    ::sigaction(SIGTERM, &sa, nullptr);

    server.run();
    g_server = nullptr;
    return 0;
}
