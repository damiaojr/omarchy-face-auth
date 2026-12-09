#include "core/json.hpp"
#include "core/protocol.hpp"
#include "core/store.hpp"

#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

namespace {

using namespace omarchy::face;

void print_usage(const char* argv0) {
    std::cerr << "Usage: " << argv0 << " [--socket <path>] <command> [options]\n\n"
              << "Commands:\n"
              << "  ping [--json]\n"
              << "  status [--user <u>] [--json]\n"
              << "  list [--user <u>] [--json]\n"
              << "  verify [--user <u>] [--json]\n"
              << "  diagnose [--user <u>] [--json]\n"
              << "  enroll [--user <u>] [--label <l>] [--samples <n>] [--json]\n"
              << "  delete <id> [--user <u>] [--json]\n"
              << "  clear [--user <u>] [--json]\n"
              << "  set-enabled <true|false> [--json]\n\n"
              << "Exit codes:\n"
              << "  0  Success / face matched\n"
              << "  1  Rejected / error\n"
              << "  2  Unavailable / disabled / lid closed / daemon unreachable\n";
}

bool is_unavailable_status(std::string_view status) {
    return status == "disabled" ||
           status == "lid_closed" ||
           status == "camera_not_found" ||
           status == "strobe_unavailable" ||
           status == "camera_busy" ||
           status == "models_unavailable" ||
           status == "no_templates" ||
           status == "permission_denied" ||
           status == "daemon_unreachable";
}

int exit_code_for_response(const JsonValue& resp, bool is_verify) {
    bool ok = false;
    if (const auto* v = resp.find("ok"); v && v->is_bool()) ok = v->as_bool();
    std::string status;
    if (const auto* s = resp.find("status"); s && s->is_string()) status = s->as_string();

    if (is_verify) {
        bool matched = false;
        if (const auto* m = resp.find("matched"); m && m->is_bool()) matched = m->as_bool();
        if (ok && matched) return 0;
        if (is_unavailable_status(status)) return 2;
        return 1;
    }

    if (ok) return 0;
    if (is_unavailable_status(status)) return 2;
    return 1;
}

void print_human_response(const std::string& subcmd, const JsonValue& resp) {
    bool ok = false;
    if (const auto* v = resp.find("ok"); v && v->is_bool()) ok = v->as_bool();
    std::string status;
    if (const auto* s = resp.find("status"); s && s->is_string()) status = s->as_string();

    if (!ok) {
        std::string err;
        if (const auto* e = resp.find("error"); e && e->is_string()) err = e->as_string();
        std::cerr << status << (err.empty() ? "" : (": " + err)) << "\n";
        return;
    }

    if (subcmd == "ping") {
        std::cout << "pong\n";
        return;
    }

    if (subcmd == "status") {
        auto bstr = [&](const char* k) -> const char* {
            const auto* v = resp.find(k);
            return (v && v->is_bool() && v->as_bool()) ? "yes" : "no";
        };
        std::cout << "enabled:          " << bstr("enabled") << "\n";
        std::cout << "lid_closed:       " << bstr("lid_closed") << "\n";
        std::cout << "camera_available: " << bstr("camera_available");
        if (const auto* cs = resp.find("camera_status"); cs && cs->is_string()) {
            std::cout << " (" << cs->as_string() << ")";
        }
        std::cout << "\n";
        std::cout << "strobe_available: " << bstr("strobe_available") << "\n";
        std::cout << "models_loaded:    " << bstr("models_loaded") << "\n";
        if (const auto* t = resp.find("threshold"); t && t->is_number()) {
            std::cout << "threshold:        " << std::fixed << std::setprecision(2)
                      << t->as_double() << "\n";
        }
        if (const auto* u = resp.find("user"); u && u->is_string()) {
            std::cout << "user:             " << u->as_string() << "\n";
        }
        if (const auto* c = resp.find("enrolled_count"); c && c->is_int()) {
            std::cout << "enrolled_count:   " << c->as_int() << "\n";
        }
        return;
    }

    auto get_str = [](const JsonValue& obj, const char* k) -> std::string {
        const auto* v = obj.find(k);
        return (v && v->is_string()) ? v->as_string() : std::string{};
    };
    auto get_double = [](const JsonValue& obj, const char* k) -> double {
        const auto* v = obj.find(k);
        return (v && v->is_number()) ? v->as_double() : 0.0;
    };
    auto get_int = [](const JsonValue& obj, const char* k) -> int64_t {
        const auto* v = obj.find(k);
        return (v && v->is_int()) ? v->as_int() : 0;
    };
    auto get_bool = [](const JsonValue& obj, const char* k) -> bool {
        const auto* v = obj.find(k);
        return (v && v->is_bool()) ? v->as_bool() : false;
    };

    if (subcmd == "list") {
        const auto* tpls = resp.find("templates");
        if (!tpls || !tpls->is_array() || tpls->as_array().empty()) {
            std::cout << "No face templates enrolled.\n";
            return;
        }
        for (const auto& t : tpls->as_array()) {
            if (!t.is_object()) continue;
            std::string id = get_str(t, "id");
            std::string label = get_str(t, "label");
            std::string created = get_str(t, "created_at");
            double qual = get_double(t, "quality");
            std::cout << id << "\t" << label << "\t" << created
                      << "\tquality=" << std::fixed << std::setprecision(3) << qual << "\n";
        }
        return;
    }

    if (subcmd == "verify") {
        double score = get_double(resp, "score");
        int64_t lat = get_int(resp, "latency_ms");
        std::string label = get_str(resp, "label");
        std::cout << "Matched (" << label << ", score=" << std::fixed << std::setprecision(3)
                  << score << ", latency=" << lat << "ms)\n";
        return;
    }

    if (subcmd == "diagnose") {
        std::cout << "frames_read:      " << get_int(resp, "frames_read")
                  << " (err=" << get_int(resp, "error_buffers_skipped")
                  << ", seq_gaps=" << get_int(resp, "seq_gaps")
                  << ", low_delta=" << get_int(resp, "low_delta_skips") << ")\n";
        std::cout << "pairs_emitted:    " << get_int(resp, "pairs_emitted")
                  << " (exposure=" << get_int(resp, "final_exposure") << ")\n";
        std::cout << std::fixed << std::setprecision(1)
                  << "ir_stats:         lit_mean=" << get_double(resp, "lit_mean")
                  << " dark_mean=" << get_double(resp, "dark_mean")
                  << " lit_p95=" << get_double(resp, "lit_p95")
                  << " diff_mean=" << get_double(resp, "diff_mean")
                  << " diff_p99=" << get_double(resp, "diff_p99") << "\n";
        std::cout << std::fixed << std::setprecision(3)
                  << "linear_detect:    max_score=" << get_double(resp, "linear_max_score")
                  << " faces=" << get_int(resp, "linear_faces") << "\n";
        std::cout << std::fixed << std::setprecision(3)
                  << "gamma_detect:     max_score=" << get_double(resp, "gamma_max_score")
                  << " faces=" << get_int(resp, "gamma_faces") << "\n";
        std::string derr = get_str(resp, "last_detect_error");
        if (!derr.empty()) {
            std::cout << "last_detect_err:  " << derr << "\n";
        }
        return;
    }

    if (subcmd == "enroll") {
        const auto* tpl = resp.find("template");
        std::string id = (tpl && tpl->is_object()) ? get_str(*tpl, "id") : std::string{};
        std::string label = (tpl && tpl->is_object()) ? get_str(*tpl, "label") : std::string{};
        int64_t samples = get_int(resp, "samples_captured");
        std::cout << "Enrolled template " << id << " (label=" << label
                  << ", samples=" << samples << ")\n";
        return;
    }

    if (subcmd == "delete") {
        std::string id = get_str(resp, "id");
        std::cout << "Deleted template " << id << "\n";
        return;
    }

    if (subcmd == "clear") {
        int64_t n = get_int(resp, "removed_count");
        std::cout << "Cleared " << n << " template(s)\n";
        return;
    }

    if (subcmd == "set-enabled") {
        bool en = get_bool(resp, "enabled");
        std::cout << "Face authentication " << (en ? "enabled" : "disabled") << "\n";
        return;
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::string socket_path = kDefaultSocketPath;
    if (const char* env_sock = std::getenv("OMARCHY_FACE_SOCKET"); env_sock && *env_sock) {
        socket_path = env_sock;
    }

    bool json_output = false;
    std::optional<std::string> user;
    std::optional<std::string> label;
    std::optional<int> samples;
    std::vector<std::string> positional;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 0;
        } else if (arg == "--socket" && i + 1 < argc) {
            socket_path = argv[++i];
        } else if (arg == "--json") {
            json_output = true;
        } else if (arg == "--user" && i + 1 < argc) {
            user = argv[++i];
        } else if (arg == "--label" && i + 1 < argc) {
            label = argv[++i];
        } else if (arg == "--samples" && i + 1 < argc) {
            try {
                samples = std::stoi(argv[++i]);
            } catch (...) {
                std::cerr << "Invalid integer for --samples\n";
                return 1;
            }
        } else if (!arg.empty() && arg[0] == '-') {
            std::cerr << "Unknown or incomplete option: " << arg << "\n";
            print_usage(argv[0]);
            return 1;
        } else {
            positional.push_back(std::move(arg));
        }
    }

