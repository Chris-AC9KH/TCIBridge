#pragma once
// Everything that differs between macOS and Linux lives behind these functions (see platform.cpp).
#include <string>
#include <vector>

namespace platform {

bool is_macos();

// Default settings folder. Linux: $XDG_CONFIG_HOME/tcibridge or ~/.config/tcibridge
// (the systemd service overrides this with --config-dir /var/lib/tci-bridge).
std::string default_config_dir();
bool make_dirs(const std::string& path);   // like `mkdir -p`

// Serial ports the user can pick for CAT control.
std::vector<std::string> list_serial_ports();

// Audio interface names. Filled in by the miniaudio code in phase 4; empty for now.
std::vector<std::string> list_audio_devices();

std::string short_hostname();

// Looks in $PATH and the usual install locations (/opt/homebrew/bin, /usr/local/bin, /usr/bin).
std::string find_binary(const std::string& name);

}  // namespace platform
