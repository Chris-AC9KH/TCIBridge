#include "include/config.h"

#include <cstdint>
#include <fstream>
#include <map>
#include <sstream>

#include "include/log.h"
#include "include/util.h"

namespace {

struct JsonValue {
    bool is_string = false;
    std::string text;
};

void append_utf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) out += static_cast<char>(cp);
    else if (cp < 0x800) { out += static_cast<char>(0xC0 | (cp >> 6)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

// Minimal parser for a FLAT JSON object ({"key": "string" | number | true | false | null, ...}).
// That is all config.json ever contains, so no external JSON library is needed.
class FlatJson {
public:
    explicit FlatJson(const std::string& s) : s_(s) {}

    bool parse(std::map<std::string, JsonValue>& out) {
        skip_ws();
        if (!eat('{')) return false;
        skip_ws();
        if (eat('}')) return true;
        for (;;) {
            skip_ws();
            std::string key;
            if (!parse_string(key)) return false;
            skip_ws();
            if (!eat(':')) return false;
            skip_ws();
            JsonValue v;
            if (peek() == '"') {
                v.is_string = true;
                if (!parse_string(v.text)) return false;
            } else {
                size_t start = pos_;
                while (pos_ < s_.size() && s_[pos_] != ',' && s_[pos_] != '}' && !std::isspace(static_cast<unsigned char>(s_[pos_])))
                    ++pos_;
                v.text = s_.substr(start, pos_ - start);
                if (v.text.empty() || v.text[0] == '{' || v.text[0] == '[') return false;
            }
            out[key] = v;
            skip_ws();
            if (eat(',')) continue;
            return eat('}');
        }
    }

private:
    char peek() const { return pos_ < s_.size() ? s_[pos_] : '\0'; }
    bool eat(char c) { if (peek() == c && pos_ < s_.size()) { ++pos_; return true; } return false; }
    void skip_ws() { while (pos_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[pos_]))) ++pos_; }

    bool hex4(uint32_t& cp) {
        if (pos_ + 4 > s_.size()) return false;
        cp = 0;
        for (int i = 0; i < 4; ++i) {
            char c = s_[pos_++];
            cp <<= 4;
            if (c >= '0' && c <= '9') cp |= c - '0';
            else if (c >= 'a' && c <= 'f') cp |= c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') cp |= c - 'A' + 10;
            else return false;
        }
        return true;
    }

    bool parse_string(std::string& out) {
        if (!eat('"')) return false;
        while (pos_ < s_.size()) {
            char c = s_[pos_++];
            if (c == '"') return true;
            if (c != '\\') { out += c; continue; }
            if (pos_ >= s_.size()) return false;
            char e = s_[pos_++];
            switch (e) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    uint32_t cp;
                    if (!hex4(cp)) return false;
                    if (cp >= 0xD800 && cp < 0xDC00 && pos_ + 1 < s_.size() && s_[pos_] == '\\' && s_[pos_ + 1] == 'u') {
                        pos_ += 2;
                        uint32_t lo;
                        if (!hex4(lo)) return false;
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    }
                    append_utf8(out, cp);
                    break;
                }
                default: return false;
            }
        }
        return false;
    }

    const std::string& s_;
    size_t pos_ = 0;
};

}  // namespace

std::string BridgeConfig::to_json(bool pretty) const {
    const char* nl = pretty ? "\n" : "";
    const char* ind = pretty ? "  " : "";
    const char* sep = pretty ? ": " : ":";
    std::ostringstream o;
    o << "{" << nl
      << ind << "\"rig_model\"" << sep << rig_model << "," << nl
      << ind << "\"rig_name\"" << sep << "\"" << util::json_escape(rig_name) << "\"," << nl
      << ind << "\"serial_port\"" << sep << "\"" << util::json_escape(serial_port) << "\"," << nl
      << ind << "\"baud_rate\"" << sep << baud_rate << "," << nl
      << ind << "\"ptt_type\"" << sep << "\"" << util::json_escape(ptt_type) << "\"," << nl
      << ind << "\"audio_device\"" << sep << "\"" << util::json_escape(audio_device) << "\"," << nl
      << ind << "\"rigctld_port\"" << sep << rigctld_port << nl
      << "}";
    return o.str();
}

BridgeConfig BridgeConfig::load(const std::string& path) {
    BridgeConfig cfg;
    std::ifstream f(path);
    if (!f) return cfg;   // first run: no file yet
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string text = ss.str();

    std::map<std::string, JsonValue> kv;
    if (!FlatJson(text).parse(kv)) {
        LOG_WARN("Failed to load config (invalid JSON in %s), using defaults", path.c_str());
        return BridgeConfig();
    }

    auto get_int = [&](const char* key, int& dst) {
        auto it = kv.find(key);
        if (it == kv.end() || it->second.is_string) return;
        if (auto v = util::parse_int(it->second.text); v && *v >= 0 && *v <= 100000000) dst = static_cast<int>(*v);
    };
    auto get_str = [&](const char* key, std::string& dst) {
        auto it = kv.find(key);
        if (it != kv.end() && it->second.is_string) dst = it->second.text;
    };
    get_int("rig_model", cfg.rig_model);
    get_str("rig_name", cfg.rig_name);
    get_str("serial_port", cfg.serial_port);
    get_int("baud_rate", cfg.baud_rate);
    get_str("ptt_type", cfg.ptt_type);
    get_str("audio_device", cfg.audio_device);
    get_int("rigctld_port", cfg.rigctld_port);
    return cfg;
}

bool BridgeConfig::save(const std::string& path) const {
    // Write to a temp file and rename, so a power cut on the Pi can't leave a half-written config.
    const std::string tmp = path + ".tmp";
    {
        std::ofstream f(tmp, std::ios::trunc);
        if (!f) { LOG_ERROR("Cannot write config file %s", tmp.c_str()); return false; }
        f << to_json(true) << "\n";
        if (!f) { LOG_ERROR("Error writing config file %s", tmp.c_str()); return false; }
    }
    if (std::rename(tmp.c_str(), path.c_str()) != 0) {
        LOG_ERROR("Cannot replace config file %s", path.c_str());
        return false;
    }
    return true;
}
