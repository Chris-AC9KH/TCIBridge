#include "include/audio.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <regex>

#include "include/log.h"
#include "include/platform.h"
#include "include/process.h"
#include "include/util.h"

#if defined(__APPLE__)
#include <AudioUnit/AudioUnit.h>
#include <CoreAudio/CoreAudio.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace {

constexpr size_t kTciHeaderSize = 64;
constexpr uint32_t kFormatInt16 = 0;
constexpr uint32_t kFormatFloat32 = 3;
constexpr uint32_t kStreamRxAudio = 1;
constexpr uint32_t kStreamTxChrono = 3;
constexpr size_t kMaxTxFifoSamples = 48000 * 2 * 2;  // ~2 seconds stereo

void wr32le(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v & 0xFF);
    p[1] = uint8_t((v >> 8) & 0xFF);
    p[2] = uint8_t((v >> 16) & 0xFF);
    p[3] = uint8_t((v >> 24) & 0xFF);
}

std::vector<uint8_t> build_tci_audio_packet(
    const float* stereo, size_t frames, int sample_rate, bool as_int16, uint32_t stream_type, uint32_t seq) {
    const uint32_t nsamp = static_cast<uint32_t>(frames * 2);
    const uint32_t fmt = as_int16 ? kFormatInt16 : kFormatFloat32;
    const size_t pcm_bytes = nsamp * (as_int16 ? 2 : 4);

    std::vector<uint8_t> pkt(kTciHeaderSize + pcm_bytes, 0);
    wr32le(pkt.data() + 0 * 4, 0);            // receiver 0
    wr32le(pkt.data() + 1 * 4, static_cast<uint32_t>(sample_rate));
    wr32le(pkt.data() + 2 * 4, fmt);
    wr32le(pkt.data() + 5 * 4, nsamp);
    wr32le(pkt.data() + 6 * 4, stream_type);
    wr32le(pkt.data() + 7 * 4, 2);            // 2 channels (stereo)
    wr32le(pkt.data() + 8 * 4, seq);

    uint8_t* dst = pkt.data() + kTciHeaderSize;
    if (as_int16) {
        for (size_t i = 0; i < nsamp; ++i) {
            float clamped = std::max(-1.0f, std::min(1.0f, stereo[i]));
            int16_t s = static_cast<int16_t>(clamped * 32767.0f);
            dst[i * 2] = uint8_t(s & 0xFF);
            dst[i * 2 + 1] = uint8_t((s >> 8) & 0xFF);
        }
    } else {
        for (size_t i = 0; i < nsamp; ++i) {
            uint32_t bits = 0;
            std::memcpy(&bits, &stereo[i], 4);
            wr32le(dst + i * 4, bits);
        }
    }
    return pkt;
}

#if defined(__APPLE__)

std::string cfstring_to_std(CFStringRef ref) {
    if (!ref) return "";
    char buf[512];
    if (CFStringGetCString(ref, buf, sizeof buf, kCFStringEncodingUTF8)) return buf;
    return "";
}

struct MacAudioDev {
    AudioDeviceID id = kAudioObjectUnknown;
    std::string name;
    int in_channels = 0;
    int out_channels = 0;
};

int count_channels(AudioDeviceID id, AudioObjectPropertyScope scope) {
    AudioObjectPropertyAddress addr = {kAudioDevicePropertyStreamConfiguration, scope, kAudioObjectPropertyElementMain};
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(id, &addr, 0, nullptr, &size) != noErr || size == 0) return 0;
    std::vector<uint8_t> buf(size);
    auto* list = reinterpret_cast<AudioBufferList*>(buf.data());
    if (AudioObjectGetPropertyData(id, &addr, 0, nullptr, &size, list) != noErr) return 0;
    int ch = 0;
    for (UInt32 i = 0; i < list->mNumberBuffers; ++i) ch += static_cast<int>(list->mBuffers[i].mNumberChannels);
    return ch;
}

