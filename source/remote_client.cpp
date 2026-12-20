#include "remote_client.hpp"

#include "qr_scan.hpp"
#include "remote_api.hpp"
#include "screen.hpp"

#include <3ds.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace oc3ds {
namespace {

using Json = nlohmann::json;

constexpr Color canvas = 0x0B151C;
constexpr Color panel = 0x14252E;
constexpr Color selected = 0x2A4650;
constexpr Color text = 0xEDF5F4;
constexpr Color muted = 0xA6BDBF;
constexpr Color teal = 0x7DE8D1;
constexpr Color amber = 0xFFD293;
constexpr std::size_t columns = 46;
constexpr std::size_t listRows = 8;
constexpr std::size_t textRows = 15;
constexpr std::size_t listLimit = 256;
constexpr std::size_t requestsLimit = 32;
constexpr std::size_t maxTranscriptLines = 256;
constexpr std::size_t maxTranscriptBlockBytes = 4096;
constexpr std::size_t maxReviewBytes = 8192;
constexpr u64 refreshDelay = 1500;
constexpr u64 reconnectDelay = 6000;
constexpr u64 previewDelay = 100;

const Json& member(const Json& value, const char* key)
{
    static const Json missing;
    if (!value.is_object()) return missing;
    const auto found = value.find(key);
    return found == value.end() ? missing : *found;
}

std::string readString(const Json& value, const char* key, std::string fallback = {})
{
    const auto& field = member(value, key);
    return field.is_string() ? field.get<std::string>() : std::move(fallback);
}

bool readBool(const Json& value, const char* key)
{
    const auto& field = member(value, key);
    return field.is_boolean() && field.get<bool>();
}

const Json& items(const Json& value)
{
    return value.is_array() ? value : member(value, "data");
}

std::string firstLine(std::string value)
{
    const auto newline = value.find_first_of("\r\n");
    if (newline != std::string::npos) value.resize(newline);
    return value;
}

std::string leaf(std::string_view path)
{
    const auto end = path.find_last_not_of("/\\");
    if (end == std::string_view::npos) return std::string(path);
    const auto separator = path.find_last_of("/\\", end);
    return std::string(path.substr(separator == std::string_view::npos ? 0 : separator + 1,
                                   separator == std::string_view::npos ? end + 1 : end - separator));
}

std::size_t rootLength(std::string_view path)
{
    if (path.size() >= 3 && path[1] == ':' && (path[2] == '/' || path[2] == '\\')) return 3;
    if (path.rfind("\\\\", 0) == 0 || path.rfind("//", 0) == 0) {
        const auto serverEnd = path.find_first_of("/\\", 2);
        if (serverEnd != std::string_view::npos) {
            const auto shareEnd = path.find_first_of("/\\", serverEnd + 1);
            return shareEnd == std::string_view::npos ? path.size() : shareEnd + 1;
        }
    }
    return !path.empty() && path.front() == '/' ? 1 : 0;
}

std::string parent(std::string_view path)
{
    const auto root = rootLength(path);
    const auto end = path.find_last_not_of("/\\");
    if (root == 0 || end == std::string_view::npos || end < root) return {};
    const auto separator = path.find_last_of("/\\", end);
    if (separator == std::string_view::npos) return {};
    return std::string(path.substr(0, std::max(separator, root)));
}

std::string child(const std::string& directory, std::string path)
{
    if (directory.empty() || path.empty()) return {};
    const bool windows = directory.front() == '\\' || (directory.size() >= 2 && directory[1] == ':');
    if ((!windows && path.front() == '/') || (windows && rootLength(path) > 0)) return path;
    const char divider = windows && directory.find('\\') != std::string::npos ? '\\' : '/';
    if (divider == '\\') std::replace(path.begin(), path.end(), '/', divider);
    if (directory.back() == '/' || (windows && directory.back() == '\\')) return directory + path;
    return directory + divider + path;
}

std::size_t bottom(std::size_t size, std::size_t visible)
{
    return size > visible ? size - visible : 0;
}

struct Cursors {
    std::string previous;
    std::string next;

    void update(const Json& page)
    {
        const auto& cursor = member(page, "cursor");
        previous = readString(cursor, "previous");
        next = readString(cursor, "next");
    }
};

struct Entry {
    std::string label;
    std::string detail;
    std::string value;
    std::string kind;
};

struct Line {
    std::string text;
    Color color = ::oc3ds::text;
};

struct Button {
    u32 key = 0;
    const char* label = "";
    const char* shortcut = "";
};

enum class View { Hosts, Forget, Scan, Projects, Folders, Sessions, Transcript, Requests, Permission, Form };

class RemoteClient {
public:
    void run()
    {
        aptHookCookie hook{};
        aptHook(&hook, &RemoteClient::onAppEvent, this);
        hidSetRepeatParameters(20, 5);
        if (!api_.error().empty()) note(api_.error());
        while (aptMainLoop()) {
            hidScanInput();
            auto keys = hidKeysDown() | (hidKeysDownRepeat() & (KEY_UP | KEY_DOWN));
            const bool touch = (keys & KEY_TOUCH) != 0;
            keys &= ~KEY_TOUCH;
            receive();
            if (touch) keys |= touchKey();
            if (keys & KEY_START) break;
            input(keys);
            if (view_ == View::Scan) scan();
            poll();
            if (dirty_) {
                draw();
                gfxFlushBuffers();
                gfxSwapBuffers();
                dirty_ = false;
            }
            gspWaitForVBlank();
        }
        scanner_.stop();
        api_.cancel();
        aptUnhook(&hook);
    }

private:
    static void onAppEvent(APT_HookType event, void* context)
    {
        auto& self = *static_cast<RemoteClient*>(context);
        if (event == APTHOOK_ONSUSPEND || event == APTHOOK_ONSLEEP || event == APTHOOK_ONEXIT) {
            self.scanner_.stop();
        } else if (event == APTHOOK_ONRESTORE || event == APTHOOK_ONWAKEUP) {
            self.dirty_ = true;
            self.nextPoll_ = 0;
            if (self.view_ == View::Scan && !self.scanner_.active()) {
                self.startScan();
            }
        }
    }

