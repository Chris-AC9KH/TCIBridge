#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "config.h"
#include "process.h"
#include "server.h"
#include "state.h"

struct RigEntry {
    int id;
    std::string mfg, model;
};

// Parses the output of `rigctl -l` (Hamlib's list of supported radios).
std::vector<RigEntry> list_hamlib_rigs();

// TCI mode name <-> Hamlib mode name. Empty string if there is no mapping.
std::string tci_to_hamlib_mode(const std::string& tci_mode);
std::string hamlib_to_tci_mode(const std::string& hamlib_mode);

// Controls the radio through Hamlib's rigctld.
//
// Threading: the set_*() calls, state_ and the Server belong to the server thread. A private worker thread
// owns the rigctld child process and its TCP connection, executes queued commands, and polls frequency/mode.
// Poll results travel back to the server thread via Server::post(), so RadioState is never touched by two
// threads and a slow radio can never stall the network side.
class RigController {
public:
    RigController(const BridgeConfig& cfg, RadioState& state, Server& server);
    ~RigController();
    RigController(const RigController&) = delete;
    RigController& operator=(const RigController&) = delete;

    void start();                                   // launch the worker thread
    void shutdown();                                // release PTT, stop rigctld, join the worker (idempotent)

    void set_config(const BridgeConfig& cfg);
    void restart();                                 // reconnect with the current config (after a settings change)

    void set_freq(long long hz);
    void set_mode(const std::string& tci_mode);
    void set_ptt(bool on);
    void set_tune(bool on);
    void set_drive(int percent);

    bool connected() const { return connected_; }
    std::string status_text() const;

private:
    enum class ReadResult { Line, Timeout, Closed };

    // --- worker thread ---
    void worker_main();
    void connect_rigctld();
    void disconnect();
    std::vector<std::string> send_cmd(const std::string& cmd);
    ReadResult read_line(std::string& out, int timeout_ms);
    bool write_all(const std::string& data);
    void poll_rig();
    bool wait_for_work(int64_t until_ms);           // false when told to quit/restart

    // --- either thread ---
    void set_status(const std::string& s);
    void enqueue(const std::string& cmd);
    bool was_connected_ = false;
    bool retry_logged_ = false;

    // --- server thread (via Server::post) ---
    void apply_poll(uint64_t gen, std::optional<long long> freq, const std::string& tci_mode);

    // shared, guarded by mu_
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::string> queue_;
    BridgeConfig cfg_;
    std::string status_ = "Starting...";
    bool restart_req_ = false;
    bool quit_ = false;

    std::atomic<bool> connected_{false};
    std::atomic<uint64_t> set_gen_{0};        // bumped by every freq/mode change we send; invalidates in-flight polls
    std::atomic<int64_t> last_set_ms_{0};

    RadioState& state_;
    Server& server_;
    std::thread worker_;

    // worker thread only
    Process proc_;
    int sock_ = -1;
    std::string rbuf_;
};