std::vector<MacAudioDev> enumerate_mac_devices() {
    std::vector<MacAudioDev> result;
    AudioObjectPropertyAddress addr = {
        kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0, nullptr, &size) != noErr || size == 0)
        return result;
    std::vector<AudioDeviceID> ids(size / sizeof(AudioDeviceID));
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, nullptr, &size, ids.data()) != noErr)
        return result;

    for (AudioDeviceID id : ids) {
        AudioObjectPropertyAddress name_addr = {
            kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
        CFStringRef cf_name = nullptr;
        UInt32 name_size = sizeof(cf_name);
        if (AudioObjectGetPropertyData(id, &name_addr, 0, nullptr, &name_size, &cf_name) != noErr || !cf_name)
            continue;
        std::string name = cfstring_to_std(cf_name);
        CFRelease(cf_name);
        if (name.find("BlackHole") != std::string::npos) continue;

        MacAudioDev dev;
        dev.id = id;
        dev.name = name;
        dev.in_channels = count_channels(id, kAudioObjectPropertyScopeInput);
        dev.out_channels = count_channels(id, kAudioObjectPropertyScopeOutput);
        result.push_back(std::move(dev));
    }
    return result;
}
#else  // Linux ALSA helpers

std::string find_alsa_pcm(const std::string& hint) {
    const std::string target = util::to_lower(hint.empty() ? "usb audio codec" : hint);
    const std::string arecord = platform::find_binary("arecord");
    if (arecord.empty()) return "";
    auto out = run_capture({arecord, "-l"});
    if (!out) return "";

    static const std::regex re(R"(^card\s+(\d+):\s*(\S+)\s+\[([^\]]+)\],\s*device\s+(\d+):)");
    size_t pos = 0;
    while (pos < out->size()) {
        size_t nl = out->find('\n', pos);
        std::string line = out->substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = nl == std::string::npos ? out->size() : nl + 1;
        std::smatch m;
        if (std::regex_search(line, m, re)) {
            std::string card_id = m[2], card_name = m[3], dev_num = m[4];
            std::string pcm = "plughw:" + card_id + "," + dev_num;
            if (util::to_lower(card_name).find(target) != std::string::npos ||
                util::to_lower(card_id).find(target) != std::string::npos ||
                util::to_lower(pcm).find(target) != std::string::npos ||
                target.find(util::to_lower(pcm)) != std::string::npos) {
                return pcm;
            }
        }
    }
    return "";
}

void set_alsa_unity_gain(const std::string& pcm_dev) {
    const std::string amixer = platform::find_binary("amixer");
    if (amixer.empty() || pcm_dev.empty()) return;
    static const std::regex re(R"((?:plughw|hw):(?:CARD=)?([^,)]+))");
    std::smatch m;
    if (!std::regex_search(pcm_dev, m, re)) return;
    std::string card = m[1];
    for (const char* ctrl : {"PCM", "Speaker"}) {
        run_capture({amixer, "-q", "-c", card, "sset", ctrl, "100%", "unmute"});
    }
}

#endif

}  // namespace

// Called by platform::list_audio_devices()
std::vector<std::string> enumerate_platform_audio_devices() {
    std::vector<std::string> names;
#if defined(__APPLE__)
    for (const auto& d : enumerate_mac_devices()) {
        if (std::find(names.begin(), names.end(), d.name) == names.end()) names.push_back(d.name);
    }
    std::sort(names.begin(), names.end());
#else
    const std::string arecord = platform::find_binary("arecord");
    if (!arecord.empty()) {
        if (auto out = run_capture({arecord, "-l"})) {
            static const std::regex re(R"(^card\s+(\d+):\s*(\S+)\s+\[([^\]]+)\],\s*device\s+(\d+):)");
            size_t pos = 0;
            while (pos < out->size()) {
                size_t nl = out->find('\n', pos);
                std::string line = out->substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
                pos = nl == std::string::npos ? out->size() : nl + 1;
                std::smatch m;
                if (std::regex_search(line, m, re)) {
                    names.push_back(std::string(m[3]) + " (plughw:" + std::string(m[2]) + "," + std::string(m[4]) + ")");
                }
            }
        }
    }
#endif
    return names;
}

AudioBridge::AudioBridge(const BridgeConfig& cfg, RadioState& state, Server& server)
    : cfg_(cfg), state_(state), server_(server) {}

AudioBridge::~AudioBridge() { shutdown(); }

void AudioBridge::start() {
    if (!worker_.joinable()) worker_ = std::thread([this] { worker_main(); });
}

void AudioBridge::shutdown() {
    quit_ = true;
    if (worker_.joinable()) worker_.join();
}

void AudioBridge::set_config(const BridgeConfig& cfg) {
    std::lock_guard<std::mutex> lock(mu_);
    cfg_ = cfg;
    restart_req_ = true;
}