    void note(std::string message, Color color = amber)
    {
        status_ = std::move(message);
        statusColor_ = color;
        dirty_ = true;
    }

    void begin(bool started, bool background = false)
    {
        if (!started) {
            note(api_.error().empty() ? "Could not start the request." : api_.error());
            return;
        }
        if (!background) {
            fetching_ = true;
            dirty_ = true;
        }
    }

    void change(View view)
    {
        view_ = view;
        if (view == View::Hosts) authExpired_ = false;
        selection_ = 0;
        scroll_ = 0;
        dirty_ = true;
        status_.clear();
        cycle_ = 0;
        nextPoll_ = osGetTime() + refreshDelay;
    }

    void startScan()
    {
        change(View::Scan);
        nextPreview_ = 0;
        if (!scanner_.start()) {
            change(View::Hosts);
            note(scanner_.error());
        }
    }

    void scan()
    {
        auto payload = scanner_.poll();
        if (payload) {
            change(View::Hosts);
            begin(api_.pair(*payload));
        } else if (!scanner_.active()) {
            change(View::Hosts);
            note(scanner_.error().empty() ? "The camera stopped." : scanner_.error());
        } else if (osGetTime() >= nextPreview_) {
            nextPreview_ = osGetTime() + previewDelay;
            dirty_ = true;
        }
    }

    void openProjects()
    {
        uncertainAction_.reset();
        projects_.clear();
        change(View::Projects);
        begin(api_.projects());
    }

    void browse(std::string path)
    {
        if (view_ != View::Folders) {
            folder_.clear();
            folders_.clear();
            change(View::Folders);
        }
        begin(api_.folders(path));
    }

    void openSessions(std::string directory, View back)
    {
        projectDirectory_ = std::move(directory);
        sessionsBack_ = back;
        sessions_.clear();
        sessionPage_ = {};
        sessionCursor_.clear();
        active_ = {};
        activeFresh_ = false;
        clearRequests();
        change(View::Sessions);
        begin(api_.sessions(projectDirectory_));
    }

    void openTranscript(Entry entry)
    {
        sessionId_ = std::move(entry.value);
        sessionName_ = std::move(entry.label);
        transcript_.clear();
        messagePage_ = {};
        messageCursor_.clear();
        clearRequests();
        change(View::Transcript);
        begin(api_.messages(sessionId_));
    }

    void clearRequests()
    {
        forms_ = {};
        permissions_ = {};
    }

    void queryPage(const std::string& cursor)
    {
        if (view_ == View::Sessions && api_.sessions(projectDirectory_, cursor)) {
            sessionCursor_ = cursor;
            begin(true);
        } else if (view_ == View::Transcript && api_.messages(sessionId_, cursor)) {
            messageCursor_ = cursor;
            followTail_ = cursor.empty();
            begin(true);
        } else {
            begin(false);
        }
    }

    void handleFailure(const RemoteResponse& response)
    {
        const bool mutation = response.action == RemoteAction::Prompt ||
            response.action == RemoteAction::CreateSession ||
            response.action == RemoteAction::ReplyPermission || response.action == RemoteAction::ReplyForm;
        if (response.error == "Request cancelled." && !mutation) {
            note(response.error);
        } else if (response.status == 401 && response.action != RemoteAction::Pair) {
            authExpired_ = true;
            note("Pairing was rejected. Return to Hosts and scan a fresh QR.");
        } else if (response.status == 0 || response.status >= 500 || (mutation && response.status < 400)) {
            offline_ = true;
            activeFresh_ = false;
            if (mutation) {
                uncertainAction_ = response.action;
                if (view_ == View::Permission || view_ == View::Form) {
                    change(View::Transcript);
                    clearRequests();
                }
            }
            nextPoll_ = osGetTime() + reconnectDelay;
            note(mutation ? "Result unknown. Refresh and check the host before retrying."
                          : response.error.empty() ? "Host unavailable. Last status may be stale." : response.error);
        } else if ((response.status == 404 || response.status == 409) &&
                   (response.action == RemoteAction::ReplyPermission || response.action == RemoteAction::ReplyForm)) {
            change(View::Transcript);
            clearRequests();
            note("The host already handled this request. Refreshing.");
            nextPoll_ = 0;
        } else {
            note(response.error.empty() ? "The host rejected the request." : response.error);
        }
    }

    void receive()
    {
        RemoteResponse response;
        if (!api_.take(response)) return;
        fetching_ = false;
        dirty_ = true;
        if (!response.ok()) {
            handleFailure(response);
            return;
        }
        if (offline_) {
            offline_ = false;
            if (!uncertainAction_) note("Connected to the host.", muted);
        }
        const auto& value = response.data;
        switch (response.action) {
        case RemoteAction::Pair:
        case RemoteAction::Connect:
            authExpired_ = false;
            hostName_ = readString(value, "hostname", "OpenCode host");
            openProjects();
            if (!response.warning.empty()) note(response.warning);
            break;
        case RemoteAction::Projects:
            updateProjects(value);
            break;
        case RemoteAction::Folders:
            updateFolders(value);
            break;
        case RemoteAction::Sessions:
            updateSessions(value);
            if (items(value).is_array() && uncertainAction_ == RemoteAction::CreateSession) uncertainAction_.reset();
            break;
        case RemoteAction::Messages:
            updateMessages(value);
            if (items(value).is_array() && uncertainAction_ == RemoteAction::Prompt) uncertainAction_.reset();
            break;
        case RemoteAction::CreateSession: {
            Entry entry = sessionEntry(member(value, "data"));
            if (entry.value.empty()) note("The host did not return the new session ID.");
            else openTranscript(std::move(entry));
            break;
        }
        case RemoteAction::Prompt:
            note("Prompt sent to the host.", teal);
            nextPoll_ = 0;
            break;
        case RemoteAction::Active:
            active_ = member(value, "data");
            activeFresh_ = active_.is_object();
            break;
        case RemoteAction::Forms:
            forms_ = requestsFrom(value);
            if (uncertainAction_ == RemoteAction::ReplyForm) uncertainAction_.reset();
            break;
        case RemoteAction::Permissions:
            permissions_ = requestsFrom(value);
            if (uncertainAction_ == RemoteAction::ReplyPermission) uncertainAction_.reset();
            break;
        case RemoteAction::ReplyForm:
        case RemoteAction::ReplyPermission:
            change(View::Transcript);
            clearRequests();
            note("Reply sent to the host.", teal);
            nextPoll_ = 0;
            break;
        }
    }

