#include "remote_api.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <memory>
#include <string_view>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace oc3ds {
namespace {

using Json = nlohmann::json;

constexpr char hostDirectory[] = "sdmc:/3ds/opencode3ds";
constexpr char hostsPath[] = "sdmc:/3ds/opencode3ds/remote_hosts.json";
constexpr char stagedPath[] = "sdmc:/3ds/opencode3ds/remote_hosts.json.stage";
constexpr char backupPath[] = "sdmc:/3ds/opencode3ds/remote_hosts.json.backup";
constexpr std::string_view pairingPath = "/auth/connect/";
constexpr std::size_t maxHosts = 32;
constexpr std::size_t maxStoreBytes = 64 * 1024;
constexpr std::size_t maxResponseBytes = 512 * 1024;
constexpr std::size_t maxPairingBytes = 4 * 1024;
constexpr std::size_t maxInfoBytes = 16 * 1024;
constexpr std::size_t maxArgumentBytes = 2048;

bool alphaNumeric(unsigned char ch)
{
    return (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') ||
           (ch >= 'a' && ch <= 'z');
}

bool validId(std::string_view id)
{
    return !id.empty() && id.size() <= 256 && std::all_of(id.begin(), id.end(), [](unsigned char ch) {
        return alphaNumeric(ch) || ch == '-' || ch == '_';
    });
}

bool validArgument(std::string_view arg)
{
    return arg.size() <= maxArgumentBytes &&
           std::none_of(arg.begin(), arg.end(), [](unsigned char ch) { return ch < 32 || ch == 127; });
}

std::string encode(std::string_view value)
{
    constexpr char hex[] = "0123456789ABCDEF";
    std::string result;
    result.reserve(value.size());
    for (unsigned char ch : value) {
        if (alphaNumeric(ch) || ch == '-' || ch == '_' || ch == '.' || ch == '~') {
            result += static_cast<char>(ch);
        } else {
            result += '%';
            result += hex[ch >> 4];
            result += hex[ch & 15];
        }
    }
    return result;
}

std::string origin(std::string_view url)
{
    constexpr std::string_view scheme = "https://";
    if (url.substr(0, scheme.size()) != scheme || url.size() > 280) return {};
    url.remove_prefix(scheme.size());
    if (!url.empty() && url.back() == '/') url.remove_suffix(1);
    const auto colon = url.find(':');
    const auto domain = url.substr(0, colon);
    if (domain.empty() || domain.size() > 253) return {};
    for (std::size_t start = 0; start < domain.size();) {
        const auto dot = domain.find('.', start);
        const auto label = domain.substr(start, dot == domain.npos ? dot : dot - start);
        if (label.empty() || label.size() > 63 || !alphaNumeric(label.front()) ||
            !alphaNumeric(label.back()) ||
            !std::all_of(label.begin(), label.end(), [](unsigned char ch) {
                return alphaNumeric(ch) || ch == '-';
            })) return {};
        if (dot == domain.npos) break;
        start = dot + 1;
        if (start == domain.size()) return {};
    }

    std::string result(scheme);
    for (char ch : domain) result += ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch;
    if (colon != url.npos) {
        const auto port = url.substr(colon + 1);
        if (port.empty() || port.size() > 5) return {};
        unsigned value = 0;
        for (char ch : port) {
            if (ch < '0' || ch > '9') return {};
            value = value * 10 + (ch - '0');
        }
        if (value == 0 || value > 65535) return {};
        if (value != 443) result += ':' + std::to_string(value);
    }
    return result;
}

std::string jsonString(const Json& data, const char* key)
{
    if (!data.is_object()) return {};
    const auto it = data.find(key);
    return it != data.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

std::string hostLabel(std::string name, const std::string& address)
{
    if (name.empty()) name = address.substr(sizeof("https://") - 1);
    if (name.size() > 72) name.resize(72);
    std::replace_if(name.begin(), name.end(), [](unsigned char ch) { return ch < 32 || ch >= 127; }, '?');
    return name;
}

bool parsePairing(std::string_view qr, std::string& address, std::string& code)
{
    if (qr.empty() || qr.size() > maxPairingBytes) return false;
    const auto connect = qr.find(pairingPath);
    if (qr.substr(0, 8) == "https://" && connect != qr.npos) {
        address = origin(qr.substr(0, connect));
        code = qr.substr(connect + pairingPath.size());
        return !address.empty() && validId(code);
    }
    const auto data = Json::parse(qr, nullptr, false);
    code = jsonString(data, "code");
    if (!validId(code)) return false;
    const auto urls = data.find("urls");
    if (urls == data.end() || !urls->is_array()) return false;
    for (const auto& entry : *urls) {
        if (!entry.is_string()) continue;
        address = origin(entry.get_ref<const std::string&>());
        if (!address.empty()) return true;
    }
    return false;
}

std::string locationQuery(const std::string& directory)
{
    return directory.empty() ? std::string{} : "?location%5Bdirectory%5D=" + encode(directory);
}

std::string sessionPath(const std::string& id)
{
    return "/api/session/" + id;
}

std::string statusError(long status, bool redeeming)
{
    if (redeeming && (status == 400 || status == 401 || status == 403 || status == 404)) {
        return "Pairing code was rejected. Generate and scan a fresh QR code.";
    }
    switch (status) {
    case 400: return "OpenCode rejected the request.";
    case 401:
    case 403: return "Host rejected the saved credentials. Pair again.";
    case 404: return "OpenCode could not find the requested item.";
    case 409: return "This request changed on the host. Refresh before retrying.";
    case 429: return "OpenCode is busy. Try again shortly.";
    case 502:
    case 503:
    case 504: return "OpenCode host is temporarily unavailable.";
    default: return "OpenCode returned HTTP " + std::to_string(status) + ".";
    }
}

Json readSaved(const char* path)
{
    std::unique_ptr<FILE, decltype(&std::fclose)> in(std::fopen(path, "rb"), &std::fclose);
    if (!in) return nullptr;
    std::array<char, 4096> buffer{};
    std::string data;
    while (const auto bytes = std::fread(buffer.data(), 1, buffer.size(), in.get())) {
        if (bytes > maxStoreBytes - data.size()) return nullptr;
        data.append(buffer.data(), bytes);
    }
    if (std::ferror(in.get())) return nullptr;
    return Json::parse(data, nullptr, false);
}

bool removeFile(const char* path)
{
    return unlink(path) == 0 || errno == ENOENT;
}

bool stageSaved(const std::string& body)
{
    const int fd = open(stagedPath, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return false;
    std::size_t offset = 0;
    while (offset < body.size()) {
        const auto written = write(fd, body.data() + offset, body.size() - offset);
        if (written <= 0) break;
        offset += static_cast<std::size_t>(written);
    }
    const bool flushed = offset == body.size() && fsync(fd) == 0;
    const bool closed = close(fd) == 0;
    if (flushed && closed) return true;
    removeFile(stagedPath);
    return false;
}

} // namespace

RemoteApi::RemoteApi()
{
    loadHosts();
}

bool RemoteApi::fail(std::string message)
{
    error_ = std::move(message);
    return false;
}

bool RemoteApi::request(const RemoteHost& host, std::string path, const Json& body, std::size_t limit)
{
    HttpsRequest request;
    request.url = host.address + path;
    request.post = !body.is_null();
    if (request.post) request.body = body.dump(-1, ' ', false, Json::error_handler_t::replace);
    if (!host.token.empty()) {
        request.username = "opencode";
        request.password = host.token;
    }
    request.responseLimit = limit;
    if (!transport_.start(std::move(request))) return fail(transport_.error());
    error_.clear();
    cancelled_ = false;
    return true;
}

bool RemoteApi::pair(const std::string& qr)
{
    if (busy()) return fail("Wait for the current host request to finish.");
    RemoteHost host;
    std::string code;
    if (!parsePairing(qr, host.address, code)) {
        return fail("Scan an HTTPS QR code from opencode pair --remote.");
    }
    if (!request(host, std::string(pairingPath) + code, nullptr, maxPairingBytes)) return false;
    connected_ = {};
    candidate_ = std::move(host);
    action_ = RemoteAction::Pair;
    connectStep_ = ConnectStep::Redeem;
    return true;
}

bool RemoteApi::connect(std::size_t hostIndex)
{
    if (busy()) return fail("Wait for the current host request to finish.");
    if (hostIndex >= hosts_.size()) return fail("Select a paired host.");
    if (!request(hosts_[hostIndex], "/api/info", nullptr, maxInfoBytes)) return false;
    connected_ = {};
    candidate_ = hosts_[hostIndex];
    action_ = RemoteAction::Connect;
    connectStep_ = ConnectStep::Verify;
    return true;
}

bool RemoteApi::begin(RemoteAction action, std::string path, const Json& body)
{
    if (busy()) return fail("Wait for the current host request to finish.");
    if (!connectedHost()) return fail("Connect to a paired OpenCode host first.");
    if (!request(connected_, std::move(path), body, maxResponseBytes)) return false;
    action_ = action;
    return true;
}

bool RemoteApi::projects()
{
    return begin(RemoteAction::Projects, "/api/project");
}

bool RemoteApi::folders(const std::string& directory)
{
    if (!validArgument(directory)) return fail("Invalid host folder.");
    return begin(RemoteAction::Folders, "/api/fs/list" + locationQuery(directory));
}

bool RemoteApi::sessions(const std::string& directory, const std::string& cursor)
{
    if (!validArgument(directory) || !validArgument(cursor)) return fail("Invalid session listing.");
    std::string path = "/api/session?limit=16";
    if (cursor.empty()) {
        path += "&order=desc&archived=false";
        if (!directory.empty()) path += "&directory=" + encode(directory);
    } else {
        path += "&cursor=" + encode(cursor);
    }
    return begin(RemoteAction::Sessions, std::move(path));
}

bool RemoteApi::messages(const std::string& sessionId, const std::string& cursor)
{
    if (!validId(sessionId) || !validArgument(cursor)) return fail("Invalid transcript page.");
    const std::string page = cursor.empty() ? "&order=desc" : "&cursor=" + encode(cursor);
    return begin(RemoteAction::Messages, sessionPath(sessionId) + "/message?limit=8" + page);
}

bool RemoteApi::createSession(const std::string& directory)
{
    if (directory.empty() || !validArgument(directory)) return fail("Select a host folder first.");
    return begin(RemoteAction::CreateSession, "/api/session", {{"location", {{"directory", directory}}}});
}

bool RemoteApi::prompt(const std::string& sessionId, const std::string& text)
{
    if (!validId(sessionId) || text.empty() || text.size() > 16384) return fail("Invalid session prompt.");
    return begin(RemoteAction::Prompt, sessionPath(sessionId) + "/prompt", {{"text", text}});
}

bool RemoteApi::active()
{
    return begin(RemoteAction::Active, "/api/session/active");
}

bool RemoteApi::forms(const std::string& sessionId, const std::string& directory)
{
    if (sessionId.empty()) {
        if (!validArgument(directory)) return fail("Invalid host folder.");
        return begin(RemoteAction::Forms, "/api/form" + locationQuery(directory));
    }
    if (!validId(sessionId)) return fail("Invalid session.");
    return begin(RemoteAction::Forms, sessionPath(sessionId) + "/form");
}

bool RemoteApi::permissions(const std::string& directory)
{
    if (!validArgument(directory)) return fail("Invalid host folder.");
    return begin(RemoteAction::Permissions, "/api/permission/request" + locationQuery(directory));
}

bool RemoteApi::sessionPermissions(const std::string& sessionId)
{
    if (!validId(sessionId)) return fail("Invalid session.");
    return begin(RemoteAction::Permissions, sessionPath(sessionId) + "/permission");
}

bool RemoteApi::replyForm(const std::string& sessionId, const std::string& formId, const Json& answers)
{
    if (!validId(sessionId) || !validId(formId) || !answers.is_object()) return fail("Invalid form reply.");
    return begin(RemoteAction::ReplyForm, sessionPath(sessionId) + "/form/" + formId + "/reply",
                 {{"answer", answers}});
}

bool RemoteApi::replyPermission(const std::string& sessionId, const std::string& requestId,
                                const std::string& reply)
{
    if (!validId(sessionId) || !validId(requestId) || (reply != "once" && reply != "reject")) {
        return fail("Invalid permission reply.");
    }
    return begin(RemoteAction::ReplyPermission, sessionPath(sessionId) + "/permission/" + requestId + "/reply",
                 {{"decision", reply}});
}

void RemoteApi::cancel()
{
    if (!busy()) return;
    cancelled_ = true;
    transport_.cancel();
}

bool RemoteApi::take(RemoteResponse& response)
{
    HttpResponse http;
    if (!transport_.take(http)) return false;
    response = {};
    response.action = action_;
    response.status = http.status;
    const auto step = std::exchange(connectStep_, ConnectStep::None);
    if (cancelled_) {
        response.error = "Request cancelled.";
    } else if (!http.error.empty()) {
        response.error = std::move(http.error);
    } else if (http.status < 200 || http.status >= 300) {
        response.error = statusError(http.status, step == ConnectStep::Redeem);
    } else if (http.status != 204) {
        response.data = Json::parse(http.body, nullptr, false);
        if ((!response.data.is_object() && !response.data.is_array()) || response.data.is_discarded()) {
            response.data = nullptr;
            response.error = "OpenCode returned an incompatible response.";
        }
    }

    if (response.ok() && step == ConnectStep::Redeem) {
        candidate_.token = jsonString(response.data, "token");
        response.data = nullptr;
        if (!validKey(candidate_.token)) {
            response.error = "OpenCode did not return a valid pairing credential.";
        } else if (request(candidate_, "/api/info", nullptr, maxInfoBytes)) {
            connectStep_ = ConnectStep::Verify;
            return false;
        } else {
            response.error = error_;
        }
    } else if (response.ok() && step == ConnectStep::Verify) {
        if (jsonString(response.data, "version").empty()) {
            response.error = "This host did not identify itself as an OpenCode server.";
        } else {
            candidate_.name = hostLabel(jsonString(response.data, "hostname"), candidate_.address);
            connected_ = std::move(candidate_);
            if (action_ == RemoteAction::Pair) rememberHost(response);
        }
    }
    candidate_ = {};
    error_ = response.error;
    return true;
}

void RemoteApi::loadHosts()
{
    auto data = readSaved(hostsPath);
    if (!data.is_array()) data = readSaved(backupPath);
    if (!data.is_array()) return;
    for (const auto& item : data) {
        if (hosts_.size() >= maxHosts) break;
        RemoteHost host;
        host.address = origin(jsonString(item, "address"));
        host.token = jsonString(item, "token");
        if (host.address.empty() || !validKey(host.token)) continue;
        host.name = hostLabel(jsonString(item, "name"), host.address);
        auto duplicate = std::find_if(hosts_.begin(), hosts_.end(), [&](const auto& saved) {
            return saved.address == host.address;
        });
        if (duplicate == hosts_.end()) hosts_.push_back(std::move(host));
    }
}

bool RemoteApi::saveHosts(const std::vector<RemoteHost>& hosts, std::string& warning)
{
    if (mkdir("sdmc:/3ds", 0700) != 0 && errno != EEXIST) return false;
    if (mkdir(hostDirectory, 0700) != 0 && errno != EEXIST) return false;
    struct stat info {};
    const bool hadPrimary = stat(hostsPath, &info) == 0;
    if (hadPrimary ? !S_ISREG(info.st_mode) : errno != ENOENT) return false;
    if (!removeFile(stagedPath)) return false;
    Json entries = Json::array();
    for (const auto& host : hosts) {
        entries.push_back({{"name", host.name}, {"address", host.address}, {"token", host.token}});
    }
    if (!stageSaved(entries.dump())) return false;

    // libctru can unlink a rename destination. Preserve the existing list across replacement.
    if (hadPrimary && (!removeFile(backupPath) || std::rename(hostsPath, backupPath) != 0)) {
        removeFile(stagedPath);
        return false;
    }
    if (std::rename(stagedPath, hostsPath) != 0) {
        if (hadPrimary) std::rename(backupPath, hostsPath);
        removeFile(stagedPath);
        return false;
    }
    if (!removeFile(backupPath)) warning = "Could not remove the previous host list from the SD card.";
    return true;
}

void RemoteApi::rememberHost(RemoteResponse& response)
{
    auto updated = hosts_;
    auto found = std::find_if(updated.begin(), updated.end(), [&](const auto& host) {
        return host.address == connected_.address;
    });
    if (found != updated.end()) {
        *found = connected_;
    } else if (updated.size() < maxHosts) {
        updated.push_back(connected_);
    } else {
        response.warning = "Host list is full. This connection lasts until you leave Remote Client.";
        return;
    }
    if (saveHosts(updated, response.warning)) {
        hosts_ = std::move(updated);
    } else {
        response.warning = "Could not save the paired host to the SD card.";
    }
}

bool RemoteApi::forget(std::size_t index)
{
    if (busy()) return fail("Wait for the current host request to finish.");
    if (index >= hosts_.size()) return fail("Select a paired host.");
    const bool activeHost = hosts_[index].address == connected_.address;
    auto updated = hosts_;
    updated.erase(updated.begin() + index);
    std::string warning;
    if (!saveHosts(updated, warning)) return fail("Could not update paired hosts on the SD card.");
    hosts_ = std::move(updated);
    if (activeHost) connected_ = {};
    error_ = std::move(warning);
    return true;
}

} // namespace oc3ds