void AudioBridge::push_tx_audio(std::vector<float>&& stereo) {
    std::lock_guard<std::mutex> lock(tx_mu_);
    if (tx_fifo_.size() + stereo.size() > kMaxTxFifoSamples) return;
    tx_fifo_.insert(tx_fifo_.end(), stereo.begin(), stereo.end());
}

size_t AudioBridge::pop_tx_samples(float* dst_interleaved, size_t frames) {
    const size_t needed = frames * 2;
    std::lock_guard<std::mutex> lock(tx_mu_);
    const size_t avail = std::min(needed, tx_fifo_.size());
    for (size_t i = 0; i < avail; ++i) {
        dst_interleaved[i] = tx_fifo_.front();
        tx_fifo_.pop_front();
    }
    if (avail < needed) std::memset(dst_interleaved + avail, 0, (needed - avail) * sizeof(float));
    return avail / 2;
}

void AudioBridge::add_audio_client(ClientId id) {
    std::lock_guard<std::mutex> lock(clients_mu_);
    if (std::find(audio_clients_.begin(), audio_clients_.end(), id) == audio_clients_.end())
        audio_clients_.push_back(id);
}

void AudioBridge::remove_audio_client(ClientId id) {
    std::lock_guard<std::mutex> lock(clients_mu_);
    audio_clients_.erase(std::remove(audio_clients_.begin(), audio_clients_.end(), id), audio_clients_.end());
    if (tx_owner_ == id) tx_owner_ = 0;
}

void AudioBridge::set_tx_owner(ClientId id) {
    std::lock_guard<std::mutex> lock(clients_mu_);
    tx_owner_ = id;
}

void AudioBridge::emit_rx_and_chrono(const float* stereo, size_t frames, int sr) {
    std::vector<ClientId> targets;
    ClientId owner = 0;
    {
        std::lock_guard<std::mutex> lock(clients_mu_);
        if (audio_clients_.empty()) return;
        targets = audio_clients_;
        owner = tx_owner_;
    }

    const bool is_i16 = (state_.audio_sample_type == "int16");
    auto rx_pkt = std::make_shared<std::vector<uint8_t>>(
        build_tci_audio_packet(stereo, frames, sr, is_i16, kStreamRxAudio, rx_cnt_));
    rx_cnt_ = (rx_cnt_ + 1) & 0xFFFFFFFFu;

    std::shared_ptr<std::vector<uint8_t>> chrono_pkt;
    if (state_.tx && owner != 0) {
        chrono_pkt = std::make_shared<std::vector<uint8_t>>(
            build_tci_audio_packet(stereo, frames, sr, is_i16, kStreamTxChrono, tx_cnt_));
        tx_cnt_ = (tx_cnt_ + 1) & 0xFFFFFFFFu;
    }

    server_.post([this, targets = std::move(targets), rx_pkt, owner, chrono_pkt]() {
        for (ClientId id : targets) server_.send_binary(id, rx_pkt->data(), rx_pkt->size());
        if (chrono_pkt && owner != 0) server_.send_binary(owner, chrono_pkt->data(), chrono_pkt->size());
    });
}
#if defined(__APPLE__)

