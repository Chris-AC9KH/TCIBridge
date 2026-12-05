#include "include/server.h"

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
#include <cstring>

#include "include/log.h"
#include "include/util.h"

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0   // macOS: SIGPIPE is ignored globally in main()
#endif

namespace {

constexpr size_t kMaxHead = 16 * 1024;
constexpr size_t kMaxBody = 64 * 1024;
constexpr size_t kMaxWsMessage = 1u << 20;     // 1 MiB; real TCI frames are ~16 KB
constexpr size_t kMaxOutBuffer = 4u << 20;     // a client that falls 4 MiB behind gets dropped
constexpr size_t kMaxConns = 64;
constexpr int64_t kIdleMs = 10000;             // HTTP / handshake connections must finish within 10 s
const char* kWsGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void set_cloexec(int fd) { ::fcntl(fd, F_SETFD, ::fcntl(fd, F_GETFD, 0) | FD_CLOEXEC); }

bool set_nonblocking(int fd) {
    int fl = ::fcntl(fd, F_GETFL, 0);
    return fl >= 0 && ::fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0;
}

const char* reason_phrase(int s) {
    switch (s) {
        case 101: return "Switching Protocols";
        case 200: return "OK";
        case 303: return "See Other";
        case 400: return "Bad Request";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 413: return "Payload Too Large";
        case 426: return "Upgrade Required";
        default:  return "Error";
    }
}

std::string make_frame(int opcode, const void* data, size_t n) {
    std::string f;
    f.reserve(n + 10);
    f.push_back(static_cast<char>(0x80 | opcode));   // FIN + opcode; server frames are never masked
    if (n < 126) {
        f.push_back(static_cast<char>(n));
    } else if (n <= 0xFFFF) {
        f.push_back(126);
        f.push_back(static_cast<char>(n >> 8));
        f.push_back(static_cast<char>(n & 0xFF));
    } else {
        f.push_back(127);
        for (int i = 7; i >= 0; --i) f.push_back(static_cast<char>((static_cast<uint64_t>(n) >> (i * 8)) & 0xFF));
    }
    f.append(static_cast<const char*>(data), n);
    return f;
}

// 1 = complete head parsed, 0 = need more data, -1 = malformed/too large
int parse_head(const std::string& in, HttpRequest& req, size_t& head_len) {
    size_t end = in.find("\r\n\r\n");
    if (end == std::string::npos) return in.size() > kMaxHead ? -1 : 0;
    if (end > kMaxHead) return -1;
    head_len = end + 4;

    std::vector<std::string> lines = util::split(in.substr(0, end), '\n');
    for (std::string& l : lines) if (!l.empty() && l.back() == '\r') l.pop_back();
    if (lines.empty()) return -1;

    std::vector<std::string> parts = util::split(lines[0], ' ');
    if (parts.size() < 2 || parts[0].empty()) return -1;
    req.method = parts[0];
    std::string target = parts[1];
    size_t q = target.find('?');
    req.path = target.substr(0, q);
    req.query = q == std::string::npos ? "" : target.substr(q + 1);
    for (size_t i = 1; i < lines.size(); ++i) {
        size_t c = lines[i].find(':');
        if (c == std::string::npos) continue;
        req.headers[util::to_lower(util::trim(lines[i].substr(0, c)))] = util::trim(lines[i].substr(c + 1));
    }
    return 1;
}

bool header_has_token(const HttpRequest& r, const char* name, const char* token) {
    auto it = r.headers.find(name);
    return it != r.headers.end() && util::to_lower(it->second).find(token) != std::string::npos;
}

}  // namespace

struct Server::Conn {
    int fd = -1;
    ClientId id = 0;
    Role role = Role::Web;
    State state = State::Handshake;
    std::string peer;
    std::string in, out;
    bool dead = false;
    bool close_after_flush = false;
    bool ws_open = false;
    int frag_opcode = 0;
    std::string frag;
    int64_t last_activity = 0;
};

Server::Server() {
    int p[2];
    if (::pipe(p) == 0) {
        wake_r_ = p[0];
        wake_w_ = p[1];
        set_cloexec(wake_r_);
        set_cloexec(wake_w_);
        set_nonblocking(wake_r_);
        set_nonblocking(wake_w_);
    }
}

