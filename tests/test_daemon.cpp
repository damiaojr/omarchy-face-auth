#include "core/json.hpp"
#include "core/protocol.hpp"
#include "daemon/server.hpp"
#include "tests/test_common.hpp"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstring>
#include <fstream>
#include <thread>

using namespace omarchy::face;
using namespace omarchy::face::test;

namespace {

int run_cli_command(const std::vector<std::string>& args) {
    pid_t pid = ::fork();
    if (pid == 0) {
        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (const auto& a : args) {
            argv.push_back(const_cast<char*>(a.c_str()));
        }
        argv.push_back(nullptr);
        ::execv(args[0].c_str(), argv.data());
        ::_exit(127);
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -1;
}

}  // namespace

int main() {
    // 1. Test SO_PEERCRED authorization matrix thoroughly.
    {
        // Root daemon mode (daemon_euid=0, user_mode=false):
        EXPECT_EQ(authorize_command("PING", 1000, 0, false, std::nullopt), CommandAuthResult::Allowed);
        EXPECT_EQ(authorize_command("STATUS", 1000, 0, false, 1000), CommandAuthResult::Allowed);
        EXPECT_EQ(authorize_command("LIST", 1000, 0, false, 1000), CommandAuthResult::Allowed);
        EXPECT_EQ(authorize_command("VERIFY", 1000, 0, false, 1000), CommandAuthResult::Allowed);
        EXPECT_EQ(authorize_command("DIAGNOSE", 1000, 0, false, 1000), CommandAuthResult::Allowed);
        EXPECT_EQ(authorize_command("DIAGNOSE", 0, 0, false, 1000), CommandAuthResult::Allowed);
        EXPECT_EQ(authorize_command("DIAGNOSE", 1000, 0, false, 1001, true), CommandAuthResult::Forbidden);
        EXPECT_EQ(authorize_command("DIAGNOSE", 1000, 0, false, std::nullopt, true), CommandAuthResult::Forbidden);

        // Unprivileged peer cannot query/verify another user or enumerate unknown users.
        EXPECT_EQ(authorize_command("LIST", 1000, 0, false, 1001, true), CommandAuthResult::Forbidden);
        EXPECT_EQ(authorize_command("VERIFY", 1000, 0, false, 1001, true), CommandAuthResult::Forbidden);
        EXPECT_EQ(authorize_command("STATUS", 1000, 0, false, 1001, true), CommandAuthResult::Forbidden);
        EXPECT_EQ(authorize_command("STATUS", 1000, 0, false, std::nullopt, true), CommandAuthResult::Forbidden);
        EXPECT_EQ(authorize_command("LIST", 1000, 0, false, std::nullopt, true), CommandAuthResult::Forbidden);
        EXPECT_EQ(authorize_command("VERIFY", 1000, 0, false, std::nullopt, true), CommandAuthResult::Forbidden);
        // Root peer can query explicit unknown user (gets normal empty/error result).
        EXPECT_EQ(authorize_command("STATUS", 0, 0, false, std::nullopt, true), CommandAuthResult::Allowed);

        // Mutating commands strictly require root (peer_uid == 0).
        EXPECT_EQ(authorize_command("ENROLL", 1000, 0, false, 1000), CommandAuthResult::Forbidden);
        EXPECT_EQ(authorize_command("DELETE", 1000, 0, false, 1000), CommandAuthResult::Forbidden);
        EXPECT_EQ(authorize_command("CLEAR", 1000, 0, false, 1000), CommandAuthResult::Forbidden);
        EXPECT_EQ(authorize_command("SET_ENABLED", 1000, 0, false, std::nullopt), CommandAuthResult::Forbidden);

        // Root peer allowed for all commands on any target user.
        EXPECT_EQ(authorize_command("ENROLL", 0, 0, false, 1000), CommandAuthResult::Allowed);
        EXPECT_EQ(authorize_command("DELETE", 0, 0, false, 1000), CommandAuthResult::Allowed);
        EXPECT_EQ(authorize_command("CLEAR", 0, 0, false, 1000), CommandAuthResult::Allowed);
        EXPECT_EQ(authorize_command("SET_ENABLED", 0, 0, false, std::nullopt), CommandAuthResult::Allowed);

        // Root daemon with user_mode=true is always forbidden.
        EXPECT_EQ(authorize_command("PING", 0, 0, true, std::nullopt), CommandAuthResult::Forbidden);

        // Non-root --user-mode (daemon_euid=1000, user_mode=true):
        EXPECT_EQ(authorize_command("PING", 1000, 1000, true, std::nullopt), CommandAuthResult::Allowed);
        EXPECT_EQ(authorize_command("SET_ENABLED", 1000, 1000, true, std::nullopt), CommandAuthResult::Allowed);
        EXPECT_EQ(authorize_command("ENROLL", 1000, 1000, true, 1000, true), CommandAuthResult::Allowed);
        EXPECT_EQ(authorize_command("ENROLL", 1000, 1000, true, 1001, true), CommandAuthResult::Forbidden);
        EXPECT_EQ(authorize_command("STATUS", 1000, 1000, true, std::nullopt, true), CommandAuthResult::Forbidden);
        EXPECT_EQ(authorize_command("STATUS", 1000, 1000, true, 0, true), CommandAuthResult::Forbidden);
        EXPECT_EQ(authorize_command("PING", 1001, 1000, true, std::nullopt), CommandAuthResult::Forbidden);
        EXPECT_EQ(authorize_command("PING", 0, 1000, true, std::nullopt), CommandAuthResult::Forbidden);

        // Unknown command.
        EXPECT_EQ(authorize_command("BOGUS", 0, 0, false, std::nullopt), CommandAuthResult::UnknownCommand);
    }

    // 2. End-to-end Unix socket daemon test (in --user-mode since tests run unprivileged).
    {
        ScopedTempDir tmp("daemon_e2e");
        auto lid_dir = tmp.path / "lid";
        auto lid0 = lid_dir / "LID0";
        std::filesystem::create_directories(lid0);
        std::ofstream(lid0 / "state") << "state:      open\n";

        DaemonOptions opts{};
        opts.socket_path = (tmp.path / "faced.sock").string();
        opts.data_dir = tmp.path / "data";
        opts.models_dir = OMARCHY_TEST_MODELS_DIR;
        opts.lid_root = lid_dir;
        opts.user_mode = (::geteuid() != 0);
        opts.camera_probe_fn = []() {
            IrCameraProbe p{};
            p.status = CameraStatus::Ok;
            p.message = "mock ok";
            p.topology.strobe_available = true;
            return p;
        };

        FaceDaemonServer server(std::move(opts));
        std::string err;
        EXPECT_TRUE(server.start(err));
        if (!server.is_running()) {
            std::cerr << "Failed to start test server: " << err << "\n";
            return 1;
        }

        std::thread srv_thread([&]() { server.run(); });

        auto send_req = [&](const JsonValue& req, JsonValue& resp) -> bool {
            std::string e;
            return send_unix_json_request(server.socket_path(), req, resp, e, 5000);
        };

        // PING
        {
            JsonValue req = JsonValue::object();
            req.set("cmd", "PING");
            JsonValue resp;
            EXPECT_TRUE(send_req(req, resp));
            EXPECT_TRUE(resp.find("ok")->as_bool());
            EXPECT_TRUE(resp.find("pong")->as_bool());
        }

        // STATUS
        {
            JsonValue req = JsonValue::object();
            req.set("cmd", "STATUS");
            JsonValue resp;
            EXPECT_TRUE(send_req(req, resp));
            EXPECT_TRUE(resp.find("ok")->as_bool());
            EXPECT_TRUE(resp.find("enabled")->as_bool());
            EXPECT_FALSE(resp.find("lid_closed")->as_bool());
            EXPECT_TRUE(resp.find("camera_available")->as_bool());
            EXPECT_TRUE(resp.find("strobe_available")->as_bool());
            EXPECT_TRUE(resp.find("models_loaded")->as_bool());
            EXPECT_EQ(resp.find("enrolled_count")->as_int(), 0);
        }

        // SET_ENABLED false -> VERIFY returns disabled
        {
            JsonValue req = JsonValue::object();
            req.set("cmd", "SET_ENABLED");
            req.set("enabled", false);
            JsonValue resp;
            EXPECT_TRUE(send_req(req, resp));
            EXPECT_TRUE(resp.find("ok")->as_bool());
            EXPECT_FALSE(resp.find("enabled")->as_bool());

            JsonValue vreq = JsonValue::object();
            vreq.set("cmd", "VERIFY");
            JsonValue vresp;
            EXPECT_TRUE(send_req(vreq, vresp));
            EXPECT_FALSE(vresp.find("ok")->as_bool());
            EXPECT_EQ(vresp.find("status")->as_string(), "disabled");
        }

        // CLI exit code 2 when disabled!
        {
            int rc = run_cli_command({OMARCHY_TEST_CLI_BIN, "--socket", server.socket_path(),
                                      "verify", "--json"});
            EXPECT_EQ(rc, 2);
            int rc_ping = run_cli_command({OMARCHY_TEST_CLI_BIN, "--socket", server.socket_path(),
                                           "ping"});
            EXPECT_EQ(rc_ping, 0);
        }

        // Re-enable -> VERIFY returns lid_closed when lid is closed.
        {
            JsonValue req = JsonValue::object();
            req.set("cmd", "SET_ENABLED");
            req.set("enabled", true);
            JsonValue resp;
            EXPECT_TRUE(send_req(req, resp));
            EXPECT_TRUE(resp.find("ok")->as_bool());

            std::ofstream(lid0 / "state") << "state:      closed\n";
            JsonValue vreq = JsonValue::object();
            vreq.set("cmd", "VERIFY");
            JsonValue vresp;
            EXPECT_TRUE(send_req(vreq, vresp));
            EXPECT_FALSE(vresp.find("ok")->as_bool());
            EXPECT_EQ(vresp.find("status")->as_string(), "lid_closed");

            // DIAGNOSE also respects lid_closed without touching camera.
            JsonValue dreq = JsonValue::object();
            dreq.set("cmd", "DIAGNOSE");
            JsonValue dresp;
            EXPECT_TRUE(send_req(dreq, dresp));
            EXPECT_FALSE(dresp.find("ok")->as_bool());
            EXPECT_EQ(dresp.find("status")->as_string(), "lid_closed");

            // Re-open lid -> VERIFY returns no_templates.
            std::ofstream(lid0 / "state") << "state:      open\n";
            EXPECT_TRUE(send_req(vreq, vresp));
            EXPECT_FALSE(vresp.find("ok")->as_bool());
            EXPECT_EQ(vresp.find("status")->as_string(), "no_templates");
        }

        // Oversize request (>16 KiB) rejected cleanly.
        {
            int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            EXPECT_TRUE(fd >= 0);
            sockaddr_un addr{};
            addr.sun_family = AF_UNIX;
            std::strncpy(addr.sun_path, server.socket_path().c_str(), sizeof(addr.sun_path) - 1);
            EXPECT_EQ(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);

            std::string huge(kMaxRequestBytes + 128, 'A');
            huge.push_back('\n');
            std::string werr;
            write_all_fd(fd, huge, werr);

            std::string resp_line;
            std::string rerr;
            auto rst = read_line_with_limit(fd, 8192, 3000, resp_line, rerr);
            ::close(fd);
            EXPECT_EQ(rst, ReadLineStatus::Ok);
            JsonValue resp;
            std::string perr;
            EXPECT_TRUE(parse_json(resp_line, resp, perr));
            EXPECT_EQ(resp.find("status")->as_string(), "request_too_large");
        }

        // STATUS with explicit unknown user or another user is forbidden in --user-mode.
        {
            if (::geteuid() != 0) {
                struct stat st{};
                EXPECT_EQ(::stat(server.socket_path().c_str(), &st), 0);
                EXPECT_EQ(st.st_mode & 0777, 0600u);

                JsonValue req_unknown = JsonValue::object();
                req_unknown.set("cmd", "STATUS");
                req_unknown.set("user", "nonexistent_user_xyz");
                JsonValue resp;
                EXPECT_TRUE(send_req(req_unknown, resp));
                EXPECT_FALSE(resp.find("ok")->as_bool());
                EXPECT_EQ(resp.find("status")->as_string(), "forbidden");

                JsonValue req_root = JsonValue::object();
                req_root.set("cmd", "STATUS");
                req_root.set("user", "root");
                EXPECT_TRUE(send_req(req_root, resp));
                EXPECT_FALSE(resp.find("ok")->as_bool());
                EXPECT_EQ(resp.find("status")->as_string(), "forbidden");
            }
        }

        // Silent idle client held open while repeated PING bursts run, followed by fast SIGTERM/stop (<500ms).
        int silent_fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        EXPECT_TRUE(silent_fd >= 0);
        {
            sockaddr_un addr{};
            addr.sun_family = AF_UNIX;
            std::strncpy(addr.sun_path, server.socket_path().c_str(), sizeof(addr.sun_path) - 1);
            EXPECT_EQ(::connect(silent_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);

            std::vector<std::thread> clients;
            std::atomic<int> ok_pings{0};
            for (int t = 0; t < 4; ++t) {
                clients.emplace_back([&]() {
                    for (int k = 0; k < 8; ++k) {
                        JsonValue preq = JsonValue::object();
                        preq.set("cmd", "PING");
                        JsonValue presp;
                        if (send_req(preq, presp) && presp.find("ok") && presp.find("ok")->as_bool() &&
                            presp.find("pong") && presp.find("pong")->as_bool()) {
                            ok_pings.fetch_add(1);
                        }
                    }
                });
            }
            for (auto& th : clients) th.join();
            EXPECT_EQ(ok_pings.load(), 32);
        }

        auto t_stop0 = std::chrono::steady_clock::now();
        server.request_stop();
        srv_thread.join();
        auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - t_stop0)
                           .count();
        ::close(silent_fd);
        EXPECT_TRUE(stop_ms < 500);

        // Socket file should be unlinked cleanly after shutdown.
        EXPECT_FALSE(std::filesystem::exists(server.socket_path()));
    }

    return omarchy::face::test::g_failures == 0 ? 0 : 1;
}