    void updateProjects(const Json& value)
    {
        std::vector<Entry> list;
        const auto& data = items(value);
        if (!data.is_array()) {
            note("The host returned an invalid project list.");
            return;
        }
        for (const auto& item : data) {
            const auto path = readString(item, "canonical");
            if (path.empty()) continue;
            list.push_back({readString(item, "name", leaf(path)), path, path, {}});
            if (list.size() == listLimit) break;
        }
        projects_ = std::move(list);
        clampSelection(projects_.size());
        if (projects_.empty()) note("Browse folders to open a project.", muted);
        else if (projects_.size() == listLimit) note("Project display limit. Browse folders for more.", muted);
    }

    void updateFolders(const Json& value)
    {
        const auto directory = readString(member(value, "location"), "directory");
        const auto& data = items(value);
        if (directory.empty() || !data.is_array()) {
            note("The host returned an invalid folder listing.");
            return;
        }
        std::vector<Entry> list;
        for (const auto& item : data) {
            if (readString(item, "type") != "directory") continue;
            const auto relative = readString(item, "path");
            const auto path = child(directory, relative);
            if (path.empty()) continue;
            list.push_back({leaf(relative), relative, path, {}});
            if (list.size() == listLimit) break;
        }
        std::sort(list.begin(), list.end(), [](const Entry& left, const Entry& right) {
            return left.label < right.label;
        });
        folder_ = directory;
        folders_ = std::move(list);
        selection_ = 0;
        if (folders_.size() == listLimit) note("Folder display limit. Enter a path to find more.", muted);
    }

    static Entry sessionEntry(const Json& session)
    {
        const auto directory = readString(member(session, "location"), "directory");
        return {readString(session, "title", "Untitled session"), directory, readString(session, "id"), {}};
    }

    void updateSessions(const Json& value)
    {
        const auto& data = items(value);
        if (!data.is_array()) {
            note("The host returned an invalid session list.");
            return;
        }
        const std::string selectedId = selection_ < sessions_.size() ? sessions_[selection_].value : "";
        sessions_.clear();
        for (const auto& item : data) {
            auto entry = sessionEntry(item);
            if (!entry.value.empty()) sessions_.push_back(std::move(entry));
        }
        sessionPage_.update(value);
        const auto match = std::find_if(sessions_.begin(), sessions_.end(), [&](const auto& entry) {
            return entry.value == selectedId;
        });
        selection_ = match == sessions_.end() ? 0 : static_cast<std::size_t>(match - sessions_.begin());
        if (sessions_.empty()) note(projectDirectory_.empty() ? "No sessions on this host."
                                                           : "Start a new session in this folder.", muted);
    }

    static Json requestsFrom(const Json& response)
    {
        Json requests = Json::array();
        const auto& data = items(response);
        if (data.is_array()) {
            for (const auto& item : data) {
                if (readString(item, "id").empty()) continue;
                requests.push_back(item);
                if (requests.size() == requestsLimit) break;
            }
        }
        return requests;
    }

    static void addBlock(std::vector<Line>& lines, std::string_view value, Color tone = text)
    {
        const auto cropped = value.substr(0, maxTranscriptBlockBytes);
        for (auto& line : wrapText(cropped, columns)) {
            if (lines.size() >= maxTranscriptLines) break;
            lines.push_back({std::move(line), tone});
        }
        if (cropped.size() < value.size() && lines.size() < maxTranscriptLines) {
            lines.push_back({"[Long text shortened on 3DS]", muted});
        }
    }

    static void formatMessage(std::vector<Line>& lines, const Json& message)
    {
        const auto type = readString(message, "type");
        if (type == "user") {
            addBlock(lines, "You", teal);
            addBlock(lines, readString(message, "text"));
        } else if (type == "assistant") {
            const auto& content = member(message, "content");
            if (!content.is_array()) return;
            const auto initialSize = lines.size();
            addBlock(lines, "OpenCode", teal);
            for (const auto& part : content) {
                if (lines.size() >= maxTranscriptLines) break;
                const auto partType = readString(part, "type");
                if (partType == "text") addBlock(lines, readString(part, "text"));
                else if (partType == "tool") {
                    const auto name = readString(part, "name", "Tool");
                    const auto state = readString(member(part, "state"), "status");
                    addBlock(lines, "[" + name + (state.empty() ? "" : " " + state) + "]", muted);
                }
            }
            if (lines.size() == initialSize + 1) lines.pop_back();
        } else if (type == "idle" && readString(message, "outcome") == "failed") {
            addBlock(lines, "Run failed", amber);
            const auto error = readString(member(message, "error"), "message");
            if (!error.empty()) addBlock(lines, error, amber);
        } else if (type == "shell") {
            addBlock(lines, "Shell", muted);
            addBlock(lines, readString(message, "command"), muted);
        }
    }

