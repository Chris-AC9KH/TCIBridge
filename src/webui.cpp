#include "include/webui.h"

#include <algorithm>

#include "include/log.h"
#include "include/platform.h"
#include "include/util.h"

namespace {

// Identical page to the Python version. __NAME__ markers are filled in by render_page().
const char* const kHtmlTemplate = R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1, maximum-scale=1">
<title>TCI Bridge Setup</title>
<style>
  :root { color-scheme: dark; --bg: #0d1117; --card: #161b22; --accent: #2ea043; --blue: #38bdf8; --text: #f0f6fc; --muted: #8b949e; }
  body { font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, sans-serif; background: var(--bg); color: var(--text); margin: 0; padding: 16px; }
  .wrap { max-width: 520px; margin: 0 auto; }
  h1 { font-size: 1.35rem; margin: 0 0 4px; color: var(--blue); }
  .status { font-size: 0.85rem; color: var(--muted); margin-bottom: 16px; padding: 10px 12px; background: var(--card); border-radius: 10px; border: 1px solid #30363d; }
  .card { background: var(--card); border: 1px solid #30363d; border-radius: 12px; padding: 16px; margin-bottom: 16px; }
  label { display: block; font-size: 0.85rem; font-weight: 600; margin: 12px 0 6px; color: #c9d1d9; }
  label:first-child { margin-top: 0; }
  input, select { width: 100%; box-sizing: border-box; padding: 10px 12px; border-radius: 8px; border: 1px solid #30363d; background: #0d1117; color: var(--text); font-size: 1rem; }
  button { width: 100%; padding: 13px; margin-top: 18px; border: none; border-radius: 10px; background: var(--accent); color: #fff; font-size: 1rem; font-weight: 700; cursor: pointer; }
  button:active { opacity: 0.85; }
  .toast { display: none; text-align: center; padding: 10px; margin-top: 12px; border-radius: 8px; background: rgba(46, 160, 67, 0.2); color: #7ee787; font-weight: 600; }
</style>
</head>
<body>
<div class="wrap">
  <h1>TCI Bridge Configuration</h1>
  <div class="status" id="status">Rig Status: __STATUS__</div>
  <form class="card" method="POST" action="/save">
    <label for="rig_search">Filter Radio Models</label>
    <input type="text" id="rig_search" placeholder="Type brand or model (e.g. IC-7300, FT-991A)..." oninput="filterRigs()">

    <label for="rig_model">Transceiver Model (Hamlib)</label>
    <select id="rig_model" name="rig_model" onchange="updateRigName()">
      __RIG_OPTIONS__
    </select>
    <input type="hidden" id="rig_name" name="rig_name" value="__RIG_NAME__">

    <label for="serial_port">Serial / CAT Port</label>
    <select id="serial_port" name="serial_port">
      __SERIAL_OPTIONS__
    </select>

    <label for="baud_rate">CAT Baud Rate</label>
    <select id="baud_rate" name="baud_rate">
      __BAUD_OPTIONS__
    </select>

    <label for="ptt_type">PTT Method</label>
    <select id="ptt_type" name="ptt_type">
      __PTT_OPTIONS__
    </select>

    <label for="audio_device">USB Audio Interface</label>
    <select id="audio_device" name="audio_device">
      __AUDIO_OPTIONS__
    </select>

    <button type="submit">Save &amp; Apply Settings</button>
    <div class="toast" id="toast">Settings saved and applied!</div>
  </form>
</div>
<script>
const allOptions = Array.from(document.getElementById('rig_model').options).map(o => ({value: o.value, text: o.text}));
function filterRigs() {
  const q = document.getElementById('rig_search').value.toLowerCase();
  const sel = document.getElementById('rig_model');
  const cur = sel.value;
  sel.innerHTML = '';
  for (const opt of allOptions) {
    if (!q || opt.text.toLowerCase().includes(q) || opt.value === cur) {
      const el = document.createElement('option');
      el.value = opt.value;
      el.text = opt.text;
      if (opt.value === cur) el.selected = true;
      sel.appendChild(el);
    }
  }
  updateRigName();
}
function updateRigName() {
  const sel = document.getElementById('rig_model');
  if (sel.selectedIndex >= 0) {
    document.getElementById('rig_name').value = sel.options[sel.selectedIndex].text.replace(/^\[\d+\]\s*/, '');
  }
}
if (window.location.search.includes('saved=1')) {
  document.getElementById('toast').style.display = 'block';
}
setInterval(() => {
  fetch('/api/status').then(r => r.json()).then(j => {
    document.getElementById('status').textContent = 'Rig Status: ' + j.status;
  }).catch(() => {});
}, 2000);
</script>
</body>
</html>)HTML";

std::string option(const std::string& value, const std::string& label, bool selected) {
    return "<option value=\"" + util::html_escape(value) + "\"" + (selected ? " selected" : "") + ">" +
           util::html_escape(label) + "</option>\n";
}

// Single pass over the template so inserted text is never re-scanned for markers.
std::string fill_template(const std::string& tpl, const std::vector<std::pair<std::string, std::string>>& values) {
    std::string out;
    size_t i = 0;
    while (i < tpl.size()) {
        bool replaced = false;
        if (tpl[i] == '_' && tpl.compare(i, 2, "__") == 0) {
            for (const auto& kv : values) {
                if (tpl.compare(i, kv.first.size(), kv.first) == 0) {
                    out += kv.second;
                    i += kv.first.size();
                    replaced = true;
                    break;
                }
            }
        }
        if (!replaced) out += tpl[i++];
    }
    return out;
}

HttpResponse text_response(int status, const std::string& msg) {
    return {status, "text/plain; charset=utf-8", msg + "\n", ""};
}

}  // namespace

std::string WebUi::render_page() const {
    const BridgeConfig& cfg = bridge_.config();

    std::string rig_opts;
    for (const RigEntry& r : rigs_)
        rig_opts += option(std::to_string(r.id), "[" + std::to_string(r.id) + "] " + r.mfg + " " + r.model, r.id == cfg.rig_model);

    std::vector<std::string> ports = platform::list_serial_ports();
    if (!cfg.serial_port.empty() && std::find(ports.begin(), ports.end(), cfg.serial_port) == ports.end())
        ports.insert(ports.begin(), cfg.serial_port);
    std::string serial_opts = option("", "-- None / Dummy --", cfg.serial_port.empty());
    for (const std::string& p : ports) serial_opts += option(p, p, p == cfg.serial_port);

    std::string baud_opts;
    for (int b : {4800, 9600, 19200, 38400, 57600, 115200}) baud_opts += option(std::to_string(b), std::to_string(b) + " bps", b == cfg.baud_rate);

    std::string ptt_opts;
    const std::pair<const char*, const char*> ptts[] = {
        {"RIG", "CAT Command (RIG)"}, {"RTS", "RTS Line"}, {"DTR", "DTR Line"}, {"NONE", "VOX / None"}};
    for (const auto& p : ptts) ptt_opts += option(p.first, p.second, cfg.ptt_type == p.first);

    std::vector<std::string> audio = platform::list_audio_devices();
    if (!cfg.audio_device.empty() && std::find(audio.begin(), audio.end(), cfg.audio_device) == audio.end())
        audio.insert(audio.begin(), cfg.audio_device);
    std::string audio_opts = option("", "Auto-detect (\"USB Audio CODEC\")", cfg.audio_device.empty());
    for (const std::string& a : audio) audio_opts += option(a, a, a == cfg.audio_device);

    return fill_template(kHtmlTemplate, {
        {"__STATUS__", util::html_escape(bridge_.rig().status_text())},
        {"__RIG_OPTIONS__", rig_opts},
        {"__RIG_NAME__", util::html_escape(cfg.rig_name)},
        {"__SERIAL_OPTIONS__", serial_opts},
        {"__BAUD_OPTIONS__", baud_opts},
        {"__PTT_OPTIONS__", ptt_opts},
        {"__AUDIO_OPTIONS__", audio_opts},
    });
}

HttpResponse WebUi::handle_save(const HttpRequest& req) {
    const auto form = util::parse_form(req.body);
    auto field = [&](const char* name, const std::string& def) {
        auto it = form.find(name);
        return it == form.end() ? def : it->second;
    };

    BridgeConfig cfg = bridge_.config();   // keeps rigctld_port, which isn't on the form

    auto model = util::parse_int(field("rig_model", "1"));
    if (!model || *model < 1 || *model > 1000000) return text_response(400, "Invalid rig model");
    cfg.rig_model = static_cast<int>(*model);

    // ';' and ',' would corrupt the TCI "device:...;" message, so they're stripped from the name.
    cfg.rig_name = util::sanitize(field("rig_name", "Hamlib Dummy"), 100, ";,");
    if (cfg.rig_name.empty()) cfg.rig_name = "Unknown Rig";

    // The port ends up as a command-line argument for rigctld: only accept a plain device path.
    const std::string port = field("serial_port", "");
    if (!port.empty()) {
        const bool ok = port.rfind("/dev/", 0) == 0 && port.size() < 200 &&
                        std::all_of(port.begin(), port.end(), [](unsigned char c) { return c > 0x20 && c != 0x7F; });
        if (!ok) return text_response(400, "Invalid serial port");
    }
    cfg.serial_port = port;

    auto baud = util::parse_int(field("baud_rate", "38400"));
    if (!baud || *baud < 300 || *baud > 4000000) return text_response(400, "Invalid baud rate");
    cfg.baud_rate = static_cast<int>(*baud);

    const std::string ptt = field("ptt_type", "RIG");
    if (ptt != "RIG" && ptt != "RTS" && ptt != "DTR" && ptt != "NONE") return text_response(400, "Invalid PTT type");
    cfg.ptt_type = ptt;

    cfg.audio_device = util::sanitize(field("audio_device", ""), 200);

    LOG_INFO("Saving config: rig %d (%s), port '%s', %d baud, PTT %s, audio '%s'", cfg.rig_model, cfg.rig_name.c_str(),
             cfg.serial_port.c_str(), cfg.baud_rate, cfg.ptt_type.c_str(), cfg.audio_device.c_str());
    if (!bridge_.reload_config(cfg)) return text_response(500, "Settings applied, but the config file could not be saved");
    return {303, "text/plain; charset=utf-8", "", "/?saved=1"};
}

HttpResponse WebUi::handle(const HttpRequest& req) {
    if (req.method == "POST" && req.path == "/save") return handle_save(req);
    if (req.method != "GET" && req.method != "HEAD") return text_response(405, "Method not allowed");
    if (req.path == "/api/status") {
        return {200, "application/json", "{\"status\":\"" + util::json_escape(bridge_.rig().status_text()) +
                                             "\",\"config\":" + bridge_.config().to_json(false) + "}", ""};
    }
    if (req.path == "/" || req.path == "/index.html") return {200, "text/html; charset=utf-8", render_page(), ""};
    return text_response(404, "Not found");
}

