// TCI Bridge: Hamlib/USB radio  ->  TCI 2.1 server.   C++ port of TCI-bridge.py
#include <signal.h>

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>

#include "include/audio.h"
#include "include/config.h"
#include "include/log.h"
#include "include/platform.h"
#include "include/process.h"
#include "include/rig.h"
#include "include/server.h"
#include "include/state.h"
#include "include/tci.h"
#include "include/util.h"
#include "include/webui.h"

#ifndef TCI_BRIDGE_VERSION
#define TCI_BRIDGE_VERSION "dev"
#endif

namespace {

Server* g_server = nullptr;
void on_signal(int) { if (g_server) g_server->stop(); }
void on_sigusr1(int) {
    LogLevel next = (tci_get_log_level() == LogLevel::Debug) ? LogLevel::Info : LogLevel::Debug;
    tci_set_log_level(next);
}

struct Options {
    std::string host = "0.0.0.0";
    int port = 50001;
    int web_port = 58080;
    std::string config_dir;
    bool debug = false;
};

void print_usage() {
    std::printf(
        "TCI Bridge %s - Hamlib USB radio to TCI 2.1 bridge\n"
        "Usage: tci-bridge [--host ADDR] [--port N] [--web-port N] [--config-dir DIR]\n"
        "  --host ADDR        IPv4 address to listen on (default 0.0.0.0)\n"
        "  --port N           TCI WebSocket port (default 50001)\n"
        "  --web-port N       Setup web page port (default 58080)\n"
        "  --config-dir DIR   Where config.json lives (default: platform-specific)\n",
        TCI_BRIDGE_VERSION);
}

// Accepts both "--port 50001" and "--port=50001".
bool parse_args(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i], val;
        bool has_val = false;
        if (size_t eq = a.find('='); a.rfind("--", 0) == 0 && eq != std::string::npos) {
            val = a.substr(eq + 1);
            a = a.substr(0, eq);
            has_val = true;
        }
        auto need = [&]() -> bool {
            if (has_val) return true;
            if (i + 1 < argc) { val = argv[++i]; return true; }
            std::fprintf(stderr, "Missing value for %s\n", a.c_str());
            return false;
        };
        auto port_val = [&](int& dst) -> bool {
            auto v = util::parse_int(val);
            if (!v || *v < 1 || *v > 65535) { std::fprintf(stderr, "Invalid port '%s'\n", val.c_str()); return false; }
            dst = static_cast<int>(*v);
            return true;
        };
        if (a == "--help" || a == "-h") { print_usage(); std::exit(0); }
        else if (a == "--version") { std::printf("%s\n", TCI_BRIDGE_VERSION); std::exit(0); }
        else if (a == "--host") { if (!need()) return false; o.host = val; }
        else if (a == "--port") { if (!need() || !port_val(o.port)) return false; }
        else if (a == "--web-port") { if (!need() || !port_val(o.web_port)) return false; }
        else if (a == "--config-dir") { if (!need()) return false; o.config_dir = val; }
        else if (a == "--debug") { o.debug = true; }
        else { std::fprintf(stderr, "Unknown option: %s\n", a.c_str()); print_usage(); return false; }
    }
    return true;
}

// Announce the service on the local network (_tci._tcp) so clients can find it without typing an IP.
// Uses the OS's own tool: dns-sd on macOS, avahi-publish-service on Linux (package avahi-utils).
bool start_mdns(Process& proc, const std::string& rig_name, int tci_port, int web_port) {
    const std::string svc = "TCI Bridge (" + platform::short_hostname() + ")";
    const std::string rig_txt = "rig=" + rig_name, web_txt = "webport=" + std::to_string(web_port);
    std::vector<std::string> cmd;
    if (platform::is_macos()) {
        std::string b = platform::find_binary("dns-sd");
        if (b.empty()) return false;
        cmd = {b, "-R", svc, "_tci._tcp", "local", std::to_string(tci_port), rig_txt, web_txt};
    } else {
        std::string b = platform::find_binary("avahi-publish-service");
        if (b.empty()) return false;
        cmd = {b, svc, "_tci._tcp", std::to_string(tci_port), rig_txt, web_txt};
    }
    LOG_INFO("Advertising mDNS: %s", cmd[0].c_str());
    return proc.start(cmd);
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    if (!parse_args(argc, argv, opt)) return 2;
    
    if (opt.debug) tci_set_log_level(LogLevel::Debug);
    ::signal(SIGUSR1, on_sigusr1);
    ::signal(SIGPIPE, SIG_IGN);   // a vanished client must not kill the daemon

    if (opt.config_dir.empty()) opt.config_dir = platform::default_config_dir();
    if (!platform::make_dirs(opt.config_dir)) {
        LOG_ERROR("Cannot create config directory %s", opt.config_dir.c_str());
        return 1;
    }
    const std::string config_path = opt.config_dir + "/config.json";
    BridgeConfig cfg = BridgeConfig::load(config_path);
    LOG_INFO("TCI Bridge %s starting (config: %s)", TCI_BRIDGE_VERSION, config_path.c_str());

    std::vector<RigEntry> rigs = list_hamlib_rigs();
    LOG_INFO("Hamlib reports %zu supported radios", rigs.size());

    Server server;
    g_server = &server;
    if (!server.listen_web(opt.host, opt.web_port)) return 1;
    LOG_INFO("Web Config UI listening on http://%s:%d", opt.host.c_str(), opt.web_port);
    if (!server.listen_tci(opt.host, opt.port)) return 1;
    LOG_INFO("TCI 2.1 Server listening on ws://%s:%d", opt.host.c_str(), opt.port);

    RadioState state;
    RigController rig(cfg, state, server);
    AudioBridge audio(cfg, state, server);
    TciBridge bridge(cfg, config_path, server, rig, audio, state);
    WebUi web(bridge, std::move(rigs));

    server.on_http = [&](const HttpRequest& r) { return web.handle(r); };
    server.on_ws_open = [&](ClientId id) { bridge.on_client_open(id); };
    server.on_ws_close = [&](ClientId id) { bridge.on_client_close(id); };
    server.on_ws_text = [&](ClientId id, const std::string& m) { bridge.on_text(id, m); };
    server.on_ws_binary = [&](ClientId id, const uint8_t* d, size_t n) { bridge.on_binary(id, d, n); };

    ::signal(SIGINT, on_signal);
    ::signal(SIGTERM, on_signal);

    Process mdns;
    start_mdns(mdns, cfg.rig_name, opt.port, opt.web_port);

    rig.start();
    audio.start();
    server.run();

    LOG_INFO("Shutting down");
    audio.shutdown();
    rig.shutdown();   // releases PTT if needed, then stops rigctld
    mdns.terminate();
    return 0;
}