    void updateMessages(const Json& value)
    {
        const auto& data = items(value);
        if (!data.is_array()) {
            note("The host returned an invalid transcript page.");
            return;
        }
        // Format newest messages first so a very long page cannot hide current output.
        std::vector<std::vector<Line>> blocks;
        std::size_t count = 0;
        for (const auto& item : data) {
            std::vector<Line> block;
            formatMessage(block, item);
            if (block.empty()) continue;
            count += block.size() + 1;
            blocks.push_back(std::move(block));
            if (count >= maxTranscriptLines) break;
        }
        std::vector<Line> lines;
        for (auto block = blocks.rbegin(); block != blocks.rend(); ++block) {
            if (!lines.empty()) lines.push_back({});
            for (auto& line : *block) lines.push_back(std::move(line));
        }
        if (lines.size() > maxTranscriptLines) {
            lines.erase(lines.begin(), lines.begin() + (lines.size() - maxTranscriptLines + 1));
            lines.insert(lines.begin(), {"[Older lines in this page shortened]", muted});
        }
        const bool atTail = followTail_ || (messageCursor_.empty() && scroll_ == bottom(transcript_.size(), textRows));
        transcript_ = std::move(lines);
        messagePage_.update(value);
        scroll_ = atTail ? bottom(transcript_.size(), textRows) : std::min(scroll_, bottom(transcript_.size(), textRows));
        followTail_ = false;
    }

    void poll()
    {
        if (api_.busy() || authExpired_ || osGetTime() < nextPoll_) return;
        if (view_ == View::Sessions) {
            nextPoll_ = osGetTime() + refreshDelay;
            switch (cycle_++ % 4) {
            case 0: begin(api_.active(), true); break;
            case 1: begin(api_.forms("", projectDirectory_), true); break;
            case 2: begin(api_.permissions(projectDirectory_), true); break;
            case 3: if (sessionCursor_.empty()) begin(api_.sessions(projectDirectory_), true); break;
            }
        } else if (view_ == View::Transcript) {
            nextPoll_ = osGetTime() + refreshDelay;
            switch (cycle_++ % 4) {
            case 0: begin(api_.forms(sessionId_), true); break;
            case 1: begin(api_.sessionPermissions(sessionId_), true); break;
            case 2: begin(api_.active(), true); break;
            case 3: if (messageCursor_.empty()) begin(api_.messages(sessionId_), true); break;
            }
        }
    }

    void clampSelection(std::size_t count)
    {
        selection_ = count == 0 ? 0 : std::min(selection_, count - 1);
    }

    void moveSelection(u32 keys, std::size_t count)
    {
        if (keys & KEY_UP && selection_ > 0) --selection_;
        if (keys & KEY_DOWN && selection_ + 1 < count) ++selection_;
        clampSelection(count);
    }

    void scrollText(u32 keys, std::size_t count)
    {
        if (keys & KEY_UP && scroll_ > 0) --scroll_;
        if (keys & KEY_DOWN) scroll_ = std::min(scroll_ + 1, bottom(count, textRows));
    }

    bool hasRequest(const std::string& session) const
    {
        for (const auto& request : forms_) {
            if (readString(request, "sessionID") == session) return true;
        }
        for (const auto& request : permissions_) {
            if (readString(request, "sessionID") == session) return true;
        }
        return false;
    }

    const char* sessionState(const std::string& id) const
    {
        if (offline_ || authExpired_) return "Stale";
        if (hasRequest(id)) return "Needs input";
        if (!activeFresh_) return "Checking";
        return active_.contains(id) ? "Running" : "Idle";
    }

    std::vector<const Json*> sessionRequests() const
    {
        std::vector<const Json*> requests;
        for (const auto& permission : permissions_) {
            if (readString(permission, "sessionID") == sessionId_) requests.push_back(&permission);
        }
        for (const auto& form : forms_) {
            if (readString(form, "sessionID") == sessionId_) requests.push_back(&form);
        }
        return requests;
    }

    static std::string visibleResource(std::string_view value)
    {
        constexpr char hex[] = "0123456789ABCDEF";
        std::string escaped;
        for (unsigned char character : value) {
            if (character >= ' ' && character < 127) escaped.push_back(static_cast<char>(character));
            else {
                escaped += "\\x";
                escaped += hex[character >> 4];
                escaped += hex[character & 15];
            }
            if (escaped.size() > maxReviewBytes) break;
        }
        return escaped;
    }

    void addReview(std::string_view value, Color color)
    {
        if (!reviewComplete_) return;
        const auto visible = visibleResource(value);
        if (reviewBytes_ + visible.size() > maxReviewBytes) {
            reviewComplete_ = false;
            review_.push_back({"Request exceeds the review space.", amber});
            return;
        }
        reviewBytes_ += visible.size();
        for (auto& line : wrapText(visible, columns)) {
            review_.push_back({std::move(line), color});
        }
    }

    void reviewPermission(const Json& request)
    {
        change(View::Permission);
        requestId_ = readString(request, "id");
        review_.clear();
        reviewBytes_ = 0;
        reviewComplete_ = true;
        const auto action = readString(request, "action");
        addReview("Action: " + action, teal);
        const auto message = readString(request, "message");
        if (!message.empty()) addReview(message, text);
        const auto& resources = member(request, "resources");
        if (resources.is_array() && !resources.empty()) {
            addReview("Resources", teal);
            for (const auto& resource : resources) {
                if (!resource.is_string()) {
                    reviewComplete_ = false;
                    break;
                }
                addReview(resource.get_ref<const std::string&>(), text);
                if (!reviewComplete_) break;
            }
        }
        for (const char* key : {"command", "description", "diff"}) {
            const auto& field = member(member(request, "metadata"), key);
            if (field.is_string() && !field.get_ref<const std::string&>().empty()) {
                addReview(key, teal);
                addReview(field.get_ref<const std::string&>(), text);
            }
        }
        if (action.empty() || !resources.is_array()) reviewComplete_ = false;
        if (!reviewComplete_) note("Review the full request on the host to approve.");
    }

