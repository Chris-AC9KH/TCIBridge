#pragma once
#include <vector>

#include "rig.hpp"
#include "server.hpp"
#include "tci.hpp"

// The configuration web page on the web port: GET /, POST /save, GET /api/status.
class WebUi {
public:
    WebUi(TciBridge& bridge, std::vector<RigEntry> rigs) : bridge_(bridge), rigs_(std::move(rigs)) {}
    HttpResponse handle(const HttpRequest& req);

private:
    std::string render_page() const;
    HttpResponse handle_save(const HttpRequest& req);

    TciBridge& bridge_;
    std::vector<RigEntry> rigs_;
};
