#pragma once

#include <nlohmann/json.hpp>

#include <string>

namespace oc3ds {

class Workspace {
public:
    explicit Workspace(std::string root);

    nlohmann::json definitions() const;
    bool needsApproval(const std::string& tool) const;
    std::string describe(const std::string& tool, const nlohmann::json& args) const;
    std::string run(const std::string& tool, const nlohmann::json& args, bool approved) const;

private:
    std::string root_;
};

} // namespace oc3ds