    void openForm(const Json& request)
    {
        const auto& fields = member(request, "fields");
        if (!fields.is_array() || fields.empty() || fields.size() > requestsLimit) {
            note("Open this form on the host.");
            return;
        }
        for (const auto& field : fields) {
            const auto type = readString(field, "type");
            const auto& options = member(field, "options");
            const auto& when = member(field, "when");
            if (readString(field, "key").empty() || (type != "string" && type != "multiselect" && type != "boolean") ||
                (options.is_array() && options.size() > listLimit) ||
                (when.is_array() && !when.empty()) || readBool(field, "hidden")) {
                note("This form has fields that need the host interface.");
                return;
            }
        }
        change(View::Form);
        requestId_ = readString(request, "id");
        formTitle_ = readString(request, "title", "Questions");
        fields_ = fields;
        answers_ = Json::object();
        fieldIndex_ = 0;
        formDetails_ = false;
    }

    const Json& field() const { return fields_[fieldIndex_]; }

    std::vector<Entry> formOptions() const
    {
        const auto& question = field();
        const auto& options = member(question, "options");
        const auto type = readString(question, "type");
        const auto& answer = member(answers_, readString(question, "key").c_str());
        std::vector<Entry> entries;
        if (options.is_array()) {
            for (const auto& option : options) {
                if (!member(option, "value").is_string()) continue;
                const auto value = readString(option, "value");
                const bool checked = answer == value ||
                    (answer.is_array() && std::find(answer.begin(), answer.end(), value) != answer.end());
                const auto label = std::string(checked ? "[x] " : "[ ] ") + readString(option, "label", value);
                entries.push_back({label, readString(option, "description"), value, "option"});
            }
        }
        if (type == "boolean") {
            entries.push_back({answer == true ? "[x] Yes" : "[ ] Yes", {}, "true", "bool"});
            entries.push_back({answer == false ? "[x] No" : "[ ] No", {}, "false", "bool"});
        }
        if (answer.is_array()) {
            for (const auto& item : answer) {
                if (!item.is_string()) continue;
                const auto& value = item.get_ref<const std::string&>();
                const bool known = std::any_of(entries.begin(), entries.end(), [&](const Entry& entry) {
                    return entry.value == value;
                });
                if (!known) entries.push_back({"[x] " + firstLine(value), {}, value, "option"});
            }
        }
        if (readBool(question, "custom") || (type == "string" && !options.is_array())) {
            std::string label = "Type an answer";
            if (answer.is_string()) label += "  (" + firstLine(answer.get<std::string>()) + ")";
            entries.push_back({std::move(label), {}, {}, "custom"});
        }
        if (!readBool(question, "required")) entries.push_back({"Clear answer", {}, {}, "clear"});
        return entries;
    }

    void chooseAnswer(const Entry& entry)
    {
        const std::string key = readString(field(), "key");
        if (entry.kind == "clear") {
            answers_.erase(key);
        } else if (entry.kind == "bool") {
            answers_[key] = entry.value == "true";
        } else {
            const bool custom = entry.kind == "custom";
            const auto value = custom ? keyboard("Your answer", "Use", 320, false, false) : entry.value;
            if (custom && value.empty()) return;
            if (readString(field(), "type") == "multiselect") {
                auto& answer = answers_[key];
                if (!answer.is_array()) answer = Json::array();
                const auto selectedValue = std::find(answer.begin(), answer.end(), value);
                if (selectedValue != answer.end()) answer.erase(selectedValue);
                else answer.push_back(value);
                if (answer.empty()) answers_.erase(key);
            } else answers_[key] = value;
        }
    }

    void sendAnswers()
    {
        for (std::size_t i = 0; i < fields_.size(); ++i) {
            const auto key = readString(fields_[i], "key");
            if (readBool(fields_[i], "required") && !answers_.contains(key)) {
                fieldIndex_ = i;
                selection_ = 0;
                note("Answer this required field before sending.");
                return;
            }
        }
        begin(api_.replyForm(sessionId_, requestId_, answers_));
    }

