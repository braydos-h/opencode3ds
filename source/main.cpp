#include "network.hpp"
#include "opencode.hpp"
#include "screen.hpp"
#include "workspace.hpp"

#include <3ds.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <deque>
#include <exception>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <utility>
#include <vector>

namespace oc3ds {
namespace {

constexpr char appDirectory[] = "sdmc:/3ds/opencode3ds";
constexpr char workspaceDirectory[] = "sdmc:/3ds/opencode3ds/workspace";
constexpr char keyFile[] = "sdmc:/3ds/opencode3ds/api_key.txt";
constexpr char defaultModel[] = "deepseek-v4.1-flash";
constexpr std::size_t bottomWidth = 39;
constexpr std::size_t transcriptLimit = 1600;
constexpr unsigned maxModelSteps = 10;

bool ensureDirectory(const char* name)
{
    if (mkdir(name, 0700) == 0) return true;
    struct stat info {};
    return stat(name, &info) == 0 && S_ISDIR(info.st_mode);
}

std::string sessionId()
{
    std::array<unsigned char, 16> bytes{};
    if (R_FAILED(psInit())) return {};
    const Result result = PS_GenerateRandomBytes(bytes.data(), bytes.size());
    psExit();
    if (R_FAILED(result)) return {};

    constexpr char hex[] = "0123456789abcdef";
    std::string id = "ses_";
    for (unsigned char byte : bytes) {
        id += hex[byte >> 4];
        id += hex[byte & 0xf];
    }
    return id;
}

std::string keyboard(const char* hint, const char* confirm, int limit, bool secret)
{
    SwkbdState state;
    swkbdInit(&state, SWKBD_TYPE_QWERTY, 2, limit);
    swkbdSetHintText(&state, hint);
    swkbdSetButton(&state, SWKBD_BUTTON_LEFT, "Cancel", false);
    swkbdSetButton(&state, SWKBD_BUTTON_RIGHT, confirm, true);
    swkbdSetValidation(&state, SWKBD_NOTEMPTY_NOTBLANK, 0, 0);
    if (secret) swkbdSetPasswordMode(&state, SWKBD_PASSWORD_HIDE);
    else swkbdSetFeatures(&state, SWKBD_MULTILINE | SWKBD_PREDICTIVE_INPUT);

    std::vector<char> buffer(static_cast<std::size_t>(limit) * 4 + 1);
    if (swkbdInputText(&state, buffer.data(), buffer.size()) != SWKBD_BUTTON_CONFIRM) return {};
    return buffer.data();
}

std::string trimKey(std::string key)
{
    const std::size_t start = key.find_first_not_of(" \r\n\t");
    if (start == std::string::npos) return {};
    return key.substr(start, key.find_last_not_of(" \r\n\t") - start + 1);
}

std::vector<std::string> codingModels(const std::string& body)
{
    const auto catalog = nlohmann::json::parse(body, nullptr, false);
    if (!catalog.is_object() || !catalog.contains("data") || !catalog["data"].is_array()) return {};

    std::vector<std::string> models;
    for (const auto& entry : catalog["data"]) {
        if (!entry.is_object() || !entry.contains("type") || entry["type"] != "chat" ||
            !entry.contains("id") || !entry["id"].is_string() ||
            !entry.contains("capabilities") || !entry["capabilities"].is_object()) continue;
        const auto& capabilities = entry["capabilities"];
        if (!capabilities.contains("tools") || !capabilities["tools"].is_object() ||
            !capabilities["tools"].contains("supported") || capabilities["tools"]["supported"] != true) continue;
        const auto& id = entry["id"].get_ref<const std::string&>();
        if (!id.empty() && id.size() <= 128) models.push_back(id);
    }
    std::sort(models.begin(), models.end());
    models.erase(std::unique(models.begin(), models.end()), models.end());
    return models;
}

enum class View { Chat, Models, Review, Reset };

struct Line {
    std::string text;
    int color = 37;
};

class App {
public:
    App()
    {
        consoleInit(GFX_TOP, &top_);
        consoleInit(GFX_BOTTOM, &bottom_);
        if (!ensureDirectory("sdmc:/3ds") || !ensureDirectory(appDirectory) ||
            !ensureDirectory(workspaceDirectory)) {
            workspaceReady_ = false;
            append("Could not open the SD workspace.", 33);
        } else {
            append("Put your project files in this SD folder:", 36);
            append("/3ds/opencode3ds/workspace");
        }
        readKeyFile();
        if (!network_.error().empty()) append(network_.error(), 33);
        if (key_.empty()) append("Press Y to enter your OpenCode Console API key.", 36);
        else append("Press A to ask about your project.", 36);
    }