namespace {
struct CoreAudioCtx {
    AudioUnit in_au = nullptr;
    int sample_rate = 48000;
    std::atomic<int64_t>* last_cb_ms = nullptr;
    std::vector<float> rx_accum;
    std::vector<float> scratch_in;
    size_t block_frames = 2400;
    std::function<void(const float*, size_t, int)> emit_fn;
    std::function<size_t(float*, size_t)> pop_fn;
};

int64_t steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

OSStatus ca_input_cb(void* ref, AudioUnitRenderActionFlags* flags, const AudioTimeStamp* ts,
                     UInt32 bus, UInt32 num_frames, AudioBufferList*) {
    auto* ctx = static_cast<CoreAudioCtx*>(ref);
    ctx->last_cb_ms->store(steady_ms(), std::memory_order_relaxed);
    ctx->scratch_in.resize(num_frames * 2);

    AudioBufferList abl;
    abl.mNumberBuffers = 1;
    abl.mBuffers[0].mNumberChannels = 2;
    abl.mBuffers[0].mDataByteSize = num_frames * 2 * sizeof(float);
    abl.mBuffers[0].mData = ctx->scratch_in.data();

    if (AudioUnitRender(ctx->in_au, flags, ts, bus, num_frames, &abl) != noErr) return noErr;

    ctx->rx_accum.insert(ctx->rx_accum.end(), ctx->scratch_in.begin(), ctx->scratch_in.end());
    const size_t chunk_samples = ctx->block_frames * 2;
    while (ctx->rx_accum.size() >= chunk_samples) {
        ctx->emit_fn(ctx->rx_accum.data(), ctx->block_frames, ctx->sample_rate);
        ctx->rx_accum.erase(ctx->rx_accum.begin(), ctx->rx_accum.begin() + static_cast<ptrdiff_t>(chunk_samples));
    }
    return noErr;
}

OSStatus ca_output_cb(void* ref, AudioUnitRenderActionFlags*, const AudioTimeStamp*,
                      UInt32, UInt32 num_frames, AudioBufferList* io_data) {
    auto* ctx = static_cast<CoreAudioCtx*>(ref);
    if (!io_data || io_data->mNumberBuffers < 1) return noErr;
    float* out = static_cast<float*>(io_data->mBuffers[0].mData);
    ctx->pop_fn(out, num_frames);
    return noErr;
}

AudioUnit make_hal_unit() {
    AudioComponentDescription desc = {
        kAudioUnitType_Output, kAudioUnitSubType_HALOutput, kAudioUnitManufacturer_Apple, 0, 0};
    AudioComponent comp = AudioComponentFindNext(nullptr, &desc);
    AudioUnit au = nullptr;
    if (!comp || AudioComponentInstanceNew(comp, &au) != noErr) return nullptr;
    return au;
}
}  // namespace

