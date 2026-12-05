#include "include/tci.h"

#include <algorithm>
#include <cstring>

#include "include/log.h"
#include "include/util.h"

namespace {

// TCI binary header: 16 x uint32, little-endian, 64 bytes.
constexpr size_t kHeaderSize = 64;
constexpr uint32_t kFormatInt16 = 0;
constexpr uint32_t kFormatFloat32 = 3;
constexpr uint32_t kStreamTxAudio = 2;
// header word indexes
constexpr size_t kWordFormat = 2;
constexpr size_t kWordType = 6;
constexpr size_t kWordChannels = 7;

uint32_t rd32le(const uint8_t *p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) |
           (uint32_t(p[3]) << 24);
}

std::string bool_str(bool b) { return b ? "true" : "false"; }

} // namespace

TciBridge::TciBridge(BridgeConfig cfg, std::string config_path, Server &server,
                     RigController &rig, AudioBridge &audio, RadioState &state)
    : cfg_(std::move(cfg)), config_path_(std::move(config_path)),
      server_(server), rig_(rig), audio_(audio), state_(state) {}

std::vector<std::string> TciBridge::initial_sync_messages() const {
    const RadioState &s = state_;
    return {
        "protocol:esdr,2.1;",
        "device:" + cfg_.rig_name + " (TCI Bridge);",
        "receive_only:false;",
        "trx_count:1;",
        "channel_count:2;",
        "channels_count:2;",
        "vfo_limits:30000,500000000;",
        "if_limits:-1500,1500;",
        "modulations_list:lsb,usb,am,cw,rtty,fm,cwr,rttyr,digl,digu;",
        "audio_samplerate:" + std::to_string(s.sample_rate) + ";",
        "iq_samplerate:48000;",
        "vfo:0,0," + std::to_string(s.vfo_a) + ";",
        "vfo:0,1," + std::to_string(s.vfo_b) + ";",
        "modulation:0," + s.mode + ";",
        "rx_enable:0,true;",
        "tx_enable:0,true;",
        "drive:0," + std::to_string(s.drive) + ";",
        "volume:0;",
        "mute:false;",
        "mon_volume:0;",
        "mon_enable:true;",
        "trx:0," + bool_str(s.tx) + ";",
        "tune:0," + bool_str(s.tune) + ";",
        "start;",
        "ready;",
    };
}

void TciBridge::on_client_open(ClientId id) {
    for (const std::string &line : initial_sync_messages())
        server_.send_text(id, line);
}

void TciBridge::on_client_close(ClientId id) {
    audio_.remove_audio_client(id);
    if (tx_owner_ == id) {
        tx_owner_ = 0;
        audio_.set_tx_owner(0);
        tx_frames_seen_ = 0;
        if (state_.tx) {
            LOG_WARN("TX owner disconnected while transmitting: releasing PTT");
            rig_.set_ptt(false);
            server_.broadcast_text("trx:0,false;");
        }
    } else if (server_.ws_client_count() == 0) {
        tx_frames_seen_ = 0;
        if (state_.tx) {
            LOG_WARN("Last TCI client disconnected while transmitting: "
                     "releasing PTT");
            rig_.set_ptt(false);
        }
    }
}

bool TciBridge::reload_config(const BridgeConfig &new_cfg) {
    cfg_ = new_cfg;
    const bool saved = cfg_.save(config_path_);
    audio_.set_config(cfg_);
    rig_.set_config(cfg_);
    rig_.restart();
    server_.broadcast_text("device:" + cfg_.rig_name + " (TCI Bridge);");
    return saved;
}

void TciBridge::on_text(ClientId id, const std::string &msg) {
    handle_text_command(id, msg);
}