    void run()
    {
        while (aptMainLoop()) {
            hidScanInput();
            if (!input(hidKeysDown())) break;
            pollNetwork();
            if (dirty_) {
                draw();
                gfxFlushBuffers();
                gfxSwapBuffers();
                dirty_ = false;
            }
            gspWaitForVBlank();
        }
    }

private:
    void readKeyFile()
    {
        std::FILE* file = std::fopen(keyFile, "rb");
        if (!file) return;
        std::array<char, 520> bytes{};
        const auto count = std::fread(bytes.data(), 1, bytes.size(), file);
        const bool complete = !std::ferror(file) && std::feof(file);
        std::fclose(file);
        const auto key = trimKey(std::string(bytes.data(), count));
        if (complete && validKey(key)) key_ = key;
        else append("The API key file could not be read as one key.", 33);
    }

    void append(std::string_view text, int color = 37)
    {
        for (auto& line : wrapText(text, topWidth)) transcript_.push_back({std::move(line), color});
        while (transcript_.size() > transcriptLimit) transcript_.pop_front();
        scroll_ = lastPage(transcript_.size());
        dirty_ = true;
    }

    static std::size_t lastPage(std::size_t rows)
    {
        return rows > topRows ? rows - topRows : 0;
    }

    void scroll(u32 keys, std::size_t rows)
    {
        if (keys & (KEY_UP | KEY_DOWN | KEY_L | KEY_R)) {
            if (keys & (KEY_UP | KEY_L)) {
                const std::size_t step = keys & KEY_L ? topRows : 1;
                scroll_ = scroll_ > step ? scroll_ - step : 0;
            } else {
                const std::size_t step = keys & KEY_R ? topRows : 1;
                scroll_ = std::min(scroll_ + step, lastPage(rows));
            }
            dirty_ = true;
        }
    }

    void enterKey()
    {
        std::string key = trimKey(keyboard("OpenCode Console API key", "Use key", 512, true));
        dirty_ = true;
        if (key.empty()) return;
        if (!validKey(key)) {
            append("Use one API key with no spaces or line breaks.", 33);
            return;
        }
        if (key != key_) {
            key_ = std::move(key);
            conversation_.reset();
            transcript_.clear();
            models_.clear();
            model_ = defaultModel;
        }
        append("Key loaded. Press A to enter a prompt.", 36);
    }

    void fetchModels()
    {
        if (key_.empty()) {
            enterKey();
            return;
        }
        if (!network_.start(RequestKind::Models, key_)) {
            view_ = View::Chat;
            append(network_.error(), 33);
            return;
        }
        pending_ = RequestKind::Models;
        busy_ = true;
        cancelling_ = false;
        dirty_ = true;
    }

    void startPrompt()
    {
        if (key_.empty()) {
            enterKey();
            return;
        }
        const std::string prompt = keyboard("What should OpenCode do?", "Send", 480, false);
        dirty_ = true;
        if (prompt.empty()) return;
        try {
            if (!conversation_) {
                const std::string id = sessionId();
                if (id.empty()) {
                    append("Could not get a session ID from the 3DS.", 33);
                    return;
                }
                conversation_ = std::make_unique<Conversation>(
                    id, workspaceReady_ ? workspace_.definitions() : nlohmann::json::array());
            }
            conversation_->addUser(prompt);
            append("", 37);
            append("You", 36);
            append(prompt);
            modelSteps_ = 0;
            sendCompletion();
        } catch (const std::exception& error) {
            failTurn(error.what());
        }
    }

    void sendCompletion()
    {
        if (modelSteps_ >= maxModelSteps) {
            failTurn("The turn reached its model step limit.");
            return;
        }
        if (!network_.start(RequestKind::Completion, key_, conversation_->session(),
                            conversation_->request(model_))) {
            failTurn(network_.error());
            return;
        }
        ++modelSteps_;
        pending_ = RequestKind::Completion;
        busy_ = true;
        cancelling_ = false;
        dirty_ = true;
    }