Server::~Server() {
    for (auto& kv : conns_) if (kv.second->fd >= 0) ::close(kv.second->fd);
    for (int fd : {tci_fd_, web_fd_, wake_r_, wake_w_}) if (fd >= 0) ::close(fd);
}

int Server::make_listener(const std::string& host, int port) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    set_cloexec(fd);   // child processes (rigctld, avahi) must not inherit our sockets
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in sa;
    std::memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(static_cast<uint16_t>(port));
    if (::inet_pton(AF_INET, host.c_str(), &sa.sin_addr) != 1) {
        LOG_ERROR("Invalid listen address '%s' (IPv4 address expected, e.g. 0.0.0.0)", host.c_str());
        ::close(fd);
        return -1;
    }
    if (::bind(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0 || ::listen(fd, 16) != 0 || !set_nonblocking(fd)) {
        LOG_ERROR("Cannot listen on %s:%d: %s", host.c_str(), port, std::strerror(errno));
        ::close(fd);
        return -1;
    }
    return fd;
}

bool Server::listen_tci(const std::string& host, int port) { return (tci_fd_ = make_listener(host, port)) >= 0; }
bool Server::listen_web(const std::string& host, int port) { return (web_fd_ = make_listener(host, port)) >= 0; }

void Server::stop() {
    stop_ = true;
    if (wake_w_ >= 0) { char b = 1; ssize_t r = ::write(wake_w_, &b, 1); (void)r; }   // write() is async-signal-safe
}

void Server::post(std::function<void()> fn) {
    { std::lock_guard<std::mutex> lock(post_mutex_); posted_.push_back(std::move(fn)); }
    if (wake_w_ >= 0) { char b = 1; ssize_t r = ::write(wake_w_, &b, 1); (void)r; }
}

void Server::add_timer(int interval_ms, std::function<void()> fn) {
    timers_.push_back({interval_ms, now_ms() + interval_ms, std::move(fn)});
}

Server::Conn* Server::find(ClientId id) {
    auto it = conns_.find(id);
    return it == conns_.end() ? nullptr : it->second.get();
}

size_t Server::ws_client_count() const {
    size_t n = 0;
    for (const auto& kv : conns_)
        if (kv.second->role == Role::Tci && kv.second->ws_open && !kv.second->dead) ++n;
    return n;
}

void Server::accept_on(int lfd, Role role) {
    for (;;) {
        sockaddr_in sa;
        socklen_t sl = sizeof sa;
        int fd = ::accept(lfd, reinterpret_cast<sockaddr*>(&sa), &sl);
        if (fd < 0) { if (errno == EINTR) continue; break; }
        if (conns_.size() >= kMaxConns) { ::close(fd); continue; }
        set_cloexec(fd);
        set_nonblocking(fd);
        int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        ::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);   // notice vanished peers (unplugged cable, phone asleep)
#ifdef SO_NOSIGPIPE
        ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
        auto c = std::make_unique<Conn>();
        c->fd = fd;
        c->id = next_id_++;
        c->role = role;
        c->last_activity = now_ms();
        char ip[INET_ADDRSTRLEN] = "?";
        ::inet_ntop(AF_INET, &sa.sin_addr, ip, sizeof ip);
        c->peer = std::string(ip) + ":" + std::to_string(ntohs(sa.sin_port));
        conns_[c->id] = std::move(c);
    }
}

void Server::mark_dead(Conn& c) {
    if (c.dead) return;
    c.dead = true;
    const bool was_open = c.ws_open;
    c.ws_open = false;   // so ws_client_count() no longer includes this client inside on_ws_close
    if (was_open) {
        LOG_INFO("TCI client disconnected: %s", c.peer.c_str());
        if (on_ws_close) on_ws_close(c.id);
    }
}

void Server::sweep() {
    for (auto it = conns_.begin(); it != conns_.end();) {
        if (it->second->dead) {
            if (it->second->fd >= 0) ::close(it->second->fd);
            it = conns_.erase(it);
        } else {
            ++it;
        }
    }
}

