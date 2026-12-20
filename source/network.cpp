#include "network.hpp"

#include <curl/curl.h>

#include <cstdlib>
#include <exception>
#include <malloc.h>
#include <memory>
#include <sys/stat.h>
#include <utility>

namespace oc3ds {
namespace {

constexpr std::size_t socketBytes = 1024 * 1024;
constexpr char modelsUrl[] = "https://opencode.ai/inference/go/v1/models";
constexpr char completionUrl[] = "https://opencode.ai/inference/go/openai/v1/chat/completions";
constexpr char sdCertificates[] = "sdmc:/3ds/opencode3ds/cacert.pem";
constexpr char bundledCertificates[] = "romfs:/cacert.pem";
constexpr char userAgent[] = "OpenCode3DS/" OPENCODE_VERSION;

struct Download {
    std::size_t limit;
    std::string body;
    bool tooLarge = false;
};

std::size_t receive(char* data, std::size_t size, std::size_t count, void* context)
{
    auto& download = *static_cast<Download*>(context);
    const std::size_t bytes = size * count;
    if (bytes > download.limit - download.body.size()) {
        download.tooLarge = true;
        return 0;
    }
    try {
        download.body.append(data, bytes);
    } catch (...) {
        return 0;
    }
    return bytes;
}

int progress(void* context, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
    return static_cast<const std::atomic<bool>*>(context)->load() ? 1 : 0;
}

bool regularFile(const char* path)
{
    struct stat info {};
    return stat(path, &info) == 0 && S_ISREG(info.st_mode);
}

} // namespace

bool validKey(const std::string& key)
{
    if (key.empty() || key.size() > 512) return false;
    for (unsigned char character : key) {
        if (character <= ' ' || character >= 127) return false;
    }
    return true;
}

HttpsNetwork::HttpsNetwork(bool eager)
{
    if (eager) initialize();
}

bool HttpsNetwork::initialize()
{
    if (!socketsReady_) {
        sockets_ = memalign(0x1000, socketBytes);
        if (!sockets_ || R_FAILED(socInit(static_cast<u32*>(sockets_), socketBytes))) {
            std::free(sockets_);
            sockets_ = nullptr;
            error_ = "Could not start the 3DS socket service.";
            return false;
        }
        socketsReady_ = true;
    }
    if (!curlReady_) curlReady_ = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
    if (!curlReady_) error_ = "Could not initialize HTTPS.";
    return curlReady_;
}

HttpsNetwork::~HttpsNetwork()
{
    if (worker_) {
        cancel();
        threadJoin(worker_, UINT64_MAX);
        threadFree(worker_);
    }
    if (curlReady_) curl_global_cleanup();
    if (socketsReady_) socExit();
    std::free(sockets_);
}

bool GoNetwork::start(RequestKind kind, const std::string& key, std::string session,
                      std::string body)
{
    if (!validKey(key)) {
        error_ = "Enter a valid OpenCode Console API key.";
        return false;
    }
    error_.clear();
    HttpsRequest request;
    request.post = kind == RequestKind::Completion;
    request.url = request.post ? completionUrl : modelsUrl;
    request.body = std::move(body);
    request.headers = {"Authorization: Bearer " + key};
    if (request.post) request.headers.push_back("x-opencode-session: " + session);
    request.timeoutSeconds = request.post ? 180 : 30;
    request.detailedError = true;
    return transport_.start(std::move(request));
}

bool HttpsNetwork::start(HttpsRequest request)
{
    if (worker_) {
        error_ = "An HTTPS request is already in progress.";
        return false;
    }
    if (!initialize()) return false;
    request_ = std::move(request);
    cancelled_ = false;
    done_ = false;
    worker_ = threadCreate(work, this, 128 * 1024, 0x30, -1, false);
    if (!worker_) {
        request_ = {};
        error_ = "Could not start the network worker.";
        return false;
    }
    error_.clear();
    return true;
}

bool HttpsNetwork::take(HttpResponse& response)
{
    if (!worker_ || !done_.load()) return false;
    threadJoin(worker_, UINT64_MAX);
    threadFree(worker_);
    worker_ = nullptr;
    response = std::move(response_);
    return true;
}

void HttpsNetwork::cancel()
{
    cancelled_ = true;
}

void HttpsNetwork::work(void* self)
{
    auto& network = *static_cast<HttpsNetwork*>(self);
    try {
        network.response_ = network.perform();
    } catch (const std::exception&) {
        network.response_ = {0, {}, "Could not complete the HTTPS request."};
    }
    network.request_ = {};
    network.done_ = true;
}

HttpResponse HttpsNetwork::perform()
{
    if (cancelled_) return {0, {}, "Request cancelled."};
    const char* certificates = regularFile(sdCertificates) ? sdCertificates : bundledCertificates;
    if (!regularFile(certificates)) return {0, {}, "Could not load the TLS certificate bundle."};

    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
    if (!curl) return {0, {}, "Could not open an HTTPS connection."};

    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(nullptr, curl_slist_free_all);
    auto addHeader = [&headers](const std::string& line) {
        curl_slist* updated = curl_slist_append(headers.get(), line.c_str());
        if (!updated) return false;
        headers.release();
        headers.reset(updated);
        return true;
    };
    if (!addHeader("Accept: application/json") ||
        (request_.post && !addHeader("Content-Type: application/json"))) {
        return {0, {}, "Could not prepare the HTTPS headers."};
    }
    for (const auto& header : request_.headers) {
        if (!addHeader(header)) return {0, {}, "Could not prepare the HTTPS headers."};
    }

    Download download{request_.responseLimit, {}, false};
    char curlError[CURL_ERROR_SIZE]{};
    CURL* handle = curl.get();
    if (curl_easy_setopt(handle, CURLOPT_URL, request_.url.c_str()) != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_PROTOCOLS_STR, "https") != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_PROXY, "") != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_NETRC, CURL_NETRC_IGNORED) != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_FOLLOWLOCATION, 0L) != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_SSL_VERIFYPEER, 1L) != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_SSL_VERIFYHOST, 2L) != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2) != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_CAINFO, certificates) != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_HTTPHEADER, headers.get()) != CURLE_OK) {
        return {0, {}, "Could not configure verified HTTPS."};
    }
    if (!request_.username.empty() &&
        (curl_easy_setopt(handle, CURLOPT_HTTPAUTH, CURLAUTH_BASIC) != CURLE_OK ||
         curl_easy_setopt(handle, CURLOPT_USERNAME, request_.username.c_str()) != CURLE_OK ||
         curl_easy_setopt(handle, CURLOPT_PASSWORD, request_.password.c_str()) != CURLE_OK)) {
        return {0, {}, "Could not configure HTTPS authentication."};
    }
    curl_easy_setopt(handle, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(handle, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(handle, CURLOPT_USERAGENT, userAgent);
    curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT, 18L);
    curl_easy_setopt(handle, CURLOPT_TIMEOUT, request_.timeoutSeconds);
    if (request_.detailedError) curl_easy_setopt(handle, CURLOPT_ERRORBUFFER, curlError);
    curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, receive);
    curl_easy_setopt(handle, CURLOPT_WRITEDATA, &download);
    curl_easy_setopt(handle, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(handle, CURLOPT_XFERINFOFUNCTION, progress);
    curl_easy_setopt(handle, CURLOPT_XFERINFODATA, &cancelled_);
    if (request_.post) {
        curl_easy_setopt(handle, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(request_.body.size()));
        curl_easy_setopt(handle, CURLOPT_POSTFIELDS, request_.body.data());
    }

    const CURLcode result = curl_easy_perform(handle);
    if (cancelled_) return {0, {}, "Request cancelled."};
    long status = 0;
    curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &status);
    if (download.tooLarge) return {status, {}, "The HTTPS response exceeded the size limit."};
    if (result != CURLE_OK) {
        return {0, {}, curlError[0] ? curlError : curl_easy_strerror(result)};
    }
    return {status, std::move(download.body), {}};
}

} // namespace oc3ds
