#include "include/rig.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <regex>

#include "include/log.h"
#include "include/platform.h"
#include "include/process.h"
#include "include/util.h"

namespace {
struct ModePair { const char* tci; const char* hamlib; };
const ModePair kTciToHamlib[] = {
    {"lsb", "LSB"}, {"usb", "USB"}, {"am", "AM"}, {"cw", "CW"}, {"rtty", "RTTY"},
    {"fm", "FM"}, {"cwr", "CWR"}, {"rttyr", "RTTYR"}, {"digl", "PKTLSB"}, {"digu", "PKTUSB"},
};
const ModePair kHamlibToTci[] = {
    {"DATA-L", "digl"}, {"DATA-U", "digu"}, {"DATA-R", "digl"},
    {"LSB", "lsb"}, {"USB", "usb"}, {"AM", "am"}, {"CW", "cw"}, {"RTTY", "rtty"},
    {"FM", "fm"}, {"CWR", "cwr"}, {"RTTYR", "rttyr"}, {"PKTLSB", "digl"}, {"PKTUSB", "digu"},
};
}  // namespace

std::string tci_to_hamlib_mode(const std::string& m) {
    for (const auto& p : kTciToHamlib) if (m == p.tci) return p.hamlib;
    return "";
}

std::string hamlib_to_tci_mode(const std::string& m) {
    for (const auto& p : kHamlibToTci) if (m == p.hamlib) return p.tci;
    return "";
}

std::vector<RigEntry> list_hamlib_rigs() {
    const std::vector<RigEntry> fallback = {{1, "Hamlib", "Dummy"}};
    const std::string rigctl = platform::find_binary("rigctl");
    if (rigctl.empty()) return {{1, "Hamlib", "Dummy (Hamlib not installed in PATH)"}};
    auto out = run_capture({rigctl, "-l"});
    if (!out) { LOG_ERROR("Error listing Hamlib rigs"); return fallback; }

    // Lines look like: " 1035  Yaesu   FT-991A   20240501.0   Stable   RIG_MODEL_FT991"
    static const std::regex re(R"(^\s*(\d+)\s+(\S+)\s+(.+?)\s+\d{8})");
    std::vector<RigEntry> rigs;
    size_t start = 0;
    while (start < out->size()) {
        size_t nl = out->find('\n', start);
        std::string line = out->substr(start, nl == std::string::npos ? std::string::npos : nl - start);
        start = nl == std::string::npos ? out->size() : nl + 1;
        std::smatch m;
        if (std::regex_search(line, m, re)) rigs.push_back({std::stoi(m[1]), m[2], util::trim(m[3])});
    }
    if (rigs.empty()) return fallback;
    std::sort(rigs.begin(), rigs.end(), [](const RigEntry& a, const RigEntry& b) {
        std::string am = util::to_lower(a.mfg), bm = util::to_lower(b.mfg);
        if (am != bm) return am < bm;
        return util::to_lower(a.model) < util::to_lower(b.model);
    });
    return rigs;
}


namespace {

constexpr int kPollIntervalMs = 350;      // how often frequency/mode are read from the radio
constexpr int kReplyTimeoutMs = 1000;     // max wait for one line from rigctld (the Python used 500 ms)
constexpr int kReconnectDelayMs = 3000;
constexpr int64_t kPollHoldoffMs = 700;   // after we set freq/mode, ignore poll results for a moment (see apply_poll)

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Queued commands of the same kind replace each other: if you spin the VFO knob in the app, only the final
// frequency matters. PTT (T) is never coalesced because its order is important.
std::string coalesce_key(const std::string& cmd) {
    if (cmd.rfind("F ", 0) == 0) return "F";
    if (cmd.rfind("M ", 0) == 0) return "M";
    if (cmd.rfind("L RFPOWER", 0) == 0) return "L RFPOWER";
    return "";
}

std::string one_line(std::string s) {
    s = util::trim(s);
    for (char& c : s) if (c == '\n' || c == '\r') c = '|';
    return s;
}

int tcp_connect_local(int port) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    ::fcntl(fd, F_SETFD, ::fcntl(fd, F_GETFD, 0) | FD_CLOEXEC);
    ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    sockaddr_in sa;
    std::memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(static_cast<uint16_t>(port));
    ::inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
    int rc = ::connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa);
    if (rc != 0 && errno == EINPROGRESS) {
        pollfd p{fd, POLLOUT, 0};
        int err = 0;
        socklen_t el = sizeof err;
        if (::poll(&p, 1, 200) == 1 && ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && err == 0) rc = 0;
    }
    if (rc != 0) { ::close(fd); return -1; }
    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    return fd;
}

}  // namespace