void AudioBridge::worker_main() {
    std::string last_err;
    while (!quit_) {
        BridgeConfig cfg;
        {
            std::lock_guard<std::mutex> lock(mu_);
            cfg = cfg_;
            restart_req_ = false;
        }
        if (cfg.rig_model == 1) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
            continue;
        }

        const std::string target = util::to_lower(cfg.audio_device.empty() ? "usb audio codec" : cfg.audio_device);
        AudioDeviceID in_dev = kAudioObjectUnknown, out_dev = kAudioObjectUnknown;
        for (const auto& d : enumerate_mac_devices()) {
            if (util::to_lower(d.name).find(target) != std::string::npos) {
                if (d.in_channels > 0 && in_dev == kAudioObjectUnknown) in_dev = d.id;
                if (d.out_channels > 0 && out_dev == kAudioObjectUnknown) out_dev = d.id;
            }
        }
        if (in_dev == kAudioObjectUnknown || out_dev == kAudioObjectUnknown) {
            std::string msg = "Waiting for USB audio device matching '" + target + "'...";
            if (last_err != msg) { LOG_WARN("%s", msg.c_str()); last_err = msg; }
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
            continue;
        }

        const int sr = state_.sample_rate;
        AudioStreamBasicDescription fmt{};
        fmt.mSampleRate = static_cast<Float64>(sr);
        fmt.mFormatID = kAudioFormatLinearPCM;
        fmt.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
        fmt.mFramesPerPacket = 1;
        fmt.mChannelsPerFrame = 2;
        fmt.mBitsPerChannel = 32;
        fmt.mBytesPerFrame = 8;
        fmt.mBytesPerPacket = 8;

        std::atomic<int64_t> last_cb_ms{steady_ms()};
        CoreAudioCtx ctx;
        ctx.sample_rate = sr;
        ctx.last_cb_ms = &last_cb_ms;
        ctx.block_frames = static_cast<size_t>(sr * 0.05);
        ctx.emit_fn = [this](const float* p, size_t n, int r) { emit_rx_and_chrono(p, n, r); };
        ctx.pop_fn = [this](float* p, size_t n) { return pop_tx_samples(p, n); };

        UInt32 one = 1, zero = 0;

        // 1. Input AudioUnit (RX from radio)
        AudioUnit in_au = make_hal_unit();
        OSStatus err = noErr;
        if (!in_au ||
            (err = AudioUnitSetProperty(in_au, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 1, &one, sizeof one)) != noErr ||
            (err = AudioUnitSetProperty(in_au, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Output, 0, &zero, sizeof zero)) != noErr ||
            (err = AudioUnitSetProperty(in_au, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0, &in_dev, sizeof in_dev)) != noErr ||
            (err = AudioUnitSetProperty(in_au, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 1, &fmt, sizeof fmt)) != noErr) {
            if (in_au) AudioComponentInstanceDispose(in_au);
            std::string msg = "CoreAudio input setup failed (err=" + std::to_string(err) + "); retrying...";
            if (last_err != msg) { LOG_WARN("%s", msg.c_str()); last_err = msg; }
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
            continue;
        }
        ctx.in_au = in_au;
        AURenderCallbackStruct in_cb{ca_input_cb, &ctx};
        AudioUnitSetProperty(in_au, kAudioOutputUnitProperty_SetInputCallback, kAudioUnitScope_Global, 1, &in_cb, sizeof in_cb);

        // 2. Output AudioUnit (TX to radio)
        AudioUnit out_au = make_hal_unit();
        if (!out_au ||
            (err = AudioUnitSetProperty(out_au, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 1, &zero, sizeof zero)) != noErr ||
            (err = AudioUnitSetProperty(out_au, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Output, 0, &one, sizeof one)) != noErr ||
            (err = AudioUnitSetProperty(out_au, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0, &out_dev, sizeof out_dev)) != noErr ||
            (err = AudioUnitSetProperty(out_au, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &fmt, sizeof fmt)) != noErr) {
            AudioComponentInstanceDispose(in_au);
            if (out_au) AudioComponentInstanceDispose(out_au);
            std::string msg = "CoreAudio output setup failed (err=" + std::to_string(err) + "); retrying...";
            if (last_err != msg) { LOG_WARN("%s", msg.c_str()); last_err = msg; }
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
            continue;
        }
        AURenderCallbackStruct out_cb{ca_output_cb, &ctx};
        AudioUnitSetProperty(out_au, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &out_cb, sizeof out_cb);

        if ((err = AudioUnitInitialize(in_au)) != noErr ||
            (err = AudioUnitInitialize(out_au)) != noErr ||
            (err = AudioOutputUnitStart(in_au)) != noErr ||
            (err = AudioOutputUnitStart(out_au)) != noErr) {
            AudioOutputUnitStop(in_au);
            AudioOutputUnitStop(out_au);
            AudioUnitUninitialize(in_au);
            AudioUnitUninitialize(out_au);
            AudioComponentInstanceDispose(in_au);
            AudioComponentInstanceDispose(out_au);
            std::string msg = "CoreAudio start failed (err=" + std::to_string(err) + "); retrying...";
            if (last_err != msg) { LOG_WARN("%s", msg.c_str()); last_err = msg; }
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
            continue;
        }

        last_err.clear();
        LOG_INFO("Audio bridge running @ %d Hz on CoreAudio devices in=[%u], out=[%u]", sr, in_dev, out_dev);

        while (!quit_) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            bool need_restart = false;
            {
                std::lock_guard<std::mutex> lock(mu_);
                need_restart = restart_req_;
            }
            if (need_restart || state_.sample_rate != sr) break;
            if (steady_ms() - last_cb_ms.load(std::memory_order_relaxed) > 3000) {
                LOG_WARN("CoreAudio stream stalled; reopening USB audio device...");
                break;
            }
        }

        AudioOutputUnitStop(in_au);
        AudioOutputUnitStop(out_au);
        AudioUnitUninitialize(in_au);
        AudioUnitUninitialize(out_au);
        AudioComponentInstanceDispose(in_au);
        AudioComponentInstanceDispose(out_au);
    }
}

#else  // Linux ALSA pipe bridge (arecord + aplay)

