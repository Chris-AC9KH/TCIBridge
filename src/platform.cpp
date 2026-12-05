#include "include/platform.h"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#include <algorithm>
#include <cerrno>
#include <cstdlib>

#include "include/util.h"

std::vector<std::string> enumerate_platform_audio_devices();

namespace platform {

bool is_macos() {
#if defined(__APPLE__)
    return true;
#else
    return false;
#endif
}

bool make_dirs(const std::string& path) {
    if (path.empty()) return false;
    std::string cur;
    for (const std::string& part : util::split(path, '/')) {
        if (part.empty()) { if (cur.empty()) cur = "/"; continue; }
        if (!cur.empty() && cur.back() != '/') cur += '/';
        cur += part;
        if (::mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) return false;
    }
    struct stat st;
    return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

static std::string home_dir() {
    const char* h = std::getenv("HOME");
    return (h && *h) ? h : "/tmp";
}

std::string default_config_dir() {
    if (is_macos()) return home_dir() + "/Library/Application Support/TCIBridge";
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg) return std::string(xdg) + "/tcibridge";
    return home_dir() + "/.config/tcibridge";
}

static std::vector<std::string> list_dir(const std::string& dir) {
    std::vector<std::string> names;
    if (DIR* d = ::opendir(dir.c_str())) {
        while (dirent* e = ::readdir(d)) {
            std::string n = e->d_name;
            if (n != "." && n != "..") names.push_back(n);
        }
        ::closedir(d);
    }
    std::sort(names.begin(), names.end());
    return names;
}

static bool starts_with(const std::string& s, const std::string& p) { return s.compare(0, p.size(), p) == 0; }

std::vector<std::string> list_serial_ports() {
    std::vector<std::string> ports;
    if (is_macos()) {
        // /dev/cu.* are the "callout" devices you want for CAT. Skip Bluetooth and the debug console.
        for (const std::string& n : list_dir("/dev"))
            if (starts_with(n, "cu.") && n.find("Bluetooth") == std::string::npos && n.find("debug-console") == std::string::npos)
                ports.push_back("/dev/" + n);
    } else {
        // /dev/serial/by-id has stable names that survive re-plugging (e.g. usb-Silicon_Labs_CP2102N_...-if00-port0).
        for (const std::string& n : list_dir("/dev/serial/by-id")) ports.push_back("/dev/serial/by-id/" + n);
        if (ports.empty()) {
            for (const std::string& n : list_dir("/dev"))
                if (starts_with(n, "ttyUSB") || starts_with(n, "ttyACM")) ports.push_back("/dev/" + n);
        }
    }
    return ports;
}

std::vector<std::string> list_audio_devices() {
    return ::enumerate_platform_audio_devices();
}

std::string short_hostname() {
    char buf[256] = {0};
    if (::gethostname(buf, sizeof buf - 1) != 0) return "tci-bridge";
    std::string h = buf;
    size_t dot = h.find('.');
    if (dot != std::string::npos) h.resize(dot);
    return h.empty() ? "tci-bridge" : h;
}

std::string find_binary(const std::string& name) {
    auto usable = [](const std::string& p) {
        struct stat st;
        return ::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode) && ::access(p.c_str(), X_OK) == 0;
    };

    #if defined(__APPLE__)
        char exe_buf[4096];
        uint32_t exe_sz = sizeof(exe_buf);
        if (_NSGetExecutablePath(exe_buf, &exe_sz) == 0) {
            std::string exe_dir(exe_buf);
            size_t slash = exe_dir.find_last_of('/');
            if (slash != std::string::npos) {
                exe_dir.resize(slash);
                std::string bundled_res = exe_dir + "/../Resources/hamlib/" + name;
                if (usable(bundled_res)) return bundled_res;
                std::string bundled_local = exe_dir + "/hamlib/" + name;
                if (usable(bundled_local)) return bundled_local;
            }
        }
    #endif

    if (const char* path = std::getenv("PATH")) {
        for (const std::string& dir : util::split(path, ':')) {
            if (dir.empty()) continue;
            std::string cand = dir + "/" + name;
            if (usable(cand)) return cand;
        }
    }
    for (const char* prefix : {"/opt/homebrew/bin", "/usr/local/bin", "/usr/bin"}) {
        std::string cand = std::string(prefix) + "/" + name;
        if (usable(cand)) return cand;
    }
    return "";
}

}  // namespace platform