    void input(u32 keys)
    {
        if (!keys) return;
        dirty_ = true;
        if (view_ == View::Transcript) scrollText(keys, transcript_.size());
        if (view_ == View::Permission) scrollText(keys, review_.size());
        if (view_ == View::Form && formDetails_) scrollText(keys, review_.size());
        if (api_.busy()) {
            if (keys & KEY_B && fetching_) {
                api_.cancel();
                note("Canceling request...");
            }
            return;
        }
        if (authExpired_ && view_ != View::Hosts) {
            if (keys & KEY_B) change(View::Hosts);
            return;
        }
        switch (view_) {
        case View::Hosts: {
            const auto& hosts = api_.hosts();
            moveSelection(keys, hosts.size());
            if (keys & KEY_X || (hosts.empty() && (keys & KEY_A))) startScan();
            else if (selection_ < hosts.size()) {
                if (keys & KEY_A) begin(api_.connect(selection_));
                else if (keys & KEY_Y) {
                    forgetIndex_ = selection_;
                    change(View::Forget);
                }
            }
            break;
        }
        case View::Forget:
            if (keys & KEY_A) {
                const bool removed = api_.forget(forgetIndex_);
                change(View::Hosts);
                if (removed) note("Host removed from this 3DS.", muted);
                else note(api_.error().empty() ? "Could not save the host list." : api_.error());
            } else if (keys & KEY_B) change(View::Hosts);
            break;
        case View::Scan:
            if (keys & KEY_B) {
                scanner_.stop();
                change(View::Hosts);
            }
            break;
        case View::Projects:
            moveSelection(keys, projects_.size());
            if (keys & KEY_B) change(View::Hosts);
            else if (keys & KEY_X) browse({});
            else if (keys & KEY_R) begin(api_.projects());
            else if (keys & KEY_Y) openSessions({}, View::Projects);
            else if (keys & KEY_A && selection_ < projects_.size())
                openSessions(projects_[selection_].value, View::Projects);
            break;
        case View::Folders:
            moveSelection(keys, folders_.size());
            if (keys & KEY_B) change(View::Projects);
            else if (keys & KEY_X && !folder_.empty()) openSessions(folder_, View::Folders);
            else if (keys & KEY_Y) {
                const auto path = keyboard("Absolute folder path on host", "Browse", 384, false, false);
                if (!path.empty()) {
                    if (rootLength(path) > 0) browse(path);
                    else note("Enter an absolute path on the host.");
                }
            } else if (keys & KEY_L && !parent(folder_).empty()) browse(parent(folder_));
            else if (keys & KEY_A && selection_ < folders_.size()) browse(folders_[selection_].value);
            break;
        case View::Sessions:
            moveSelection(keys, sessions_.size());
            if (keys & KEY_B) change(sessionsBack_);
            else if (keys & KEY_X && !offline_ && !projectDirectory_.empty() &&
                     uncertainAction_ != RemoteAction::CreateSession) begin(api_.createSession(projectDirectory_));
            else if (keys & KEY_Y) queryPage({});
            else if (keys & KEY_L && !sessionPage_.next.empty()) queryPage(sessionPage_.next);
            else if (keys & KEY_R && !sessionPage_.previous.empty()) queryPage(sessionPage_.previous);
            else if (keys & KEY_A && selection_ < sessions_.size()) openTranscript(sessions_[selection_]);
            break;
        case View::Transcript:
            if (keys & KEY_B) {
                change(View::Sessions);
                queryPage({});
            } else if (keys & KEY_Y) {
                if (hasRequest(sessionId_) && !offline_) change(View::Requests);
                else note("No question or permission request is pending.", muted);
            } else if (keys & KEY_X) {
                queryPage({});
                nextPoll_ = 0;
            } else if (keys & KEY_L && !messagePage_.next.empty()) queryPage(messagePage_.next);
            else if (keys & KEY_R && !messagePage_.previous.empty()) queryPage(messagePage_.previous);
            else if (keys & KEY_A && !offline_ && uncertainAction_ != RemoteAction::Prompt) {
                const auto prompt = keyboard("Prompt for OpenCode", "Send", 480);
                if (!prompt.empty()) begin(api_.prompt(sessionId_, prompt));
            }
            break;
        case View::Requests: {
            const auto requests = sessionRequests();
            moveSelection(keys, requests.size());
            if (keys & KEY_B) {
                change(View::Transcript);
                scroll_ = bottom(transcript_.size(), textRows);
            } else if (keys & KEY_A && selection_ < requests.size()) {
                const auto& request = *requests[selection_];
                if (member(request, "fields").is_array()) openForm(request);
                else reviewPermission(request);
            }
            break;
        }
        case View::Permission:
            if (keys & KEY_B) change(View::Requests);
            else if (keys & KEY_A && reviewComplete_) begin(api_.replyPermission(sessionId_, requestId_, "once"));
            else if (keys & KEY_X) begin(api_.replyPermission(sessionId_, requestId_, "reject"));
            break;
        case View::Form:
            answerInput(keys);
            break;
        }
    }

    void answerInput(u32 keys)
    {
        if (formDetails_) {
            if (keys & (KEY_B | KEY_Y)) formDetails_ = false;
            return;
        }
        const auto options = formOptions();
        moveSelection(keys, options.size());
        if (keys & KEY_B) {
            change(View::Requests);
            fields_ = {};
            answers_ = {};
        } else if (keys & KEY_A && selection_ < options.size()) {
            chooseAnswer(options[selection_]);
        } else if (keys & KEY_L && fieldIndex_ > 0) {
            --fieldIndex_;
            selection_ = 0;
        } else if (keys & KEY_R && fieldIndex_ + 1 < fields_.size()) {
            ++fieldIndex_;
            selection_ = 0;
        } else if (keys & KEY_X) {
            sendAnswers();
        } else if (keys & KEY_Y) {
            review_.clear();
            addBlock(review_, readString(field(), "title"), teal);
            addBlock(review_, readString(field(), "description"));
            if (selection_ < options.size()) {
                addBlock(review_, options[selection_].label, teal);
                addBlock(review_, options[selection_].detail);
            }
            scroll_ = 0;
            formDetails_ = true;
        }
    }