namespace {
bool spawn_pipe(const std::vector<std::string>& args, bool read_stdout, pid_t& out_pid, int& out_fd) {
    int fds[2];
    if (::pipe(fds) != 0) return false;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    if (read_stdout) {
        posix_spawn_file_actions_addopen(&fa, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
        posix_spawn_file_actions_adddup2(&fa, fds[1], STDOUT_FILENO);
    } else {
        posix_spawn_file_actions_adddup2(&fa, fds[0], STDIN_FILENO);
        posix_spawn_file_actions_addopen(&fa, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    }
    posix_spawn_file_actions_addopen(&fa, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addclose(&fa, fds[0]);
    posix_spawn_file_actions_addclose(&fa, fds[1]);

    std::vector<char*> argv;
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);

    pid_t pid = -1;
    int rc = posix_spawnp(&pid, args[0].c_str(), &fa, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    if (read_stdout) { ::close(fds[1]); out_fd = fds[0]; }
    else { ::close(fds[0]); out_fd = fds[1]; }
    if (rc != 0) { ::close(out_fd); out_fd = -1; return false; }
    out_pid = pid;
    return true;
}

void kill_child(pid_t& pid, int& fd) {
    if (fd >= 0) { ::close(fd); fd = -1; }
    if (pid > 0) {
        ::kill(pid, SIGTERM);
        int st = 0;
        ::waitpid(pid, &st, 0);
        pid = -1;
    }
}
}  // namespace

void AudioBridge::worker_main() {
    bool audio_running = false;
    while (!quit_) {
        BridgeConfig cfg;
        {
            std::lock_guard<std::mutex> lock(mu_);
            cfg = cfg_;
            restart_req_ = false;
        }
        const std::string pcm_dev = find_alsa_pcm(cfg.audio_device);
        const std::string arecord = platform::find_binary("arecord");
        const std::string aplay = platform::find_binary("aplay");
        if (pcm_dev.empty() || cfg.rig_model == 1 || arecord.empty() || aplay.empty()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2000));
            continue;
        }

        set_alsa_unity_gain(pcm_dev);
        const int sr = state_.sample_rate;
        const size_t block_frames = static_cast<size_t>(sr * 0.05);
        const size_t nbytes = block_frames * 4;

        pid_t rx_pid = -1, tx_pid = -1;
        int rx_fd = -1, tx_fd = -1;
        if (!spawn_pipe({arecord, "-q", "-D", pcm_dev, "-f", "S16_LE", "-r", std::to_string(sr), "-c", "2", "-t", "raw"},
                        true, rx_pid, rx_fd) ||
            !spawn_pipe({aplay, "-q", "-D", pcm_dev, "--buffer-time=60000", "-f", "S16_LE", "-r", std::to_string(sr), "-c", "2", "-t", "raw"},
                        false, tx_pid, tx_fd)) {
            kill_child(rx_pid, rx_fd);
            kill_child(tx_pid, tx_fd);
            std::this_thread::sleep_for(std::chrono::milliseconds(2000));
            continue;
        }

        if (!audio_running) {
                LOG_INFO("ALSA audio bridge running @ %d Hz on %s", sr, pcm_dev.c_str());
                audio_running = true;
            }

        std::vector<uint8_t> raw(nbytes);
        std::vector<float> rx_float(block_frames * 2);
        std::vector<float> tx_float(block_frames * 2);
        std::vector<uint8_t> tx_raw(nbytes);

        while (!quit_) {
            bool need_restart = false;
            {
                std::lock_guard<std::mutex> lock(mu_);
                need_restart = restart_req_;
            }
            if (need_restart || state_.sample_rate != sr) break;

            size_t got = 0;
            bool ok = true;
            while (got < nbytes && !quit_) {
                pollfd p{rx_fd, POLLIN, 0};
                int pr = ::poll(&p, 1, 2000);
                if (pr <= 0) { ok = false; break; }
                ssize_t n = ::read(rx_fd, raw.data() + got, nbytes - got);
                if (n <= 0) { ok = false; break; }
                got += static_cast<size_t>(n);
            }
            if (!ok || quit_) break;

            for (size_t i = 0; i < block_frames * 2; ++i) {
                int16_t s = static_cast<int16_t>(raw[i * 2] | (raw[i * 2 + 1] << 8));
                rx_float[i] = s / 32768.0f;
            }
            emit_rx_and_chrono(rx_float.data(), block_frames, sr);

            pop_tx_samples(tx_float.data(), block_frames);
            for (size_t i = 0; i < block_frames * 2; ++i) {
                float c = std::max(-1.0f, std::min(1.0f, tx_float[i]));
                int16_t s = static_cast<int16_t>(c * 32767.0f);
                tx_raw[i * 2] = uint8_t(s & 0xFF);
                tx_raw[i * 2 + 1] = uint8_t((s >> 8) & 0xFF);
            }
            size_t sent = 0;
            while (sent < nbytes) {
                ssize_t n = ::write(tx_fd, tx_raw.data() + sent, nbytes - sent);
                if (n <= 0) { ok = false; break; }
                sent += static_cast<size_t>(n);
            }
            if (!ok) break;
        }

        kill_child(rx_pid, rx_fd);
        kill_child(tx_pid, tx_fd);
        if (!quit_ && audio_running) {
            LOG_WARN("ALSA audio stream lost; retrying silently...");
            audio_running = false;
        }
    }
}

#endif

