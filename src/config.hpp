#pragma once
#include <string>

// Same seven settings as the Python BridgeConfig, stored as flat JSON.
struct BridgeConfig {
    int rig_model = 1;
    std::string rig_name = "Hamlib Dummy";
    std::string serial_port;
    int baud_rate = 38400;
    std::string ptt_type = "RIG";
    std::string audio_device;
    int rigctld_port = 4532;

    std::string to_json(bool pretty) const;
    static BridgeConfig load(const std::string& path);   // falls back to defaults (and logs) on any problem
    bool save(const std::string& path) const;
};