    std::array<Button, 6> controls() const
    {
        constexpr Button back{KEY_B, "Back", "B"};
        constexpr Button older{KEY_L, "Older", "L"};
        constexpr Button newer{KEY_R, "Newer", "R"};
        constexpr Button refresh{KEY_Y, "Refresh", "Y"};
        if (api_.busy() && fetching_) return {Button{KEY_B, "Cancel request", "B"}};
        if (authExpired_ && view_ != View::Hosts) return {Button{KEY_B, "Hosts", "B"}};
        switch (view_) {
        case View::Hosts:
            return {Button{KEY_X, "Scan QR", "X"}, api_.hosts().empty() ? Button{} : Button{KEY_A, "Connect", "A"},
                    api_.hosts().empty() ? Button{} : Button{KEY_Y, "Forget host", "Y"}};
        case View::Forget:
            return {Button{KEY_A, "Forget host", "A"}, back};
        case View::Scan:
            return {Button{KEY_B, "Cancel scan", "B"}};
        case View::Projects:
            return {projects_.empty() ? Button{} : Button{KEY_A, "Open project", "A"},
                    Button{KEY_X, "Browse folders", "X"}, Button{KEY_Y, "All sessions", "Y"},
                    Button{KEY_B, "Hosts", "B"}, Button{KEY_R, "Refresh", "R"}};
        case View::Folders:
            return {folders_.empty() ? Button{} : Button{KEY_A, "Browse selected", "A"},
                    folder_.empty() ? Button{} : Button{KEY_X, "Use this folder", "X"},
                    Button{KEY_Y, "Enter host path", "Y"},
                    parent(folder_).empty() ? Button{} : Button{KEY_L, "Parent folder", "L"}, back};
        case View::Sessions:
            return {sessions_.empty() ? Button{} : Button{KEY_A, "Open session", "A"},
                    offline_ || projectDirectory_.empty() || uncertainAction_ == RemoteAction::CreateSession
                        ? Button{} : Button{KEY_X, "New session", "X"}, refresh, back,
                    sessionPage_.next.empty() ? Button{} : older,
                    sessionPage_.previous.empty() ? Button{} : newer};
        case View::Transcript:
            return {offline_ || uncertainAction_ == RemoteAction::Prompt ? Button{} : Button{KEY_A, "Send prompt", "A"},
                    hasRequest(sessionId_) && !offline_ ? Button{KEY_Y, "Needs input", "Y"} : Button{},
                    Button{KEY_X, "Refresh latest", "X"}, back,
                    messagePage_.next.empty() ? Button{} : older,
                    messagePage_.previous.empty() ? Button{} : newer};
        case View::Requests:
            return {Button{KEY_A, "Review request", "A"}, back};
        case View::Permission:
            return {reviewComplete_ ? Button{KEY_A, "Allow once", "A"} : Button{},
                    Button{KEY_X, "Deny", "X"}, back};
        case View::Form:
            if (formDetails_) return {Button{KEY_B, "Back to answers", "B"}};
            return {Button{KEY_A, "Choose answer", "A"}, Button{KEY_X, "Send answers", "X"}, back,
                    Button{KEY_Y, "Read details", "Y"},
                    fieldIndex_ > 0 ? Button{KEY_L, "Previous field", "L"} : Button{},
                    fieldIndex_ + 1 < fields_.size() ? Button{KEY_R, "Next field", "R"} : Button{}};
        }
        return {};
    }

    static Rect buttonBounds(std::size_t index)
    {
        return {index % 2 == 0 ? 12 : 164, 57 + static_cast<int>(index / 2) * 42, 144, 35};
    }

    u32 touchKey() const
    {
        touchPosition touch{};
        hidTouchRead(&touch);
        const auto buttons = controls();
        for (std::size_t i = 0; i < buttons.size(); ++i) {
            if (buttons[i].key && buttonBounds(i).contains(touch.px, touch.py)) return buttons[i].key;
        }
        return 0;
    }

    static void list(const Screen& top, const std::vector<Entry>& entries, std::size_t highlight)
    {
        const std::size_t first = highlight / listRows * listRows;
        const std::size_t end = std::min(first + listRows, entries.size());
        for (std::size_t i = first; i < end; ++i) {
            const int topY = 44 + static_cast<int>(i - first) * 22;
            if (i == highlight) top.fill({8, topY - 1, 384, 21}, selected);
            const auto& entry = entries[i];
            top.line(16, topY, entry.label, i == highlight ? teal : text, columns);
            top.line(16, topY + 10, entry.detail, muted, columns);
        }
        if (entries.size() > listRows) {
            top.line(16, 225, std::to_string(highlight + 1) + " / " + std::to_string(entries.size()), muted, columns);
        }
    }

    void drawLines(const Screen& top, const std::vector<Line>& lines) const
    {
        const auto end = std::min(scroll_ + textRows, lines.size());
        for (std::size_t i = scroll_; i < end; ++i) {
            top.line(16, 49 + static_cast<int>(i - scroll_) * 11, lines[i].text, lines[i].color, columns);
        }
        if (lines.size() > textRows) {
            top.line(16, 224, "D-pad scroll   " + std::to_string(scroll_ + 1) + " / " +
                     std::to_string(lines.size()), muted, columns);
        }
    }