    void pollNetwork()
    {
        if (!busy_) return;
        HttpResponse response;
        if (!network_.take(response)) return;
        busy_ = false;
        dirty_ = true;
        if (cancelling_) response.error = "Request cancelled.";
        std::string error = std::move(response.error);
        if (error.empty() && (response.status < 200 || response.status >= 300)) {
            error = apiError(response.status, response.body);
        }
        if (pending_ == RequestKind::Models) {
            auto list = error.empty() ? codingModels(response.body) : std::vector<std::string>{};
            if (list.empty()) {
                view_ = View::Chat;
                append(error.empty() ? "No Go coding models were listed for this key." : error, 33);
            } else {
                models_ = std::move(list);
                openModels();
            }
            return;
        }
        if (!error.empty()) {
            failTurn(error);
            return;
        }
        try {
            Completion completion = conversation_->accept(response.body);
            if (!completion.error.empty()) {
                failTurn(completion.error);
                return;
            }
            if (!completion.text.empty()) {
                append("OpenCode Go", 32);
                append(completion.text);
            }
            if (completion.truncated) append("The model reached its output limit.", 33);
            if (completion.calls.empty()) {
                conversation_->finish();
            } else {
                calls_ = std::move(completion.calls);
                nextCall_ = 0;
                advanceTools();
            }
        } catch (const std::exception& exception) {
            failTurn(exception.what());
        }
    }

    void advanceTools()
    {
        for (; nextCall_ < calls_.size(); ++nextCall_) {
            const auto& call = calls_[nextCall_];
            if (workspace_.needsApproval(call.name) && call.arguments.is_object()) {
                view_ = View::Review;
                review_ = wrapText(workspace_.describe(call.name, call.arguments), topWidth);
                if (call.name == "write_file" && call.arguments.contains("content") &&
                    call.arguments["content"].is_string()) {
                    review_.emplace_back();
                    review_.emplace_back("Proposed file content");
                    auto lines = wrapText(call.arguments["content"].get_ref<const std::string&>(), topWidth, true);
                    for (auto& line : lines) review_.push_back(std::move(line));
                }
                scroll_ = 0;
                dirty_ = true;
                return;
            }
            append(workspace_.describe(call.name, call.arguments), 36);
            conversation_->addToolResult(call.id, workspace_.run(call.name, call.arguments, false));
        }
        calls_.clear();
        sendCompletion();
    }

    void resolveTool(bool approved)
    {
        view_ = View::Chat;
        review_.clear();
        try {
            const auto& call = calls_[nextCall_];
            const auto result = workspace_.run(call.name, call.arguments, approved);
            append(result, approved ? 36 : 33);
            conversation_->addToolResult(call.id, result);
            ++nextCall_;
            advanceTools();
        } catch (const std::exception& exception) {
            failTurn(exception.what());
        }
    }

    void failTurn(const std::string& reason)
    {
        if (conversation_) conversation_->abandon();
        calls_.clear();
        review_.clear();
        view_ = View::Chat;
        append(reason.empty() ? "Could not finish the turn." : reason, 33);
    }

    void openModels()
    {
        view_ = View::Models;
        const auto current = std::find(models_.begin(), models_.end(), model_);
        selection_ = current == models_.end() ? 0 : static_cast<std::size_t>(current - models_.begin());
        dirty_ = true;
    }

    bool input(u32 keys)
    {
        if (!keys) return true;
        if (busy_) {
            if (keys & KEY_B) {
                network_.cancel();
                cancelling_ = true;
                dirty_ = true;
            }
            if (view_ == View::Chat) scroll(keys, transcript_.size());
            return true;
        }
        if (view_ == View::Review) {
            if (keys & KEY_B) resolveTool(false);
            else if (keys & KEY_A) resolveTool(true);
            else scroll(keys, review_.size());
        } else if (view_ == View::Models) {
            if (keys & KEY_B) view_ = View::Chat;
            else if (keys & KEY_R) fetchModels();
            else if (keys & KEY_UP) selection_ = selection_ > 0 ? selection_ - 1 : models_.size() - 1;
            else if (keys & KEY_DOWN) selection_ = (selection_ + 1) % models_.size();
            else if (keys & KEY_A) {
                if (model_ != models_[selection_]) {
                    model_ = models_[selection_];
                    conversation_.reset();
                    transcript_.clear();
                    append("New conversation with " + model_ + ".", 36);
                }
                view_ = View::Chat;
            }
            dirty_ = true;
        } else if (view_ == View::Reset) {
            if (keys & KEY_A) {
                conversation_.reset();
                transcript_.clear();
                append("New conversation. Press A to enter a prompt.", 36);
                view_ = View::Chat;
            } else if (keys & KEY_B) view_ = View::Chat;
            dirty_ = true;
        } else {
            if (keys & KEY_START) return false;
            if (keys & KEY_A) startPrompt();
            else if (keys & KEY_Y) enterKey();
            else if (keys & KEY_X) {
                if (models_.empty()) fetchModels();
                else openModels();
            } else if (keys & KEY_SELECT) {
                view_ = View::Reset;
                dirty_ = true;
            } else scroll(keys, transcript_.size());
        }
        return true;
    }

