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
constexpr std::size_t maxResponseBytes = 1024 * 1024;
constexpr char modelsUrl[] = "https://opencode.ai/inference/go/v1/models";
constexpr char completionUrl[] = "https://opencode.ai/inference/go/openai/v1/chat/completions";
constexpr char sdCertificates[] = "sdmc:/3ds/opencode3ds/cacert.pem";
constexpr char bundledCertificates[] = "romfs:/cacert.pem";
constexpr char userAgent[] = "OpenCode3DS/" OPENCODE_VERSION;

struct Download {
    std::string body;
    bool tooLarge = false;
};

std::size_t receive(char* data, std::size_t size, std::size_t count, void* context)
{
    auto& download = *static_cast<Download*>(context);
    const std::size_t bytes = size * count;
    if (bytes > maxResponseBytes - download.body.size()) {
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

GoNetwork::GoNetwork()
{
    sockets_ = memalign(0x1000, socketBytes);
    if (!sockets_ || R_FAILED(socInit(static_cast<u32*>(sockets_), socketBytes))) {
        error_ = "Could not start the 3DS socket service.";
        return;
    }
    socketsReady_ = true;
    curlReady_ = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
    if (!curlReady_) error_ = "Could not initialize HTTPS.";
}

GoNetwork::~GoNetwork()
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
    if (worker_ || !curlReady_) return false;
    if (!validKey(key)) {
        error_ = "Enter a valid OpenCode Console API key.";
        return false;
    }
    kind_ = kind;
    key_ = key;
    session_ = std::move(session);
    body_ = std::move(body);
    cancelled_ = false;
    done_ = false;
    worker_ = threadCreate(work, this, 128 * 1024, 0x30, -1, false);
    if (!worker_) {
        key_.clear();
        body_.clear();
        error_ = "Could not start the network worker.";
        return false;
    }
    error_.clear();
    return true;
}

bool GoNetwork::take(HttpResponse& response)
{
    if (!worker_ || !done_.load()) return false;
    threadJoin(worker_, UINT64_MAX);
    threadFree(worker_);
    worker_ = nullptr;
    response = std::move(response_);
    return true;
}

void GoNetwork::cancel()
{
    cancelled_ = true;
}

void GoNetwork::work(void* self)
{
    auto& network = *static_cast<GoNetwork*>(self);
    try {
        network.response_ = network.perform();
    } catch (const std::exception&) {
        network.response_ = {0, {}, "Could not complete the HTTPS request."};
    }
    network.key_.clear();
    network.body_.clear();
    network.done_ = true;
}

HttpResponse GoNetwork::perform()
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
    const bool post = kind_ == RequestKind::Completion;
    if (!addHeader("Authorization: Bearer " + key_) || !addHeader("Accept: application/json") ||
        (post && (!addHeader("Content-Type: application/json") ||
                  !addHeader("x-opencode-session: " + session_)))) {
        return {0, {}, "Could not prepare the HTTPS headers."};
    }

    Download download;
    char curlError[CURL_ERROR_SIZE]{};
    CURL* handle = curl.get();
    if (curl_easy_setopt(handle, CURLOPT_URL, post ? completionUrl : modelsUrl) != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_PROTOCOLS_STR, "https") != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_PROXY, "") != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_FOLLOWLOCATION, 0L) != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_SSL_VERIFYPEER, 1L) != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_SSL_VERIFYHOST, 2L) != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2) != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_CAINFO, certificates) != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_HTTPHEADER, headers.get()) != CURLE_OK) {
        return {0, {}, "Could not configure verified HTTPS."};
    }
    curl_easy_setopt(handle, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(handle, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(handle, CURLOPT_USERAGENT, userAgent);
    curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT, 18L);
    curl_easy_setopt(handle, CURLOPT_TIMEOUT, post ? 180L : 30L);
    curl_easy_setopt(handle, CURLOPT_ERRORBUFFER, curlError);
    curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, receive);
    curl_easy_setopt(handle, CURLOPT_WRITEDATA, &download);
    curl_easy_setopt(handle, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(handle, CURLOPT_XFERINFOFUNCTION, progress);
    curl_easy_setopt(handle, CURLOPT_XFERINFODATA, &cancelled_);
    if (post) {
        curl_easy_setopt(handle, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body_.size()));
        curl_easy_setopt(handle, CURLOPT_POSTFIELDS, body_.data());
    }

    const CURLcode result = curl_easy_perform(handle);
    if (cancelled_) return {0, {}, "Request cancelled."};
    if (download.tooLarge) return {0, {}, "OpenCode Go sent a response larger than 1 MiB."};
    if (result != CURLE_OK) {
        return {0, {}, curlError[0] ? curlError : curl_easy_strerror(result)};
    }
    long status = 0;
    curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &status);
    return {status, std::move(download.body), {}};
}

} // namespace oc3ds