    void drawTop(const Screen& top) const
    {
        top.fill({0, 0, 400, 240}, canvas);
        top.fill({0, 0, 400, 36}, panel);
        std::string title;
        std::string subtitle;
        switch (view_) {
        case View::Hosts: title = "OpenCode hosts"; subtitle = "Remote Client"; break;
        case View::Forget: title = "Forget this host?"; break;
        case View::Scan: title = "Scan pairing QR"; break;
        case View::Projects: title = "Projects"; subtitle = hostName_; break;
        case View::Folders: title = "Host folders"; subtitle = folder_; break;
        case View::Sessions: title = "Sessions"; subtitle = projectDirectory_; break;
        case View::Transcript: title = "Session"; subtitle = sessionName_; break;
        case View::Requests: title = "Needs input"; subtitle = sessionName_; break;
        case View::Permission: title = "Tool permission"; subtitle = sessionName_; break;
        case View::Form:
            title = "Question";
            subtitle = std::to_string(fieldIndex_ + 1) + " / " + std::to_string(fields_.size()) + "  " + formTitle_;
            break;
        }
        top.text(12, 4, title, text, 2);
        top.line(12, 23, subtitle, muted, columns + 1);
        switch (view_) {
        case View::Hosts: {
            std::vector<Entry> hosts;
            for (const auto& entry : api_.hosts()) hosts.push_back({entry.name, entry.address, {}, {}});
            if (hosts.empty()) {
                top.text(16, 56, "No paired hosts yet.", muted);
                top.text(16, 76, "Run opencode pair --remote on the host.", text);
                top.text(16, 88, "Then choose Scan QR on this 3DS.", text);
            } else list(top, hosts, selection_);
            break;
        }
        case View::Forget:
            if (forgetIndex_ < api_.hosts().size()) {
                top.line(16, 56, api_.hosts()[forgetIndex_].name, text, columns);
                top.text(16, 77, "This 3DS will need a new QR to reconnect.", muted);
            }
            break;
        case View::Scan:
            scanner_.drawPreview(top, {72, 43, 256, 160});
            top.text(36, 219, "Point the outer camera at the QR code.", muted);
            break;
        case View::Projects:
            list(top, projects_, selection_);
            break;
        case View::Folders:
            if (!folder_.empty() && folders_.empty()) top.text(16, 57, "No subfolders here.", muted);
            else list(top, folders_, selection_);
            break;
        case View::Sessions: {
            auto rows = sessions_;
            for (auto& row : rows) {
                const auto state = sessionState(row.value);
                row.detail = projectDirectory_.empty() && !row.detail.empty()
                    ? std::string(state) + "  " + row.detail : state;
            }
            list(top, rows, selection_);
            break;
        }
        case View::Transcript:
            top.line(302, 4, sessionState(sessionId_), offline_ || hasRequest(sessionId_) ? amber : teal, 12);
            if (transcript_.empty()) top.text(16, 57, "No messages in this page.", muted);
            else drawLines(top, transcript_);
            break;
        case View::Requests: {
            std::vector<Entry> rows;
            for (const auto* request : sessionRequests()) {
                const bool form = member(*request, "fields").is_array();
                rows.push_back({form ? readString(*request, "title", "Questions")
                                     : readString(*request, "action", "Tool permission"),
                                form ? "Question" : "Permission request", {}, {}});
            }
            list(top, rows, selection_);
            break;
        }
        case View::Permission:
            drawLines(top, review_);
            break;
        case View::Form: {
            if (formDetails_) {
                drawLines(top, review_);
                break;
            }
            auto entries = formOptions();
            const std::string question = readString(field(), "description", readString(field(), "title"));
            int y = 42;
            auto questionLines = wrapText(std::string_view(question).substr(0, maxTranscriptBlockBytes), columns);
            std::size_t questionRows = 0;
            for (const auto& line : questionLines) {
                if (questionRows++ == 4) {
                    top.text(16, y, "...", muted);
                    y += 11;
                    break;
                }
                top.line(16, y, line, text, columns);
                y += 11;
            }
            y += 3;
            const std::size_t visible = std::max(1, (225 - y) / 22);
            const std::size_t first = selection_ / visible * visible;
            const auto end = std::min(first + visible, entries.size());
            for (std::size_t i = first; i < end; ++i) {
                if (i == selection_) top.fill({8, y - 1, 384, 21}, selected);
                top.line(16, y, entries[i].label, i == selection_ ? teal : text, columns);
                top.line(16, y + 10, entries[i].detail, muted, columns);
                y += 22;
            }
            break;
        }
        }
    }

    void drawBottom(const Screen& screen) const
    {
        screen.fill({0, 0, 320, 240}, canvas);
        screen.fill({0, 0, 320, 45}, panel);
        screen.text(12, 7, "Remote Client", text, 2);
        screen.text(12, 29, "START   Mode menu", muted);
        const auto buttons = controls();
        for (std::size_t i = 0; i < buttons.size(); ++i) {
            const auto& button = buttons[i];
            if (!button.key) continue;
            const auto bounds = buttonBounds(i);
            screen.fill(bounds, selected);
            screen.text(bounds.x + 7, bounds.y + 6, button.label, text);
            screen.text(bounds.x + 7, bounds.y + 19, button.shortcut, teal);
        }
        screen.fill({0, 190, 320, 50}, panel);
        if (fetching_) screen.text(12, 195, "Contacting host...", teal);
        int y = fetching_ ? 207 : 195;
        for (const auto& line : wrapText(std::string_view(status_).substr(0, 240), 37)) {
            if (y > 227) break;
            screen.text(12, y, line, statusColor_);
            y += 10;
        }
    }

    void draw() const
    {
        drawTop(Screen(GFX_TOP));
        drawBottom(Screen(GFX_BOTTOM));
    }

    RemoteApi api_;
    QrScanner scanner_;
    View view_ = View::Hosts;
    View sessionsBack_ = View::Projects;
    std::vector<Entry> projects_;
    std::vector<Entry> folders_;
    std::vector<Entry> sessions_;
    std::vector<Line> transcript_;
    std::vector<Line> review_;
    Json active_;
    Json forms_;
    Json permissions_;
    Json fields_;
    Json answers_;
    Cursors sessionPage_;
    Cursors messagePage_;
    std::string hostName_;
    std::string folder_;
    std::string projectDirectory_;
    std::string sessionId_;
    std::string sessionName_;
    std::string sessionCursor_;
    std::string messageCursor_;
    std::string requestId_;
    std::string formTitle_;
    std::string status_;
    Color statusColor_ = muted;
    std::optional<RemoteAction> uncertainAction_;
    std::size_t selection_ = 0;
    std::size_t scroll_ = 0;
    std::size_t forgetIndex_ = 0;
    std::size_t fieldIndex_ = 0;
    std::size_t reviewBytes_ = 0;
    u64 nextPoll_ = 0;
    u64 nextPreview_ = 0;
    unsigned cycle_ = 0;
    bool dirty_ = true;
    bool fetching_ = false;
    bool offline_ = false;
    bool authExpired_ = false;
    bool activeFresh_ = false;
    bool followTail_ = false;
    bool reviewComplete_ = false;
    bool formDetails_ = false;
};

} // namespace

void runRemoteClient()
{
    RemoteClient client;
    client.run();
}

} // namespace oc3ds