    if (positional.empty()) {
        print_usage(argv[0]);
        return 1;
    }

    const std::string& subcmd = positional[0];
    JsonValue req = JsonValue::object();

    if (subcmd == "ping") {
        req.set("cmd", "PING");
    } else if (subcmd == "status") {
        req.set("cmd", "STATUS");
        if (user.has_value()) req.set("user", *user);
    } else if (subcmd == "list") {
        req.set("cmd", "LIST");
        if (user.has_value()) req.set("user", *user);
    } else if (subcmd == "verify") {
        req.set("cmd", "VERIFY");
        if (user.has_value()) req.set("user", *user);
    } else if (subcmd == "diagnose") {
        req.set("cmd", "DIAGNOSE");
        if (user.has_value()) req.set("user", *user);
    } else if (subcmd == "enroll") {
        req.set("cmd", "ENROLL");
        if (user.has_value()) req.set("user", *user);
        if (label.has_value()) req.set("label", *label);
        if (samples.has_value()) req.set("samples", *samples);
    } else if (subcmd == "delete") {
        if (positional.size() < 2) {
            std::cerr << "delete requires <id>\n";
            return 1;
        }
        req.set("cmd", "DELETE");
        req.set("id", positional[1]);
        if (user.has_value()) req.set("user", *user);
    } else if (subcmd == "clear") {
        req.set("cmd", "CLEAR");
        if (user.has_value()) req.set("user", *user);
    } else if (subcmd == "set-enabled") {
        if (positional.size() < 2) {
            std::cerr << "set-enabled requires <true|false>\n";
            return 1;
        }
        const std::string& val = positional[1];
        bool enabled = false;
        if (val == "true" || val == "1" || val == "on") {
            enabled = true;
        } else if (val == "false" || val == "0" || val == "off") {
            enabled = false;
        } else {
            std::cerr << "set-enabled expects true or false\n";
            return 1;
        }
        req.set("cmd", "SET_ENABLED");
        req.set("enabled", enabled);
    } else {
        std::cerr << "Unknown command: " << subcmd << "\n";
        print_usage(argv[0]);
        return 1;
    }

    JsonValue resp;
    std::string err;
    int timeout_ms = (subcmd == "enroll") ? 25000 : 10000;
    if (!send_unix_json_request(socket_path, req, resp, err, timeout_ms)) {
        JsonValue fail = JsonValue::object();
        fail.set("ok", false);
        fail.set("status", "daemon_unreachable");
        fail.set("error", err);
        if (json_output) {
            std::cout << serialize_json(fail, true) << "\n";
        } else {
            std::cerr << "daemon_unreachable: " << err << "\n";
        }
        return 2;
    }

    if (json_output) {
        std::cout << serialize_json(resp, true) << "\n";
    } else {
        print_human_response(subcmd, resp);
    }

    return exit_code_for_response(resp, subcmd == "verify");
}