void Server::queue_out(Conn& c, const std::string& data) {
    if (c.dead) return;
    size_t sent = 0;
    if (c.out.empty()) {   // fast path: try to write straight away
        while (sent < data.size()) {
            ssize_t n = ::send(c.fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
            if (n > 0) { sent += static_cast<size_t>(n); c.last_activity = now_ms(); }
            else if (n < 0 && errno == EINTR) continue;
            else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
            else { mark_dead(c); return; }
        }
    }
    if (sent < data.size()) {
        c.out.append(data, sent, std::string::npos);
        if (c.out.size() > kMaxOutBuffer) {
            LOG_WARN("Dropping slow client %s (output backlog)", c.peer.c_str());
            mark_dead(c);
        }
    } else if (c.close_after_flush && c.out.empty()) {
        mark_dead(c);
    }
}

void Server::do_flush(Conn& c) {
    while (!c.out.empty()) {
        ssize_t n = ::send(c.fd, c.out.data(), c.out.size(), MSG_NOSIGNAL);
        if (n > 0) { c.out.erase(0, static_cast<size_t>(n)); c.last_activity = now_ms(); }
        else if (n < 0 && errno == EINTR) continue;
        else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        else { mark_dead(c); return; }
    }
    if (c.close_after_flush) mark_dead(c);
}

void Server::respond(Conn& c, const HttpResponse& r, bool head_only) {
    std::string h = "HTTP/1.1 " + std::to_string(r.status) + " " + reason_phrase(r.status) + "\r\n";
    h += "Content-Type: " + r.content_type + "\r\n";
    h += "Content-Length: " + std::to_string(r.body.size()) + "\r\n";
    h += "Cache-Control: no-store\r\n";
    if (!r.location.empty()) h += "Location: " + r.location + "\r\n";
    if (r.status == 426) h += "Upgrade: websocket\r\n";
    h += "Connection: close\r\n\r\n";
    if (!head_only) h += r.body;
    c.close_after_flush = true;
    c.in.clear();
    queue_out(c, h);
}

void Server::do_read(Conn& c) {
    char buf[65536];
    for (int i = 0; i < 8 && !c.dead; ++i) {
        ssize_t n = ::recv(c.fd, buf, sizeof buf, 0);
        if (n > 0) {
            c.last_activity = now_ms();
            if (c.close_after_flush) continue;   // we're finishing up; ignore further input
            c.in.append(buf, static_cast<size_t>(n));
            process_input(c);
            if (static_cast<size_t>(n) < sizeof buf) break;
        } else if (n == 0) {
            mark_dead(c);
            return;
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        } else {
            mark_dead(c);
            return;
        }
    }
}

void Server::process_input(Conn& c) {
    if (c.role == Role::Web) handle_web_input(c);
    else if (c.state == State::Handshake) handle_handshake(c);
    else handle_ws_input(c);
}

void Server::handle_web_input(Conn& c) {
    HttpRequest req;
    size_t head_len = 0;
    int r = parse_head(c.in, req, head_len);
    if (r == 0) return;
    if (r < 0) { respond(c, {400, "text/plain; charset=utf-8", "Bad request\n", ""}); return; }

    size_t content_len = 0;
    auto it = req.headers.find("content-length");
    if (it != req.headers.end()) {
        auto v = util::parse_int(it->second);
        if (!v || *v < 0) { respond(c, {400, "text/plain; charset=utf-8", "Bad Content-Length\n", ""}); return; }
        if (static_cast<size_t>(*v) > kMaxBody) { respond(c, {413, "text/plain; charset=utf-8", "Request too large\n", ""}); return; }
        content_len = static_cast<size_t>(*v);
    }
    if (c.in.size() < head_len + content_len) return;   // wait for the rest of the body
    req.body = c.in.substr(head_len, content_len);

    HttpResponse resp = on_http ? on_http(req) : HttpResponse{404, "text/plain; charset=utf-8", "Not found\n", ""};
    respond(c, resp, req.method == "HEAD");
}

void Server::handle_handshake(Conn& c) {
    HttpRequest req;
    size_t head_len = 0;
    int r = parse_head(c.in, req, head_len);
    if (r == 0) return;
    auto key = req.headers.find("sec-websocket-key");
    auto ver = req.headers.find("sec-websocket-version");
    if (r < 0 || req.method != "GET" || !header_has_token(req, "upgrade", "websocket") ||
        !header_has_token(req, "connection", "upgrade") || key == req.headers.end() || key->second.empty() ||
        ver == req.headers.end() || ver->second != "13") {
        respond(c, {426, "text/plain; charset=utf-8", "This port speaks TCI over WebSocket. The setup page is on the web port.\n", ""});
        return;
    }
    std::string accept = util::base64(util::sha1(key->second + kWsGuid));
    c.in.erase(0, head_len);
    c.state = State::WebSocket;
    queue_out(c, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " +
                     accept + "\r\n\r\n");
    if (c.dead) return;
    c.ws_open = true;
    auto ua = req.headers.find("user-agent");
    if (ua != req.headers.end() && !ua->second.empty()) {
        LOG_INFO("TCI client connected: %s [%s] (%zu connected)",
                 c.peer.c_str(), ua->second.c_str(), ws_client_count());
    } else {
        LOG_INFO("TCI client connected: %s (%zu connected)",
                 c.peer.c_str(), ws_client_count());
    }

    if (on_ws_open) on_ws_open(c.id);
    if (!c.dead && !c.in.empty()) handle_ws_input(c);
}

void Server::ws_close(Conn& c, uint16_t code) {
    char payload[2] = {static_cast<char>(code >> 8), static_cast<char>(code & 0xFF)};
    c.close_after_flush = true;
    c.in.clear();
    queue_out(c, make_frame(0x8, payload, 2));
}

void Server::deliver_ws_message(Conn& c, int opcode, const std::string& payload) {
    if (opcode == 0x1) { if (on_ws_text) on_ws_text(c.id, payload); }
    else if (on_ws_binary) on_ws_binary(c.id, reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
}

void Server::handle_ws_input(Conn& c) {
    size_t consumed = 0;
    while (!c.dead && !c.close_after_flush) {
        const size_t avail = c.in.size() - consumed;
        if (avail < 2) break;
        const uint8_t* p = reinterpret_cast<const uint8_t*>(c.in.data()) + consumed;
        const bool fin = p[0] & 0x80;
        const int opcode = p[0] & 0x0F;
        const bool masked = p[1] & 0x80;
        uint64_t len = p[1] & 0x7F;
        size_t pos = 2;

        if (p[0] & 0x70) { ws_close(c, 1002); break; }          // reserved bits: we negotiated no extensions
        if (len == 126) {
            if (avail < 4) break;
            len = (uint64_t(p[2]) << 8) | p[3];
            pos = 4;
        } else if (len == 127) {
            if (avail < 10) break;
            len = 0;
            for (int i = 0; i < 8; ++i) len = (len << 8) | p[2 + i];
            pos = 10;
        }
        if (!masked) { ws_close(c, 1002); break; }              // clients must mask
        if (len > kMaxWsMessage) { ws_close(c, 1009); break; }
        if (opcode >= 0x8 && (!fin || len > 125)) { ws_close(c, 1002); break; }
        if (avail < pos + 4 + len) break;                        // incomplete frame: wait for more

        const uint8_t* mask = p + pos;
        std::string payload(static_cast<size_t>(len), '\0');
        for (size_t i = 0; i < len; ++i) payload[i] = static_cast<char>(p[pos + 4 + i] ^ mask[i & 3]);
        consumed += pos + 4 + static_cast<size_t>(len);

        switch (opcode) {
            case 0x8: ws_close(c, 1000); break;                                         // close: echo and finish
            case 0x9: queue_out(c, make_frame(0xA, payload.data(), payload.size())); break;   // ping -> pong
            case 0xA: break;                                                            // pong
            case 0x1: case 0x2:
                if (c.frag_opcode != 0) { ws_close(c, 1002); break; }
                if (fin) deliver_ws_message(c, opcode, payload);
                else { c.frag_opcode = opcode; c.frag = payload; }
                break;
            case 0x0:
                if (c.frag_opcode == 0) { ws_close(c, 1002); break; }
                c.frag += payload;
                if (c.frag.size() > kMaxWsMessage) { ws_close(c, 1009); break; }
                if (fin) {
                    int op = c.frag_opcode;
                    std::string msg = std::move(c.frag);
                    c.frag_opcode = 0;
                    c.frag.clear();
                    deliver_ws_message(c, op, msg);
                }
                break;
            default: ws_close(c, 1002); break;
        }
    }
    if (consumed > 0 && !c.dead) c.in.erase(0, consumed);
}

void Server::send_text(ClientId id, const std::string& msg) {
    Conn* c = find(id);
    if (c && c->ws_open && !c->dead) queue_out(*c, make_frame(0x1, msg.data(), msg.size()));
}

void Server::send_binary(ClientId id, const void* data, size_t len) {
    Conn* c = find(id);
    if (c && c->ws_open && !c->dead) queue_out(*c, make_frame(0x2, data, len));
}

void Server::broadcast_text(const std::string& msg) {
    if (ws_client_count() == 0) return;
    const std::string frame = make_frame(0x1, msg.data(), msg.size());
    for (auto& kv : conns_)
        if (kv.second->ws_open && !kv.second->dead) queue_out(*kv.second, frame);
}

void Server::broadcast_binary(const void* data, size_t len) {
    if (ws_client_count() == 0) return;
    const std::string frame = make_frame(0x2, data, len);
    for (auto& kv : conns_)
        if (kv.second->ws_open && !kv.second->dead) queue_out(*kv.second, frame);
}

void Server::run() {
    while (!stop_) {
        sweep();

        std::vector<pollfd> pfds;
        std::vector<ClientId> ids;   // ids[i] belongs to pfds[i + 3]
        pfds.push_back({wake_r_, POLLIN, 0});
        pfds.push_back({tci_fd_, POLLIN, 0});
        pfds.push_back({web_fd_, POLLIN, 0});
        for (auto& kv : conns_) {
            short ev = POLLIN;
            if (!kv.second->out.empty()) ev |= POLLOUT;
            pfds.push_back({kv.second->fd, ev, 0});
            ids.push_back(kv.first);
        }

        int64_t timeout = 200;   // also bounds how often idle connections are checked
        const int64_t t0 = now_ms();
        for (const Timer& t : timers_) timeout = std::min<int64_t>(timeout, std::max<int64_t>(0, t.next_ms - t0));

        int n = ::poll(pfds.data(), pfds.size(), static_cast<int>(timeout));
        if (n < 0 && errno != EINTR) { LOG_ERROR("poll failed: %s", std::strerror(errno)); break; }

        if (n > 0) {
            if (pfds[0].revents & POLLIN) {
                char buf[64];
                while (::read(wake_r_, buf, sizeof buf) > 0) {}
            }
            if (tci_fd_ >= 0 && (pfds[1].revents & POLLIN)) accept_on(tci_fd_, Role::Tci);
            if (web_fd_ >= 0 && (pfds[2].revents & POLLIN)) accept_on(web_fd_, Role::Web);
            for (size_t i = 0; i < ids.size(); ++i) {
                Conn* c = find(ids[i]);
                if (!c || c->dead) continue;
                const short re = pfds[i + 3].revents;
                if (re & (POLLIN | POLLHUP | POLLERR)) do_read(*c);
                if (!c->dead && (re & POLLOUT)) do_flush(*c);
            }
        }

        std::vector<std::function<void()>> tasks;
        { std::lock_guard<std::mutex> lock(post_mutex_); tasks.swap(posted_); }
        for (auto& t : tasks) t();

        const int64_t now = now_ms();
        for (Timer& t : timers_) {
            if (now >= t.next_ms) {
                t.fn();
                t.next_ms = std::max(t.next_ms + t.interval_ms, now_ms());
            }
        }

        for (auto& kv : conns_) {
            Conn& c = *kv.second;
            const bool short_lived = c.role == Role::Web || c.state == State::Handshake || c.close_after_flush;
            if (!c.dead && short_lived && now - c.last_activity > kIdleMs) mark_dead(c);
        }
    }
    LOG_INFO("Server loop stopped");
}
