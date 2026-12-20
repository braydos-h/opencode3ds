#pragma once

#include <3ds.h>

#include <atomic>
#include <string>

namespace oc3ds {

enum class RequestKind { Models, Completion };

struct HttpResponse {
    long status = 0;
    std::string body;
    std::string error;
};

class GoNetwork {
public:
    GoNetwork();
    ~GoNetwork();
    GoNetwork(const GoNetwork&) = delete;
    GoNetwork& operator=(const GoNetwork&) = delete;

    bool start(RequestKind kind, const std::string& key, std::string session = {},
               std::string body = {});
    bool take(HttpResponse& response);
    void cancel();
    const std::string& error() const { return error_; }

private:
    static void work(void* self);
    HttpResponse perform();

    void* sockets_ = nullptr;
    Thread worker_ = nullptr;
    bool socketsReady_ = false;
    bool curlReady_ = false;
    std::atomic<bool> cancelled_{false};
    std::atomic<bool> done_{false};
    RequestKind kind_ = RequestKind::Models;
    std::string key_;
    std::string session_;
    std::string body_;
    std::string error_;
    HttpResponse response_;
};

bool validKey(const std::string& key);

} // namespace oc3ds
