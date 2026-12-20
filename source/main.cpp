#include "network.hpp"
#include "opencode.hpp"
#include "remote_client.hpp"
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
constexpr int contentTop = 50;
constexpr int rowHeight = 10;
constexpr std::size_t topRows = 16;
constexpr std::size_t contentColumns = 43;
constexpr std::size_t transcriptLimit = 1600;
constexpr std::size_t maxModelIdLength = 128;
constexpr unsigned maxModelSteps = 10;

namespace palette {
constexpr Color canvas = 0x0B151C;
constexpr Color panel = 0x14252E;
constexpr Color raised = 0x203640;
constexpr Color border = 0x304952;
constexpr Color ink = 0x0B2525;
constexpr Color text = 0xEDF5F4;
constexpr Color muted = 0xA6BDBF;
constexpr Color subdued = 0x7E999E;
constexpr Color teal = 0x7DE8D1;
constexpr Color blue = 0xA9CDFE;
constexpr Color amber = 0xFFD293;
}

enum class Mode { RemoteClient, LocalAgent, Exit };

struct ModeChoice {
    Mode mode;
    Rect bounds;
    const char* title;
    const char* description;
};

constexpr std::array<ModeChoice, 2> modeChoices{{
    {Mode::RemoteClient, {20, 43, 280, 60}, "Remote Client", "Use OpenCode on a PC or server"},
    {Mode::LocalAgent, {20, 115, 280, 60}, "Local Agent", "Work in the 3DS SD workspace"},
}};

void drawModePicker(std::size_t selected)
{
    const Screen top(GFX_TOP);
    top.fill({0, 0, 400, 240}, palette::canvas);
    top.fill({18, 58, 364, 124}, palette::panel);
    top.fill({18, 58, 3, 124}, palette::teal);
    top.text(42, 84, "OpenCode", palette::text, 3);
    top.text(42, 125, "Choose a mode to start.", palette::muted);

    const Screen bottom(GFX_BOTTOM);
    bottom.fill({0, 0, 320, 240}, palette::canvas);
    for (std::size_t i = 0; i < modeChoices.size(); ++i) {
        const auto& choice = modeChoices[i];
        const bool focused = selected == i;
        const Rect r = choice.bounds;
        bottom.fill(r, focused ? palette::teal : palette::border);
        bottom.fill({r.x + 2, r.y + 2, r.w - 4, r.h - 4}, focused ? palette::raised : palette::panel);
        bottom.text(r.x + 10, r.y + 13, choice.title, focused ? palette::teal : palette::text, 2);
        bottom.text(r.x + 10, r.y + 39, choice.description, palette::muted);
    }
    bottom.text(20, 210, "A Select", palette::text);
    bottom.text(172, 210, "START Exit", palette::muted);
    gfxFlushBuffers();
    gfxSwapBuffers();
}

Mode selectMode()
{
    std::size_t selected = 0;
    bool redraw = true;
    while (aptMainLoop()) {
        if (redraw) {
            drawModePicker(selected);
            redraw = false;
        }
        hidScanInput();
        const u32 keys = hidKeysDown();
        if (keys & KEY_START) break;
        if (keys & KEY_TOUCH) {
            touchPosition touch{};
            hidTouchRead(&touch);
            for (const auto& choice : modeChoices) {
                if (choice.bounds.contains(touch.px, touch.py)) return choice.mode;
            }
        }
        if (keys & (KEY_UP | KEY_DOWN)) {
            selected = keys & KEY_UP ? 0 : modeChoices.size() - 1;
            redraw = true;
        }
        if (keys & KEY_A) return modeChoices[selected].mode;
        gspWaitForVBlank();
    }
    return Mode::Exit;
}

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
        if (!id.empty() && id.size() <= maxModelIdLength) models.push_back(id);
    }
    std::sort(models.begin(), models.end());
    models.erase(std::unique(models.begin(), models.end()), models.end());
    return models;
}

std::string modelLabel(std::string_view id, std::size_t columns = maxModelIdLength)
{
    std::string name(id);
    std::replace_if(name.begin(), name.end(), [](unsigned char byte) { return byte < ' '; }, '?');
    name = displayText(name);
    if (name.size() <= columns) return name;
    const auto prefix = (columns - 3) / 2;
    const auto suffix = columns - 3 - prefix;
    return name.substr(0, prefix) + "..." + name.substr(name.size() - suffix);
}

enum class View { Chat, Models, Review, Reset };

struct Line {
    std::string text;
    Color color = palette::text;
    bool heading = false;
};