void TciBridge::handle_text_command(ClientId id, const std::string &raw) {
    const std::string trimmed = util::trim(raw);
    LOG_DEBUG("TCI RX <- %s", trimmed.c_str());

    for (const std::string &piece : util::split(trimmed, ';')) {
        const std::string item = util::trim(piece);
        if (item.empty())
            continue;

        std::string cmd = item, arg_str;
        if (size_t colon = item.find(':'); colon != std::string::npos) {
            cmd = item.substr(0, colon);
            arg_str = item.substr(colon + 1);
        }
        std::vector<std::string> args;
        if (!arg_str.empty())
            for (const std::string &a : util::split(arg_str, ','))
                args.push_back(util::trim(a));
        cmd = util::to_lower(cmd);

        auto I = [&](size_t i) { return util::parse_int(args[i]); };
        auto D = [&](size_t i) { return util::parse_double(args[i]); };

        if (cmd == "vfo" && args.size() >= 3) {
            auto rx = I(0), vfo = I(1);
            auto freq = D(2);
            if (!rx || !vfo || !freq)
                continue;
            const long long hz = static_cast<long long>(*freq);
            if (*rx == 0 && *vfo == 0)
                rig_.set_freq(hz);
            else
                state_.vfo_b = hz;
            server_.broadcast_text("vfo:" + std::to_string(*rx) + "," +
                                   std::to_string(*vfo) + "," +
                                   std::to_string(hz) + ";");
        } else if (cmd == "modulation" && args.size() >= 2) {
            auto rx = I(0);
            if (!rx)
                continue;
            rig_.set_mode(args[1]);
            server_.broadcast_text("modulation:" + std::to_string(*rx) + "," +
                                   state_.mode + ";");
        } else if (cmd == "trx" && args.size() >= 2) {
            auto rx = I(0);
            if (!rx)
                continue;
            const bool on = util::to_lower(args[1]) == "true";
            tx_owner_ = on ? id : 0;
            audio_.set_tx_owner(tx_owner_);
            rig_.set_ptt(on);
            server_.broadcast_text("trx:" + std::to_string(*rx) + "," +
                                   bool_str(on) + ";");
        } else if (cmd == "tune" && args.size() >= 2) {
            auto rx = I(0);
            if (!rx)
                continue;
            const bool on = util::to_lower(args[1]) == "true";
            rig_.set_tune(on);
            server_.broadcast_text("tune:" + std::to_string(*rx) + "," +
                                   bool_str(on) + ";");
        } else if (cmd == "drive" && args.size() >= 2) {
            auto rx = I(0);
            auto pct = D(1);
            if (!rx || !pct)
                continue;
            rig_.set_drive(static_cast<int>(*pct));
            server_.broadcast_text("drive:" + std::to_string(*rx) + "," +
                                   std::to_string(state_.drive) + ";");
        } else if (cmd == "audio_samplerate" && args.size() >= 1) {
            auto sr = I(0);
            if (!sr ||
                !(*sr == 8000 || *sr == 12000 || *sr == 24000 || *sr == 48000))
                continue;
            state_.sample_rate = static_cast<int>(*sr);
            server_.broadcast_text(
                "audio_samplerate:" + std::to_string(state_.sample_rate) + ";");
        } else if (cmd == "audio_stream_sample_type") {
            if (!args.empty()) {
                const std::string t = util::to_lower(args[0]);
                if (t == "int16" || t == "float32")
                    state_.audio_sample_type = t;
            }
            server_.broadcast_text(
                "audio_stream_sample_type:" + state_.audio_sample_type + ";");
        } else if (cmd == "audio_stream_samples") {
            if (!args.empty() && util::is_digits(args[0])) {
                auto n = I(0);
                if (n)
                    state_.audio_samples = static_cast<int>(std::max<long long>(
                        100, std::min<long long>(2048, *n)));
            }
            server_.broadcast_text("audio_stream_samples:" +
                                   std::to_string(state_.audio_samples) + ";");
        } else if (cmd == "split_enable" && args.size() >= 1) {
            auto rx = I(0);
            if (!rx)
                continue;
            if (args.size() >= 2)
                state_.split = util::to_lower(args[1]) == "true";
            server_.broadcast_text("split_enable:" + std::to_string(*rx) + "," +
                                   bool_str(state_.split) + ";");
        } else if (cmd == "dds" && args.size() >= 1) {
            auto rx = I(0);
            if (!rx)
                continue;
            server_.broadcast_text("dds:" + std::to_string(*rx) + "," +
                                   std::to_string(state_.vfo_a) + ";");
        } else if (cmd == "if" && args.size() >= 2) {
            auto rx = I(0), vfo = I(1);
            if (!rx || !vfo)
                continue;
            server_.broadcast_text("if:" + std::to_string(*rx) + "," +
                                   std::to_string(*vfo) + ",0;");
        } else if (cmd == "vfo" && args.size() == 2) {
            auto rx = I(0), vfo = I(1);
            if (!rx || !vfo || (*vfo != 0 && *vfo != 1))
                continue;
            server_.broadcast_text(
                "vfo:" + std::to_string(*rx) + "," + std::to_string(*vfo) +
                "," + std::to_string(*vfo == 0 ? state_.vfo_a : state_.vfo_b) +
                ";");
        } else if (cmd == "modulation" && args.size() == 1) {
            auto rx = I(0);
            if (!rx)
                continue;
            server_.broadcast_text("modulation:" + std::to_string(*rx) + "," +
                                   state_.mode + ";");
        } else if (cmd == "trx" && args.size() == 1) {
            auto rx = I(0);
            if (!rx)
                continue;
            server_.broadcast_text("trx:" + std::to_string(*rx) + "," +
                                   bool_str(state_.tx) + ";");
        } else if (cmd == "drive" && args.size() == 1) {
            auto rx = I(0);
            if (!rx)
                continue;
            server_.broadcast_text("drive:" + std::to_string(*rx) + "," +
                                   std::to_string(state_.drive) + ";");
        } else if (cmd == "tune" && args.size() == 1) {
            auto rx = I(0);
            if (!rx)
                continue;
            server_.broadcast_text("tune:" + std::to_string(*rx) + "," +
                                   bool_str(state_.tune) + ";");
        } else if (cmd == "audio_start") {
            state_.audio_enabled = true;
            audio_.add_audio_client(id);
            server_.send_text(id, "audio_start:0;");
        } else if (cmd == "audio_stop") {
            state_.audio_enabled = false;
            audio_.remove_audio_client(id);
            server_.send_text(id, "audio_stop:0;");
        } else if (cmd == "start" || cmd == "stop") {
            server_.broadcast_text(cmd + ";");
        }
    }
}