RigController::RigController(const BridgeConfig& cfg, RadioState& state, Server& server)
    : cfg_(cfg), state_(state), server_(server) {}

RigController::~RigController() { shutdown(); }

void RigController::start() {
    if (!worker_.joinable()) worker_ = std::thread([this] { worker_main(); });
}

void RigController::shutdown() {
    if (!worker_.joinable()) return;
    // Never leave the transmitter keyed when the program goes away.
    if (connected_ && (state_.tx || state_.tune)) {
        LOG_WARN("Shutting down while transmitting: releasing PTT");
        enqueue("T 0");
    }
    { std::lock_guard<std::mutex> lock(mu_); quit_ = true; }
    cv_.notify_all();
    worker_.join();
}

void RigController::set_config(const BridgeConfig& cfg) {
    std::lock_guard<std::mutex> lock(mu_);
    cfg_ = cfg;
    retry_logged_ = false;  // allow logging again if user changed settings
}

void RigController::restart() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        restart_req_ = true;
        retry_logged_ = false;
    }
    cv_.notify_all();
}

std::string RigController::status_text() const {
    std::lock_guard<std::mutex> lock(mu_);
    return status_;
}

void RigController::set_status(const std::string& s) {
    std::lock_guard<std::mutex> lock(mu_);
    status_ = s;
}

void RigController::enqueue(const std::string& cmd) {
    if (!connected_) return;   // like the Python version: commands for a disconnected radio are dropped, never replayed later
    {
        std::lock_guard<std::mutex> lock(mu_);
        const std::string key = coalesce_key(cmd);
        if (!key.empty())
            queue_.erase(std::remove_if(queue_.begin(), queue_.end(), [&](const std::string& q) { return coalesce_key(q) == key; }),
                         queue_.end());
        queue_.push_back(cmd);
    }
    cv_.notify_all();
}

// ---------------- commands from the server thread ----------------

void RigController::set_freq(long long hz) {
    state_.vfo_a = hz;
    ++set_gen_;
    last_set_ms_ = now_ms();
    enqueue("F " + std::to_string(hz));
}

void RigController::set_mode(const std::string& tci_mode) {
    const std::string m = util::to_lower(tci_mode);
    const std::string hl = tci_to_hamlib_mode(m);
    if (hl.empty()) return;
    state_.mode = m;
    ++set_gen_;
    last_set_ms_ = now_ms();
    enqueue("M " + hl + " -1");
}

void RigController::set_ptt(bool on) {
    state_.tx = on;
    enqueue(on ? "T 1" : "T 0");
}

void RigController::set_tune(bool on) {
    state_.tune = on;
    enqueue(on ? "T 3" : "T 0");
}

void RigController::set_drive(int percent) {
    state_.drive = std::max(0, std::min(100, percent));
    char buf[48];
    std::snprintf(buf, sizeof buf, "L RFPOWER %.2f", state_.drive / 100.0);
    enqueue(buf);
}

// Runs on the server thread. The poll may have been started before our last freq/mode change was executed, or the
// radio may still report the old value for a moment; applying such a stale reading would make the displayed
// frequency flicker back. (The Python version had this race.)
void RigController::apply_poll(uint64_t gen, std::optional<long long> freq, const std::string& tci_mode) {
    if (set_gen_ != gen) return;
    if (now_ms() - last_set_ms_ < kPollHoldoffMs) return;
    if (freq && *freq != state_.vfo_a) {
        state_.vfo_a = *freq;
        server_.broadcast_text("vfo:0,0," + std::to_string(*freq) + ";");
    }
    if (!tci_mode.empty() && tci_mode != state_.mode) {
        state_.mode = tci_mode;
        server_.broadcast_text("modulation:0," + tci_mode + ";");
    }
}

// ---------------- worker thread ----------------

bool RigController::wait_for_work(int64_t until_ms) {
    std::unique_lock<std::mutex> lock(mu_);
    const int64_t wait = std::max<int64_t>(0, until_ms - now_ms());
    cv_.wait_for(lock, std::chrono::milliseconds(wait), [&] { return quit_ || restart_req_ || !queue_.empty(); });
    return !quit_ && !restart_req_;
}

