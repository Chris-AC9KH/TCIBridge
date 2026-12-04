#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "audio.hpp"
#include "config.hpp"
#include "rig.hpp"
#include "server.hpp"
#include "state.hpp"

// TCI 2.1 protocol handling.
class TciBridge {
public:
    TciBridge(BridgeConfig cfg, std::string config_path, Server& server, RigController& rig, AudioBridge& audio,
              RadioState& state);

    // Hooked up to Server callbacks.
    void on_client_open(ClientId id);
    void on_client_close(ClientId id);
    void on_text(ClientId id, const std::string& msg);
    void on_binary(ClientId id, const uint8_t* data, size_t len);

    // Called by the web UI when the user presses "Save & Apply". Returns false if the file could not be saved.
    bool reload_config(const BridgeConfig& new_cfg);

    const BridgeConfig& config() const { return cfg_; }
    RigController& rig() { return rig_; }

private:
    std::vector<std::string> initial_sync_messages() const;
    void handle_text_command(ClientId id, const std::string& raw);

    BridgeConfig cfg_;
    std::string config_path_;
    Server& server_;
    RigController& rig_;
    AudioBridge& audio_;
    RadioState& state_;
    ClientId tx_owner_ = 0;
    uint64_t tx_frames_seen_ = 0;
};

