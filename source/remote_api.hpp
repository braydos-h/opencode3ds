#pragma once

#include "network.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <string>
#include <vector>

namespace oc3ds {

enum class RemoteAction {
    Pair, Connect, Projects, Folders, Sessions, Messages, CreateSession,
    Prompt, Active, Forms, Permissions, ReplyForm, ReplyPermission
};

struct RemoteResponse {
    RemoteAction action = RemoteAction::Connect;
    long status = 0;
    nlohmann::json data;
    std::string error;
    std::string warning;

    bool ok() const { return status >= 200 && status < 300 && error.empty(); }
};

class RemoteApi;

struct RemoteHost {
    std::string name;
    std::string address;

private:
    friend class RemoteApi;
    std::string token;
};

class RemoteApi {
public:
    RemoteApi();

    const std::vector<RemoteHost>& hosts() const { return hosts_; }
    const RemoteHost* connectedHost() const { return connected_.address.empty() ? nullptr : &connected_; }
    bool forget(std::size_t index);

    bool pair(const std::string& qr);
    bool connect(std::size_t hostIndex);
    bool projects();
    bool folders(const std::string& directory = {});
    bool sessions(const std::string& directory, const std::string& cursor = {});
    bool messages(const std::string& sessionId, const std::string& cursor = {});
    bool createSession(const std::string& directory);
    bool prompt(const std::string& sessionId, const std::string& text);
    bool active();
    bool forms(const std::string& sessionId, const std::string& directory = {});
    bool permissions(const std::string& directory);
    bool sessionPermissions(const std::string& sessionId);
    bool replyForm(const std::string& sessionId, const std::string& formId,
                   const nlohmann::json& answers);
    bool replyPermission(const std::string& sessionId, const std::string& requestId,
                         const std::string& reply);

    // Cancelling is asynchronous. Take the final result before starting another request.
    bool busy() const { return transport_.busy(); }
    void cancel();
    bool take(RemoteResponse& response);
    const std::string& error() const { return error_; }

private:
    enum class ConnectStep { None, Redeem, Verify };

    bool fail(std::string message);
    bool request(const RemoteHost& host, std::string path, const nlohmann::json& body,
                 std::size_t limit);
    bool begin(RemoteAction action, std::string path, const nlohmann::json& body = nullptr);
    void loadHosts();
    bool saveHosts(const std::vector<RemoteHost>& hosts, std::string& warning);
    void rememberHost(RemoteResponse& response);

    HttpsNetwork transport_;
    std::vector<RemoteHost> hosts_;
    RemoteHost connected_;
    RemoteHost candidate_;
    RemoteAction action_ = RemoteAction::Connect;
    ConnectStep connectStep_ = ConnectStep::None;
    bool cancelled_ = false;
    std::string error_;
};

} // namespace oc3ds