void RigController::worker_main() {
    int64_t next_poll = 0;
    for (;;) {
        bool quit, restart;
        {
            std::lock_guard<std::mutex> lock(mu_);
            quit = quit_;
            restart = restart_req_;
            restart_req_ = false;
        }
        if (restart) disconnect();   // reconnect below, with the new settings

        if (!connected_) {
            if (quit) break;
            connect_rigctld();
            if (!connected_) {
                const int64_t until = now_ms() + kReconnectDelayMs;
                while (wait_for_work(until) && now_ms() < until) {}
            }
            next_poll = 0;
            continue;
        }

        // Run everything queued, oldest first.
        for (;;) {
            std::string cmd;
            {
                std::lock_guard<std::mutex> lock(mu_);
                if (queue_.empty()) break;
                cmd = queue_.front();
                queue_.pop_front();
            }
            auto reply = send_cmd(cmd);
            if (!connected_) break;
            if (!reply.empty() && reply.back().rfind("RPRT ", 0) == 0 && reply.back() != "RPRT 0")
                LOG_WARN("Radio rejected '%s' (%s)", cmd.c_str(), reply.back().c_str());
        }
        if (!connected_) continue;
        if (quit) break;

        if (now_ms() >= next_poll) {
            poll_rig();
            next_poll = now_ms() + kPollIntervalMs;
        }
        wait_for_work(next_poll);
    }
    disconnect();
}

void RigController::connect_rigctld() {
    disconnect();   // clean slate: kill any old rigctld, close the old socket
    { std::lock_guard<std::mutex> lock(mu_); queue_.clear(); }

    BridgeConfig cfg;
    { std::lock_guard<std::mutex> lock(mu_); cfg = cfg_; }

    auto log_connect_error_once = [&](const std::string& msg) {
        set_status(msg);
        if (!retry_logged_) {
            LOG_ERROR("%s", msg.c_str());
            retry_logged_ = true;
        }
    };

    const std::string rigctld = platform::find_binary("rigctld");
    if (rigctld.empty()) {
        log_connect_error_once("Error: rigctld not found (install hamlib)");
        return;
    }

    std::vector<std::string> cmd = {rigctld, "-m", std::to_string(cfg.rig_model), "-t", std::to_string(cfg.rigctld_port),
                                    "-T", "127.0.0.1"};
    if (cfg.rig_model != 1 && !cfg.serial_port.empty()) {
        cmd.push_back("-r"); cmd.push_back(cfg.serial_port);
        cmd.push_back("-s"); cmd.push_back(std::to_string(cfg.baud_rate));
    }
    if (!cfg.ptt_type.empty() && cfg.ptt_type != "RIG") { cmd.push_back("-P"); cmd.push_back(cfg.ptt_type); }

    if (!proc_.start(cmd, /*capture_stderr=*/true)) {
        log_connect_error_once("Connection failed: could not start rigctld");
        return;
    }

    for (int i = 0; i < 16; ++i) {   // wait up to 4 s for rigctld to start accepting connections
        {
            std::unique_lock<std::mutex> lock(mu_);
            cv_.wait_for(lock, std::chrono::milliseconds(250), [&] { return quit_ || restart_req_; });
            if (quit_ || restart_req_) { lock.unlock(); disconnect(); return; }
        }
        if (!proc_.running()) {
            const std::string err = one_line(proc_.read_stderr());
            log_connect_error_once("rigctld exited: " + (err.empty() ? std::string("check serial port") : err));
            return;
        }
        sock_ = tcp_connect_local(cfg.rigctld_port);
        if (sock_ >= 0) break;
    }
    if (sock_ < 0) {
        log_connect_error_once("Timed out waiting for rigctld");
        disconnect();
        return;
    }

    rbuf_.clear();

    // Verify the radio itself is powered on and responding over CAT/CI-V
    // (USB-powered UART bridges stay alive even when the transceiver is off).
    connected_ = true;  // temporarily true so send_cmd() can talk to sock_
    auto probe = send_cmd("f");
    if (!connected_ || probe.empty()) {
        // send_cmd() already set connected_ = false and retry_logged_ = true
        disconnect();
        return;
    }
    was_connected_ = true;
    retry_logged_ = false;

    std::string conn_info = cfg.rig_name;
    if (cfg.rig_model != 1 && !cfg.serial_port.empty()) {
        conn_info += " on " + cfg.serial_port + " @ " + std::to_string(cfg.baud_rate);
    }
    set_status("Connected (" + cfg.rig_name + ")");
    LOG_INFO("Rig connected: %s", conn_info.c_str());
}

