#pragma once

#include "screen.hpp"

#include <memory>
#include <optional>
#include <string>

namespace oc3ds {

class QrScanner {
public:
    QrScanner();
    ~QrScanner();
    QrScanner(const QrScanner&) = delete;
    QrScanner& operator=(const QrScanner&) = delete;

    bool start();
    void stop();
    bool active() const;
    std::optional<std::string> poll();
    const std::string& error() const { return error_; }
    void drawPreview(const Screen& screen, Rect bounds) const;

private:
    struct State;
    std::unique_ptr<State> state_;
    std::string error_;

    bool fail(const char* message);
};

} // namespace oc3ds