enum class ButtonStyle { Secondary, Primary, Warning };

struct Control {
    Rect bounds{};
    std::string_view label;
    std::string_view shortcut;
    u32 key = 0;
    ButtonStyle style = ButtonStyle::Secondary;
    bool enabled = true;
};

class App {
public:
    App()
    {
        if (!ensureDirectory("sdmc:/3ds") || !ensureDirectory(appDirectory) ||
            !ensureDirectory(workspaceDirectory)) {
            workspaceReady_ = false;
            append("Could not open the SD workspace.", palette::amber);
        }
        readKeyFile();
        if (!network_.error().empty()) append(network_.error(), palette::amber);
    }

    void run()
    {
        hidSetRepeatParameters(20, 5);
        while (aptMainLoop()) {
            hidScanInput();
            u32 keys = hidKeysDown();
            if (keys == KEY_TOUCH) keys = touchKey();
            keys |= hidKeysDownRepeat() & (KEY_UP | KEY_DOWN);
            if (!input(keys)) break;
            pollNetwork();
            if (busy_ && ++activityFrame_ % 12 == 0) dirty_ = true;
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
        else append("The API key file could not be read as one key.", palette::amber);
    }

    void append(std::string_view text, Color color = palette::text, bool heading = false)
    {
        const bool following = chatScroll_ == lastPage(transcript_.size());
        for (auto& line : wrapText(text, contentColumns)) {
            transcript_.push_back({std::move(line), color, heading});
        }
        while (transcript_.size() > transcriptLimit) {
            transcript_.pop_front();
            if (chatScroll_ > 0) --chatScroll_;
        }
        if (following) chatScroll_ = lastPage(transcript_.size());
        dirty_ = true;
    }

    void appendMessage(std::string_view speaker, std::string_view message, Color color)
    {
        if (!transcript_.empty()) append("");
        append(speaker, color, true);
        append(message);
    }

    static std::size_t lastPage(std::size_t rows)
    {
        return rows > topRows ? rows - topRows : 0;
    }

    void scroll(u32 keys, std::size_t rows, std::size_t& position)
    {
        if (keys & (KEY_UP | KEY_DOWN | KEY_L | KEY_R)) {
            if (keys & (KEY_UP | KEY_L)) {
                const std::size_t step = keys & KEY_L ? topRows : 1;
                position = position > step ? position - step : 0;
            } else {
                const std::size_t step = keys & KEY_R ? topRows : 1;
                position = std::min(position + step, lastPage(rows));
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
            append("Use one API key with no spaces or line breaks.", palette::amber);
            return;
        }
        if (key != key_) {
            key_ = std::move(key);
            conversation_.reset();
            transcript_.clear();
            chatScroll_ = 0;
            models_.clear();
            model_ = defaultModel;
        }
    }

    void fetchModels()
    {
        if (key_.empty()) {
            enterKey();
            return;
        }
        if (!network_.start(RequestKind::Models, key_)) {
            view_ = View::Chat;
            append(network_.error(), palette::amber);
            return;
        }
        pending_ = RequestKind::Models;
        busy_ = true;
        cancelling_ = false;
        activityFrame_ = 0;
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
                    append("Could not get a session ID from the 3DS.", palette::amber);
                    return;
                }
                conversation_ = std::make_unique<Conversation>(
                    id, workspaceReady_ ? workspace_.definitions() : nlohmann::json::array());
            }
            conversation_->addUser(prompt);
            chatScroll_ = lastPage(transcript_.size());
            appendMessage("You", prompt, palette::blue);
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
        activityFrame_ = 0;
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
                append(error.empty() ? "No Go coding models were listed for this key." : error, palette::amber);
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
                appendMessage("OpenCode Go", completion.text, palette::teal);
            }
            if (completion.truncated) append("The model reached its output limit.", palette::amber);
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
                review_.clear();
                for (auto& line : wrapText(workspace_.describe(call.name, call.arguments), contentColumns)) {
                    review_.push_back({std::move(line), palette::amber});
                }
                if (call.name == "write_file" && call.arguments.contains("content") &&
                    call.arguments["content"].is_string()) {
                    review_.emplace_back();
                    review_.push_back({"Proposed file content", palette::blue, true});
                    for (auto& line : wrapText(call.arguments["content"].get_ref<const std::string&>(),
                                               contentColumns, true)) {
                        review_.push_back({std::move(line)});
                    }
                }
                reviewScroll_ = 0;
                dirty_ = true;
                return;
            }
            append(workspace_.describe(call.name, call.arguments), palette::teal);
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
            append(result, approved ? palette::teal : palette::amber);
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
        append(reason.empty() ? "Could not finish the turn." : reason, palette::amber);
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
            if (keys & KEY_B && !cancelling_) {
                network_.cancel();
                cancelling_ = true;
                dirty_ = true;
            }
            if (view_ == View::Chat) scroll(keys, transcript_.size(), chatScroll_);
            return true;
        }
        if (view_ == View::Review) {
            if (keys & KEY_B) resolveTool(false);
            else if (keys & KEY_A) resolveTool(true);
            else scroll(keys, review_.size(), reviewScroll_);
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
                    chatScroll_ = 0;
                }
                view_ = View::Chat;
            }
            dirty_ = true;
        } else if (view_ == View::Reset) {
            if (keys & KEY_A) {
                conversation_.reset();
                transcript_.clear();
                chatScroll_ = 0;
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
            } else scroll(keys, transcript_.size(), chatScroll_);
        }
        return true;
    }

    std::array<Control, 7> controls() const
    {
        constexpr auto primary = ButtonStyle::Primary;
        constexpr auto secondary = ButtonStyle::Secondary;
        constexpr Rect wide{16, 53, 288, 35};
        constexpr Rect left{16, 95, 140, 31};
        constexpr Rect right{164, 95, 140, 31};
        constexpr Rect lowerLeft{16, 132, 140, 31};
        constexpr Rect lowerRight{164, 132, 140, 31};

        const bool review = view_ == View::Review;
        const auto rows = review ? review_.size() : transcript_.size();
        const auto position = review ? reviewScroll_ : chatScroll_;
        Control previous, next;
        if (rows > topRows) {
            previous = {{16, 170, 140, 29}, "Page up", "L", KEY_L, secondary, position > 0};
            next = {{164, 170, 140, 29}, "Page down", "R", KEY_R, secondary, position < lastPage(rows)};
        }

        if (busy_) {
            Control cancel;
            if (!cancelling_) cancel = {lowerLeft, "Cancel", "B", KEY_B};
            if (view_ == View::Chat) return {cancel, previous, next};
            return {cancel};
        }
        if (review) {
            return {Control{left, "Decline", "B", KEY_B},
                    Control{right, "Apply change", "A", KEY_A, ButtonStyle::Warning}, previous, next};
        }
        if (view_ == View::Models) {
            const bool current = models_[selection_] == model_;
            return {Control{{16, 95, 288, 31}, current ? "Keep current model" : "Use this model", "A", KEY_A, primary},
                    Control{lowerLeft, "Back", "B", KEY_B},
                    Control{lowerRight, "Refresh list", "R", KEY_R},
                    Control{{16, 170, 140, 29}, "Previous", "UP", KEY_UP, secondary, models_.size() > 1},
                    Control{{164, 170, 140, 29}, "Next", "DOWN", KEY_DOWN, secondary, models_.size() > 1}};
        }
        if (view_ == View::Reset) {
            return {Control{left, "Keep chat", "B", KEY_B},
                    Control{right, "New chat", "A", KEY_A, ButtonStyle::Warning}};
        }
        if (key_.empty()) {
            return {Control{wide, "Enter API key", "Y", KEY_Y, primary},
                    Control{lowerLeft, "Exit", "START", KEY_START}, previous, next};
        }
        return {Control{wide, "Enter prompt", "A", KEY_A, primary},
                Control{left, "Choose model", "X", KEY_X},
                Control{right, "API key", "Y", KEY_Y},
                Control{lowerLeft, "New chat", "SELECT", KEY_SELECT},
                Control{lowerRight, "Exit", "START", KEY_START}, previous, next};
    }

    u32 touchKey() const
    {
        touchPosition touch{};
        hidTouchRead(&touch);
        for (const auto& control : controls()) {
            if (control.key && control.enabled && control.bounds.contains(touch.px, touch.py)) {
                return control.key;
            }
        }
        return 0;
    }

    static void drawControl(const Screen& screen, const Control& control)
    {
        const auto bounds = control.bounds;
        const bool filled = control.style != ButtonStyle::Secondary;
        const Color background = !control.enabled ? palette::panel :
            control.style == ButtonStyle::Primary ? palette::teal :
            control.style == ButtonStyle::Warning ? palette::amber : palette::raised;
        const Color label = !control.enabled ? palette::subdued : filled ? palette::ink : palette::text;
        const int shortcutWidth = static_cast<int>(control.shortcut.size()) * 8 + 8;
        const int shortcutX = bounds.x + bounds.w - shortcutWidth - 6;
        const int textY = bounds.y + (bounds.h - 8) / 2;
        screen.fill(bounds, background);
        if (!filled && control.enabled) screen.fill({bounds.x, bounds.y, bounds.w, 1}, palette::border);
        screen.fill({shortcutX, textY - 3, shortcutWidth, 14}, filled ? palette::ink : palette::canvas);
        screen.line(bounds.x + 8, textY, control.label, label,
                    static_cast<std::size_t>((shortcutX - bounds.x - 12) / 8));
        screen.text(shortcutX + 4, textY, control.shortcut, filled ? background :
                    control.enabled ? palette::teal : palette::subdued);
    }

    static void drawScrollbar(const Screen& screen, std::size_t position, std::size_t rows)
    {
        if (rows <= topRows) return;
        constexpr int height = rowHeight * topRows;
        const int thumb = std::max(10, static_cast<int>(height * topRows / rows));
        const int offset = static_cast<int>((height - thumb) * position / lastPage(rows));
        screen.fill({376, contentTop, 4, height}, palette::panel);
        screen.fill({376, contentTop + offset, 4, thumb}, palette::teal);
    }

    void drawTop(const Screen& screen) const
    {
        const bool review = view_ == View::Review;
        const bool models = view_ == View::Models;
        screen.fill({0, 0, 400, 240}, palette::canvas);
        screen.fill({0, 0, 400, 44}, palette::panel);
        screen.fill({0, 43, 400, 1}, palette::border);
        screen.fill({16, 11, 20, 20}, palette::teal);
        screen.text(22, 17, ">", palette::ink);
        screen.text(44, 8, "OpenCode Go", palette::text, 2);
        screen.text(45, 29, review ? "WORKSPACE REVIEW" : models ? "MODEL PICKER" : "CONVERSATION", palette::muted);
        screen.text(232, 10, review ? "SD WORKSPACE" : "ACTIVE MODEL", palette::subdued);
        screen.text(232, 24, review ? "Approval needed" : modelLabel(model_, 19),
                    review ? palette::amber : palette::teal);
        screen.fill({0, 216, 400, 24}, palette::panel);
        screen.fill({0, 216, 400, 1}, palette::border);

        if (models) {
            const auto first = std::min(selection_ / topRows * topRows, lastPage(models_.size()));
            for (std::size_t item = first; item < std::min(first + topRows, models_.size()); ++item) {
                const int y = contentTop + static_cast<int>(item - first) * rowHeight;
                if (item == selection_) {
                    screen.fill({16, y, 352, rowHeight}, palette::raised);
                    screen.fill({16, y, 2, rowHeight}, palette::teal);
                }
                screen.text(24, y + 1, modelLabel(models_[item], 34), item == selection_ ? palette::teal : palette::text);
                if (models_[item] == model_) screen.text(316, y + 1, "ACTIVE", palette::muted);
            }
            drawScrollbar(screen, first, models_.size());
            screen.text(16, 225, std::to_string(selection_ + 1) + " of " +
                        std::to_string(models_.size()) + " models", palette::muted);
            return;
        }
        if (!review && transcript_.empty()) {
            screen.fill({16, 66, 368, 108}, palette::panel);
            screen.fill({16, 66, 3, 108}, palette::teal);
            screen.text(32, 86, key_.empty() ? "Connect to OpenCode" : "Start a conversation", palette::text, 2);
            screen.text(32, 119, "Go can read files in your SD workspace.", palette::muted);
            screen.text(32, 132, "You approve changes before they apply.", palette::muted);
            screen.text(32, 151, key_.empty() ? "Press Y or tap Enter API key." :
                        "Press A or tap Enter prompt.", palette::teal);
            return;
        }

        const auto rows = review ? review_.size() : transcript_.size();
        const auto position = review ? reviewScroll_ : chatScroll_;
        const auto end = std::min(position + topRows, rows);
        for (std::size_t index = position; index < end; ++index) {
            const int y = contentTop + static_cast<int>(index - position) * rowHeight;
            const auto& entry = review ? review_[index] : transcript_[index];
            if (entry.heading) {
                screen.fill({16, y, 352, rowHeight}, palette::panel);
                screen.fill({16, y, 2, rowHeight}, entry.color);
            }
            screen.text(24, y + 1, entry.text, entry.color);
        }
        drawScrollbar(screen, position, rows);
        if (rows > topRows) {
            if (position < lastPage(rows)) screen.text(304, 225, "MORE BELOW", palette::teal);
            else if (!review) screen.text(336, 225, "LATEST", palette::teal);
        }
        screen.text(16, 225, "Lines " + std::to_string(position + 1) + "-" +
                    std::to_string(end) + " of " + std::to_string(rows), palette::muted);
    }

    void drawBottom(const Screen& screen) const
    {
        screen.fill({0, 0, 320, 240}, palette::canvas);
        screen.fill({0, 0, 320, 44}, palette::panel);
        screen.fill({0, 43, 320, 1}, palette::border);
        std::string_view title = "Chat";
        std::string_view caption = "API KEY LOADED";
        Color accent = palette::teal;
        if (busy_) {
            title = cancelling_ ? "Cancelling" : "Working";
            caption = pending_ == RequestKind::Models ? "MODEL LIST" : "OPENCODE GO REQUEST";
            if (!cancelling_) {
                screen.text(16, 61, pending_ == RequestKind::Models ? "Loading available models" :
                            "Waiting for OpenCode Go", palette::text);
            } else {
                screen.text(16, 61, "Stopping the current request", palette::text);
            }
            for (unsigned dot = 0; dot < 3; ++dot) {
                screen.fill({16 + static_cast<int>(dot) * 13, 83, 8, 4},
                            dot == activityFrame_ / 12 % 3 ? palette::teal : palette::raised);
            }
        } else if (view_ == View::Review) {
            title = "Review change";
            caption = "APPROVAL REQUIRED";
            accent = palette::amber;
            screen.text(16, 62, "Read the proposal on the top screen.", palette::text);
        } else if (view_ == View::Models) {
            title = "Choose model";
            caption = models_[selection_] == model_ ? "CURRENT MODEL" : "SWITCHING STARTS A NEW CHAT";
            int y = 50;
            for (const auto& line : wrapText(modelLabel(models_[selection_]), 36, true)) {
                screen.text(16, y, line, palette::text);
                y += rowHeight;
            }
        } else if (view_ == View::Reset) {
            title = "Start a new chat?";
            caption = "CONFIRM RESET";
            accent = palette::amber;
            screen.text(16, 62, "This clears the current chat.", palette::text);
        } else if (key_.empty()) {
            title = "Connect";
            caption = "API KEY REQUIRED";
            accent = palette::amber;
            screen.text(16, 101, "A Console key enables chat", palette::muted);
            screen.text(16, 114, "and model selection.", palette::muted);
        }
        screen.text(16, 8, title, palette::text, 2);
        screen.text(16, 29, caption, accent);
        for (const auto& control : controls()) {
            if (control.key) drawControl(screen, control);
        }
        screen.fill({0, 207, 320, 33}, palette::panel);
        screen.fill({0, 207, 320, 1}, palette::border);
        screen.text(16, 214, workspaceReady_ ? "SD WORKSPACE" : "SD WORKSPACE UNAVAILABLE",
                    workspaceReady_ ? palette::subdued : palette::amber);
        if ((view_ == View::Chat && transcript_.size() > topRows) ||
            (view_ == View::Review && review_.size() > topRows)) {
            screen.text(216, 214, "D-PAD SCROLL", palette::subdued);
        }
        screen.text(16, 227, "/3ds/opencode3ds/workspace", palette::muted);
    }

    void draw()
    {
        drawTop(Screen(GFX_TOP));
        drawBottom(Screen(GFX_BOTTOM));
    }

    GoNetwork network_;
    Workspace workspace_{workspaceDirectory};
    std::unique_ptr<Conversation> conversation_;
    std::deque<Line> transcript_;
    std::vector<Line> review_;
    std::vector<std::string> models_;
    std::vector<ToolCall> calls_;
    std::string key_;
    std::string model_ = defaultModel;
    std::size_t chatScroll_ = 0;
    std::size_t reviewScroll_ = 0;
    std::size_t selection_ = 0;
    std::size_t nextCall_ = 0;
    unsigned modelSteps_ = 0;
    unsigned activityFrame_ = 0;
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
    const auto mode = oc3ds::selectMode();
    if (mode != oc3ds::Mode::Exit) {
        const bool romfsMounted = R_SUCCEEDED(romfsInit());
        if (mode == oc3ds::Mode::RemoteClient) {
            oc3ds::runRemoteClient();
        } else {
            oc3ds::App app;
            app.run();
        }
        if (romfsMounted) romfsExit();
    }
    gfxExit();
    return 0;
}
