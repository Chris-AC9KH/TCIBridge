#pragma once
// Single-threaded network core: one poll() loop serving
//   * the web config UI  (plain HTTP/1.1, one request per connection), and
//   * the TCI port       (HTTP upgrade -> WebSocket, text + binary frames).
// No external libraries. Other threads (rig worker, audio) talk to it through post().
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using ClientId = uint64_t;

struct HttpRequest {
    std::string method, path, query, body;
    std::map<std::string, std::string> headers;   // keys lower-cased
};

struct HttpResponse {
    int status = 200;
    std::string content_type = "text/html; charset=utf-8";
    std::string body;
    std::string location;   // for 3xx redirects
};

class Server {
public:
    Server();
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    // Callbacks (all run on the server thread).
    std::function<HttpResponse(const HttpRequest&)> on_http;
    std::function<void(ClientId)> on_ws_open;
    std::function<void(ClientId)> on_ws_close;
    std::function<void(ClientId, const std::string&)> on_ws_text;
    std::function<void(ClientId, const uint8_t*, size_t)> on_ws_binary;

    bool listen_tci(const std::string& host, int port);
    bool listen_web(const std::string& host, int port);

    void run();    // blocks until stop()
    void stop();   // safe to call from a signal handler or another thread

    // Thread-safe: run `fn` on the server thread soon.
    void post(std::function<void()> fn);
    // Run `fn` on the server thread every `interval_ms` (call before run()).
    void add_timer(int interval_ms, std::function<void()> fn);

    // Server-thread only.
    void send_text(ClientId id, const std::string& msg);
    void send_binary(ClientId id, const void* data, size_t len);
    void broadcast_text(const std::string& msg);
    void broadcast_binary(const void* data, size_t len);
    size_t ws_client_count() const;

private:
    enum class Role { Web, Tci };
    enum class State { Handshake, WebSocket };
    struct Conn;
    struct Timer { int interval_ms; int64_t next_ms; std::function<void()> fn; };

    int make_listener(const std::string& host, int port);
    void accept_on(int listen_fd, Role role);
    void do_read(Conn& c);
    void do_flush(Conn& c);
    void process_input(Conn& c);
    void handle_web_input(Conn& c);
    void handle_handshake(Conn& c);
    void handle_ws_input(Conn& c);
    void deliver_ws_message(Conn& c, int opcode, const std::string& payload);
    void ws_close(Conn& c, uint16_t code);
    void respond(Conn& c, const HttpResponse& r, bool head_only = false);
    void queue_out(Conn& c, const std::string& data);
    void mark_dead(Conn& c);
    void sweep();
    Conn* find(ClientId id);

    int tci_fd_ = -1, web_fd_ = -1;
    int wake_r_ = -1, wake_w_ = -1;
    std::atomic<bool> stop_{false};
    ClientId next_id_ = 1;
    std::map<ClientId, std::unique_ptr<Conn>> conns_;
    std::vector<Timer> timers_;
    std::mutex post_mutex_;
    std::vector<std::function<void()>> posted_;
};