    void drawTop()
    {
        consoleSelect(&top_);
        drawLine(0, "OpenCode Go", 36);
        drawLine(1, view_ == View::Review ? "Review proposed workspace change" : model_);
        drawLine(2, std::string(topWidth, '-'), 36);

        const std::size_t firstModel = selection_ < topRows ? 0 : selection_ + 1 - topRows;
        for (std::size_t row = 0; row < topRows; ++row) {
            const int screenRow = static_cast<int>(row) + 3;
            const std::size_t index = scroll_ + row;
            if (view_ == View::Models && firstModel + row < models_.size()) {
                const std::size_t item = firstModel + row;
                const bool selected = item == selection_;
                const std::string mark = models_[item] == model_ ? " *" : "";
                drawLine(screenRow, (selected ? "> " : "  ") + models_[item] + mark, selected ? 32 : 37);
            } else if (view_ == View::Review && index < review_.size()) {
                drawLine(screenRow, review_[index]);
            } else if ((view_ == View::Chat || view_ == View::Reset) && index < transcript_.size()) {
                drawLine(screenRow, transcript_[index].text, transcript_[index].color);
            } else drawLine(screenRow, "");
        }
        drawLine(27, std::string(topWidth, '-'), 36);
        const auto rows = view_ == View::Review ? review_.size() : transcript_.size();
        if (view_ == View::Models) {
            drawLine(28, std::to_string(models_.size()) + " coding models available", 36);
        } else if (rows > topRows) {
            drawLine(28, "Lines " + std::to_string(scroll_ + 1) + "-" +
                std::to_string(std::min(scroll_ + topRows, rows)) + " of " + std::to_string(rows), 36);
        } else drawLine(28, "");
    }

    void drawBottom()
    {
        consoleSelect(&bottom_);
        auto line = [](int row, const std::string& text, int color = 37) {
            drawLine(row, text, color, bottomWidth);
        };
        for (int row = 0; row < 29; ++row) line(row, "");
        line(0, "OpenCode Go controls", 36);
        line(1, std::string(bottomWidth, '-'), 36);
        if (busy_) {
            line(3, cancelling_ ? "Cancelling..." : pending_ == RequestKind::Models ?
                "Loading Go models..." : "Waiting for OpenCode Go...", 33);
            line(5, "B       Cancel request");
        } else if (view_ == View::Review) {
            line(3, "Apply this SD card change?", 33);
            line(5, "A       Approve");
            line(6, "B       Decline");
            line(8, "Up/Down Scroll preview");
            line(9, "L/R     Previous/next page");
        } else if (view_ == View::Models) {
            line(3, "Choose an OpenCode Go model", 36);
            line(5, "Up/Down Choose model");
            line(6, "A       Start chat with model");
            line(7, "B       Back");
            line(8, "R       Refresh list");
        } else if (view_ == View::Reset) {
            line(3, "Start a new conversation?", 33);
            line(5, "A       Start new chat");
            line(6, "B       Keep this chat");
        } else {
            line(3, key_.empty() ? "API key required" : "API key loaded", key_.empty() ? 33 : 32);
            line(5, "A       Enter prompt");
            line(6, "X       Choose Go model");
            line(7, "Y       Enter API key");
            line(8, "SELECT  New conversation");
            line(9, "START   Exit");
            line(11, "Up/Down Scroll transcript");
            line(12, "L/R     Previous/next page");
        }
        line(18, "SD workspace", 36);
        line(19, "/3ds/opencode3ds/workspace");
        line(21, "Go can read files in this folder.");
        line(22, "File changes require your approval.");
    }

    void draw()
    {
        drawTop();
        drawBottom();
        std::fflush(stdout);
    }

    PrintConsole top_{};
    PrintConsole bottom_{};
    GoNetwork network_;
    Workspace workspace_{workspaceDirectory};
    std::unique_ptr<Conversation> conversation_;
    std::deque<Line> transcript_;
    std::vector<std::string> review_;
    std::vector<std::string> models_;
    std::vector<ToolCall> calls_;
    std::string key_;
    std::string model_ = defaultModel;
    std::size_t scroll_ = 0;
    std::size_t selection_ = 0;
    std::size_t nextCall_ = 0;
    unsigned modelSteps_ = 0;
    View view_ = View::Chat;
    RequestKind pending_ = RequestKind::Models;
    bool workspaceReady_ = true;
    bool busy_ = false;
    bool cancelling_ = false;
    bool dirty_ = true;
};

} // namespace
} // namespace oc3ds

int main()
{
    gfxInitDefault();
    const bool romfsMounted = R_SUCCEEDED(romfsInit());
    {
        oc3ds::App app;
        app.run();
    }
    if (romfsMounted) romfsExit();
    gfxExit();
    return 0;
}
