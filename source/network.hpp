#pragma once

#include <3ds.h>

#include <atomic>
#include <cstddef>
#include <string>
#include <vector>

namespace oc3ds {

enum class RequestKind { Models, Completion };

struct HttpResponse {
    long status = 0;
    std::string body;
    std::string error;
};

struct HttpsRequest {
    std::string url;
    std::string body;
    std::vector<std::string> headers;
    std::string username;
    std::string password;
    bool post = false;
    bool detailedError = false;
    long timeoutSeconds = 30;
    std::size_t responseLimit = 1024 * 1024;
};

class HttpsNetwork {
public:
    explicit HttpsNetwork(bool eager = false);
    ~HttpsNetwork();
    HttpsNetwork(const HttpsNetwork&) = delete;
    HttpsNetwork& operator=(const HttpsNetwork&) = delete;

    bool start(HttpsRequest request);
    bool take(HttpResponse& response);
    void cancel();
    bool busy() const { return worker_ != nullptr; }
    const std::string& error() const { return error_; }

private:
    bool initialize();
    static void work(void* self);
    HttpResponse perform();

    void* sockets_ = nullptr;
    Thread worker_ = nullptr;
    bool socketsReady_ = false;
    bool curlReady_ = false;
    std::atomic<bool> cancelled_{false};
    std::atomic<bool> done_{false};
    HttpsRequest request_;
    std::string error_;
    HttpResponse response_;
};

class GoNetwork {
public:
    bool start(RequestKind kind, const std::string& key, std::string session = {},
               std::string body = {});
    bool take(HttpResponse& response) { return transport_.take(response); }
    void cancel() { transport_.cancel(); }
    const std::string& error() const { return error_.empty() ? transport_.error() : error_; }

private:
    HttpsNetwork transport_{true};
    std::string error_;
};

bool validKey(const std::string& key);

} // namespace oc3ds
