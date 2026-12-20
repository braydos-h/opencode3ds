#pragma once

#include <cstddef>
#include <deque>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace oc3ds {

struct ToolCall {
    std::string id;
    std::string name;
    nlohmann::json arguments;
};

struct Completion {
    std::string text;
    std::vector<ToolCall> calls;
    std::string error;
    bool truncated = false;
};

class Conversation {
public:
    explicit Conversation(std::string session, const nlohmann::json& tools);

    const std::string& session() const;
    void addUser(const std::string& prompt);
    std::string request(const std::string& model) const;
    Completion accept(const std::string& body);
    void addToolResult(const std::string& id, const std::string& result);
    void finish();
    void abandon();

private:
    struct Turn {
        nlohmann::json messages;
        std::size_t bytes;
    };

    std::string session_;
    nlohmann::json tools_;
    std::deque<Turn> history_;
    std::size_t historyBytes_ = 0;
    nlohmann::json current_ = nlohmann::json::array();
    std::vector<std::string> pendingTools_;
    bool finalReply_ = false;
};

std::string apiError(long status, const std::string& body);

}  // namespace oc3ds
