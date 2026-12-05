#pragma once
#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "include/config.h"
#include "include/server.h"
#include "include/state.h"

class AudioBridge {
public:
    AudioBridge(const BridgeConfig& cfg, RadioState& state, Server& server);
    ~AudioBridge();

    void start();
    void shutdown();
    void set_config(const BridgeConfig& cfg);

    // Thread-safe: called from TciBridge::on_binary with interleaved stereo float32 samples.
    void push_tx_audio(std::vector<float>&& stereo);

    // Called from TciBridge on the server thread to track audio subscribers & TX owner.
    void add_audio_client(ClientId id);
    void remove_audio_client(ClientId id);
    void set_tx_owner(ClientId id);  // 0 = none

private:
    void worker_main();
    void emit_rx_and_chrono(const float* stereo_interleaved, size_t frames, int sample_rate);
    size_t pop_tx_samples(float* dst_interleaved, size_t frames);

    BridgeConfig cfg_;
    RadioState& state_;
    Server& server_;

    std::mutex mu_;
    std::string active_device_;
    bool restart_req_ = false;
    std::atomic<bool> quit_{false};
    std::thread worker_;

    std::mutex tx_mu_;
    std::deque<float> tx_fifo_;  // interleaved stereo samples, capped at ~1.6s

    std::mutex clients_mu_;
    std::vector<ClientId> audio_clients_;
    ClientId tx_owner_ = 0;

    uint32_t rx_cnt_ = 0;
    uint32_t tx_cnt_ = 0;
};