void TciBridge::on_binary(ClientId id, const uint8_t *data, size_t len) {
    if (tx_owner_ != 0 && id != tx_owner_)
        return;
    if (len < kHeaderSize)
        return;
    if (rd32le(data + kWordType * 4) != kStreamTxAudio)
        return;
    const uint32_t format = rd32le(data + kWordFormat * 4);
    const uint32_t channels = rd32le(data + kWordChannels * 4);

    const uint8_t *pcm = data + kHeaderSize;
    const size_t pcm_bytes = len - kHeaderSize;
    std::vector<float> samples;
    if (format == kFormatFloat32) {
        samples.resize(pcm_bytes / 4);
        for (size_t i = 0; i < samples.size(); ++i) {
            uint32_t bits = rd32le(pcm + i * 4);
            std::memcpy(&samples[i], &bits, 4);
        }
    } else if (format == kFormatInt16) {
        samples.resize(pcm_bytes / 2);
        for (size_t i = 0; i < samples.size(); ++i)
            samples[i] =
                static_cast<int16_t>(pcm[i * 2] | (pcm[i * 2 + 1] << 8)) /
                32768.0f;
    } else {
        return;
    }
    std::vector<float> stereo;
    if (channels == 2 && samples.size() >= 2) {
        stereo.assign(samples.begin(),
                      samples.begin() + (samples.size() / 2) * 2);
    } else {
        stereo.reserve(samples.size() * 2);
        for (float s : samples) {
            stereo.push_back(s);
            stereo.push_back(s);
        }
    }
    if (tx_frames_seen_++ == 0)
        LOG_DEBUG(
            "First TX audio frame from client: %zu stereo frames, format %u",
            stereo.size() / 2, format);
    if (!stereo.empty())
        audio_.push_tx_audio(std::move(stereo));
}