void RigController::disconnect() {
    connected_ = false;
    was_connected_ = false;
    if (sock_ >= 0) { ::close(sock_); sock_ = -1; }
    rbuf_.clear();
    proc_.terminate();
}

bool RigController::write_all(const std::string& data) {
    size_t sent = 0;
    while (sent < data.size()) {
        ssize_t n = ::send(sock_, data.data() + sent, data.size() - sent, 0);
        if (n > 0) { sent += static_cast<size_t>(n); continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            pollfd p{sock_, POLLOUT, 0};
            if (::poll(&p, 1, kReplyTimeoutMs) <= 0) return false;
            continue;
        }
        return false;
    }
    return true;
}

RigController::ReadResult RigController::read_line(std::string& out, int timeout_ms) {
    const int64_t deadline = now_ms() + timeout_ms;
    for (;;) {
        size_t nl = rbuf_.find('\n');
        if (nl != std::string::npos) {
            out = util::trim(rbuf_.substr(0, nl));
            rbuf_.erase(0, nl + 1);
            return ReadResult::Line;
        }
        const int64_t left = deadline - now_ms();
        if (left <= 0) return ReadResult::Timeout;
        pollfd p{sock_, POLLIN, 0};
        int rc = ::poll(&p, 1, static_cast<int>(left));
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0) return ReadResult::Timeout;
        char buf[1024];
        ssize_t n = ::recv(sock_, buf, sizeof buf, 0);
        if (n > 0) rbuf_.append(buf, static_cast<size_t>(n));
        else if (n == 0) return ReadResult::Closed;
        else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) return ReadResult::Closed;
    }
}

// Sends one rigctld command and collects its reply, using the same end-of-reply rules as the Python version:
//   "f" and "t": one line.   "m": two lines (mode, passband).   anything else: until a "RPRT n" line.
std::vector<std::string> RigController::send_cmd(const std::string& raw) {
    std::vector<std::string> lines;
    if (!connected_ || sock_ < 0) return lines;
    const std::string cmd = util::trim(raw);
    rbuf_.clear();

    const char* problem = nullptr;
    if (!write_all(cmd + "\n")) {
        problem = "write failed";
    } else {
        for (;;) {
            std::string txt;
            ReadResult r = read_line(txt, kReplyTimeoutMs);
            if (r == ReadResult::Timeout) { problem = "timed out waiting for the radio"; break; }
            if (r == ReadResult::Closed) { problem = "rigctld closed the connection"; break; }
            lines.push_back(txt);
            if (txt.rfind("RPRT ", 0) == 0) break;
            if ((cmd == "f" || cmd == "t") && lines.size() == 1) break;
            if (cmd == "m" && lines.size() == 2) break;
        }
    }
    if (problem) {
        if (connected_ && was_connected_) {
            LOG_WARN("Rig disconnected: %s (command '%s')", problem, cmd.c_str());
        }
        connected_ = false;
        was_connected_ = false;
        retry_logged_ = true; // remain silent while retrying until rig returns
        set_status("Disconnected from rig");
        lines.clear();
    }
    return lines;
}

void RigController::poll_rig() {
    const uint64_t gen = set_gen_;

    std::optional<long long> freq;
    auto f_res = send_cmd("f");
    if (!connected_) return;
    if (!f_res.empty() && util::is_digits(f_res[0])) freq = util::parse_int(f_res[0]);

    std::string tci_mode;
    auto m_res = send_cmd("m");
    if (!connected_) return;
    if (!m_res.empty() && m_res[0].rfind("RPRT", 0) != 0) tci_mode = hamlib_to_tci_mode(util::to_lower(m_res[0]).empty() ? "" : [&] {
        std::string u = m_res[0];
        for (char& c : u) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        return u;
    }());

    if (freq || !tci_mode.empty())
        server_.post([this, gen, freq, tci_mode] { apply_poll(gen, freq, tci_mode); });
}
