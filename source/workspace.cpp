#include "workspace.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace oc3ds {
namespace {

using nlohmann::json;

constexpr std::size_t pathLimit = 480;
constexpr std::size_t componentLimit = 160;
constexpr std::size_t fileLimit = 256 * 1024;
constexpr std::size_t writeLimit = 64 * 1024;
constexpr std::size_t pageLimit = 8 * 1024;
constexpr std::size_t directoryPageSize = 32;
constexpr std::string_view backupSuffix = ".oc3ds-backup";
constexpr std::string_view stageSuffix = ".oc3ds-stage";

using Directory = std::unique_ptr<DIR, decltype(&closedir)>;
using File = std::unique_ptr<std::FILE, decltype(&std::fclose)>;

std::string error(std::string message) {
    return "Error: " + message;
}

std::string filesystemError(const std::string& operation, int code) {
    return error(operation + " (" + std::strerror(code) + ").");
}

bool isContinuation(unsigned char byte) {
    return (byte & 0xc0) == 0x80;
}

bool isText(std::string_view text) {
    for (std::size_t offset = 0; offset < text.size();) {
        const unsigned char first = text[offset++];
        if (first < 0x80) {
            if ((first < 0x20 && first != '\n' && first != '\r' && first != '\t') || first == 0x7f)
                return false;
            continue;
        }
        if (first < 0xc2 || first > 0xf4 || offset == text.size())
            return false;

        const unsigned char second = text[offset++];
        if (!isContinuation(second) || (first == 0xe0 && second < 0xa0) ||
            (first == 0xed && second >= 0xa0) || (first == 0xf0 && second < 0x90) ||
            (first == 0xf4 && second >= 0x90))
            return false;
        if (first >= 0xe0 && (offset == text.size() || !isContinuation(text[offset++])))
            return false;
        if (first >= 0xf0 && (offset == text.size() || !isContinuation(text[offset++])))
            return false;
    }
    return true;
}

bool validComponent(std::string_view name) {
    if (name.empty() || name.size() > componentLimit || name.back() == '.' ||
        name.front() == ' ' || name.back() == ' ' || !isText(name) ||
        name.find_first_of("/\\:*?\"<>|~\t\n\r") != std::string_view::npos)
        return false;

    // Reject alternate FAT spellings and reserve the sidecar names used for safe writes.
    std::string lower(name);
    for (char& ch : lower) {
        if (ch >= 'A' && ch <= 'Z')
            ch += 'a' - 'A';
    }
    const auto hasSuffix = [&](std::string_view suffix) {
        return lower.size() >= suffix.size() &&
               lower.compare(lower.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    return !hasSuffix(backupSuffix) && !hasSuffix(stageSuffix);
}

bool validPath(std::string_view path) {
    if (path.empty() || path.size() > pathLimit)
        return false;
    while (true) {
        const std::size_t slash = path.find('/');
        if (!validComponent(path.substr(0, slash)))
            return false;
        if (slash == std::string_view::npos)
            return true;
        path.remove_prefix(slash + 1);
    }
}

bool exactEntryExists(const std::string& parent, std::string_view name) {
    Directory directory(opendir(parent.c_str()), closedir);
    if (!directory)
        return false;
    while (const dirent* entry = readdir(directory.get())) {
        if (name == entry->d_name)
            return true;
    }
    return false;
}

std::string resolvePath(const std::string& root, const std::string& relative, bool allowMissing,
                        std::string& full, struct stat& info, bool& exists) {
    if (root.empty() || lstat(root.c_str(), &info) != 0 || !S_ISDIR(info.st_mode))
        return error("The SD workspace directory is unavailable.");

    full = root;
    exists = true;
    if (relative == ".")
        return {};

    std::size_t begin = 0;
    while (true) {
        if (!S_ISDIR(info.st_mode))
            return error("Every parent must be a directory inside the workspace.");
        const std::size_t slash = relative.find('/', begin);
        const std::string name = relative.substr(begin, slash - begin);
        std::string next = full + "/" + name;
        if (lstat(next.c_str(), &info) != 0) {
            const int code = errno;
            if (allowMissing && slash == std::string::npos && code == ENOENT) {
                full = std::move(next);
                exists = false;
                return {};
            }
            return filesystemError("Cannot open workspace path " + relative, code);
        }
        if (!exactEntryExists(full, name))
            return error("Use the exact path spelling shown by list_directory.");
        if (!S_ISDIR(info.st_mode) && (!S_ISREG(info.st_mode) || info.st_nlink != 1))
            return error("The path must be a regular file or directory inside the workspace.");

        full = std::move(next);
        if (slash == std::string::npos)
            return {};
        begin = slash + 1;
    }
}

const std::string* stringArgument(const json& args, const char* name) {
    const auto member = args.find(name);
    if (member == args.end())
        return nullptr;
    return member->get_ptr<const std::string*>();
}

bool integerArgument(const json& args, const char* name, std::size_t minimum, std::size_t maximum,
                     std::size_t fallback, std::size_t& value) {
    const auto member = args.find(name);
    if (member == args.end()) {
        value = fallback;
        return true;
    }
    if (!member->is_number_integer() || (!member->is_number_unsigned() && member->get<std::int64_t>() < 0))
        return false;

    const auto number = member->get<std::uint64_t>();
    if (number < minimum || number > maximum)
        return false;
    value = static_cast<std::size_t>(number);
    return true;
}

std::string listDirectory(const std::string& full, const std::string& relative, std::size_t offset) {
    Directory directory(opendir(full.c_str()), closedir);
    if (!directory)
        return filesystemError("Cannot list directory " + relative, errno);

    json entries = json::array();
    std::size_t index = 0;
    bool more = false;
    while (true) {
        errno = 0;
        const dirent* entry = readdir(directory.get());
        if (!entry) {
            if (errno != 0 && errno != ENOENT)
                return filesystemError("Could not finish listing directory " + relative, errno);
            break;
        }

        const std::string name = entry->d_name;
        if (!validComponent(name))
            continue;
        struct stat info{};
        if (lstat((full + "/" + name).c_str(), &info) != 0)
            continue;
        if (!S_ISDIR(info.st_mode) && (!S_ISREG(info.st_mode) || info.st_nlink != 1))
            continue;
        if (index++ < offset)
            continue;
        if (entries.size() == directoryPageSize) {
            more = true;
            break;
        }
        entries.push_back({{"name", name}, {"type", S_ISDIR(info.st_mode) ? "directory" : "file"}});
    }

    json result = {{"path", relative}, {"entries", std::move(entries)}};
    if (more)
        result["next_offset"] = offset + directoryPageSize;
    return result.dump();
}

std::string loadText(const std::string& full, const struct stat& info, std::string& content) {
    if (!S_ISREG(info.st_mode))
        return error("Choose a regular text file.");
    if (info.st_size < 0 || static_cast<std::uint64_t>(info.st_size) > fileLimit)
        return error("The file exceeds the 256 KiB text-file limit.");

    File file(std::fopen(full.c_str(), "rb"), std::fclose);
    if (!file)
        return filesystemError("Cannot open the file", errno);
    content.resize(static_cast<std::size_t>(info.st_size));
    if (std::fread(content.data(), 1, content.size(), file.get()) != content.size() ||
        std::fgetc(file.get()) != EOF || std::ferror(file.get()))
        return error("The file could not be read completely or changed during the read.");
    if (!isText(content))
        return error("Only UTF-8 text files can be read or replaced.");
    return {};
}

std::string readPage(const std::string& content, const std::string& relative, std::size_t line,
                     std::size_t byte, std::size_t maxLines) {
    std::size_t lineStart = 0;
    for (std::size_t current = 1; current < line; ++current) {
        const auto newline = content.find('\n', lineStart);
        if (newline == std::string::npos)
            return error("start_line is past the end of the file.");
        lineStart = newline + 1;
    }
    const std::size_t newline = std::min(content.find('\n', lineStart), content.size());
    if (byte > newline - lineStart ||
        (lineStart + byte < content.size() && isContinuation(content[lineStart + byte])))
        return error("start_byte must be a UTF-8 character boundary within start_line.");

    const std::size_t begin = lineStart + byte;
    std::size_t end = begin;
    for (std::size_t count = 0; count < maxLines && end < content.size(); ++count) {
        const auto next = content.find('\n', end);
        end = next == std::string::npos ? content.size() : next + 1;
    }
    if (end - begin > pageLimit) {
        end = begin + pageLimit;
        while (isContinuation(content[end]))
            --end;
    }

    json result = {{"path", relative}, {"start_line", line}, {"start_byte", byte},
                   {"content", content.substr(begin, end - begin)}};
    if (end < content.size()) {
        for (std::size_t at = begin; at < end; ++at) {
            if (content[at] == '\n') {
                ++line;
                lineStart = at + 1;
            }
        }
        result["next_start_line"] = line;
        result["next_start_byte"] = end - lineStart;
    }
    return result.dump();
}

std::string stageFile(const std::string& path, const std::string& content) {
    const int descriptor = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (descriptor < 0)
        return filesystemError("Cannot create the staging file at " + path, errno);

    std::size_t offset = 0;
    while (offset < content.size()) {
        const auto count = write(descriptor, content.data() + offset, content.size() - offset);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            break;
        offset += static_cast<std::size_t>(count);
    }
    const bool flushed = offset == content.size() && fsync(descriptor) == 0;
    const bool closed = close(descriptor) == 0;
    if (!flushed || !closed) {
        unlink(path.c_str());
        return error("Could not finish writing the staged file. The original file was left in place.");
    }
    return {};
}

std::string installFile(const std::string& full, const std::string& relative, bool exists,
                        const std::string& content) {
    const std::string stage = full + std::string(stageSuffix);
    const std::string backup = full + std::string(backupSuffix);
    struct stat info{};
    if (lstat(backup.c_str(), &info) == 0)
        return error("A previous backup exists at " + backup + ". Check it before retrying.");
    if (errno != ENOENT)
        return filesystemError("Cannot check for a previous backup", errno);

    const std::string stageError = stageFile(stage, content);
    if (!stageError.empty())
        return stageError;

    // libctru removes an existing rename destination before retrying the rename.
    // Keep the old file under its backup name until the staged file is in place.
    if (exists && std::rename(full.c_str(), backup.c_str()) != 0) {
        const int code = errno;
        unlink(stage.c_str());
        return filesystemError("Could not preserve the original file", code);
    }
    if (std::rename(stage.c_str(), full.c_str()) != 0) {
        const int code = errno;
        if (exists && std::rename(backup.c_str(), full.c_str()) != 0)
            return error("Could not install the staged file. The original is available at " + backup + ".");
        unlink(stage.c_str());
        return filesystemError("Could not install the staged file", code);
    }

    std::string result = "Wrote " + relative + " (" + std::to_string(content.size()) + " bytes).";
    if (exists && unlink(backup.c_str()) != 0)
        result += " A backup remains at " + backup + ".";
    return result;
}

json toolDefinition(const char* name, const char* description, json properties, json required) {
    return {{"type", "function"},
            {"function", {{"name", name}, {"description", description},
                          {"parameters", {{"type", "object"}, {"properties", std::move(properties)},
                                          {"required", std::move(required)}, {"additionalProperties", false}}}}}};
}

} // namespace

Workspace::Workspace(std::string root) : root_(std::move(root)) {
    while (root_.size() > 1 && root_.back() == '/' && root_[root_.size() - 2] != ':')
        root_.pop_back();
}

json Workspace::definitions() const {
    const json path = {{"type", "string"}, {"description", "Exact workspace-relative path using / separators."}};
    return json::array({
        toolDefinition("list_directory", "List up to 32 entries in an SD workspace directory.",
                       {{"path", {{"type", "string"}, {"description", "Workspace-relative directory. Use . for the root."}}},
                        {"offset", {{"type", "integer"}, {"minimum", 0}, {"description", "Use next_offset from the preceding page."}}}},
                       json::array({"path"})),
        toolDefinition("read_file", "Read a page of an SD workspace UTF-8 text file up to 256 KiB. Follow next_start_line and next_start_byte to continue.",
                       {{"path", path},
                        {"start_line", {{"type", "integer"}, {"minimum", 1}, {"description", "One-based starting line. Defaults to 1."}}},
                        {"start_byte", {{"type", "integer"}, {"minimum", 0}, {"description", "Offset in the starting line. Use next_start_byte if present."}}},
                        {"max_lines", {{"type", "integer"}, {"minimum", 1}, {"maximum", 200}, {"description", "Defaults to 80."}}}},
                       json::array({"path"})),
        toolDefinition("write_file", "Create or replace the entire UTF-8 text file after user approval. The parent must exist. Maximum content size is 64 KiB.",
                       {{"path", path}, {"content", {{"type", "string"}, {"description", "Complete new file contents."}}}},
                       json::array({"path", "content"})),
        toolDefinition("create_directory", "Create one directory in an existing SD workspace directory after user approval.",
                       {{"path", path}}, json::array({"path"}))
    });
}

bool Workspace::needsApproval(const std::string& tool) const {
    return tool == "write_file" || tool == "create_directory";
}

std::string Workspace::describe(const std::string& tool, const json& args) const {
    const std::string* path = stringArgument(args, "path");
    if (tool == "list_directory" && path && *path == ".")
        return "List workspace";
    if (!path || !validPath(*path))
        return "Invalid workspace path";
    if (tool == "list_directory")
        return "List " + *path;
    if (tool == "read_file")
        return "Read " + *path;
    if (tool == "create_directory")
        return "Create directory " + *path;
    if (tool == "write_file") {
        const std::string* content = stringArgument(args, "content");
        if (!content || content->size() > writeLimit || !isText(*content))
            return "Invalid text for " + *path;
        return "Write " + *path + " (" + std::to_string(content->size()) + " bytes)";
    }
    return *path;
}

std::string Workspace::run(const std::string& tool, const json& args, bool approved) const {
    if (tool != "list_directory" && tool != "read_file" && !needsApproval(tool))
        return error("Unknown workspace tool.");

    const std::string* relative = stringArgument(args, "path");
    if (!relative || (!validPath(*relative) && !(tool == "list_directory" && *relative == ".")))
        return error("Provide a valid relative workspace path. Use . to list the root directory.");
    const std::string* content = nullptr;
    if (tool == "write_file") {
        content = stringArgument(args, "content");
        if (!content || content->size() > writeLimit || !isText(*content))
            return error("content must be UTF-8 text of at most 64 KiB.");
    }
    if (needsApproval(tool) && !approved)
        return error("The user declined the workspace change.");

    std::string full;
    struct stat info{};
    bool exists = false;
    const auto pathError = resolvePath(root_, *relative, needsApproval(tool), full, info, exists);
    if (!pathError.empty())
        return pathError;

    if (tool == "list_directory") {
        if (!S_ISDIR(info.st_mode))
            return error("Choose a workspace directory to list.");
        std::size_t offset;
        if (!integerArgument(args, "offset", 0, 100000, 0, offset))
            return error("offset must be an integer from 0 to 100000.");
        return listDirectory(full, *relative, offset);
    }

    if (tool == "create_directory") {
        if (exists)
            return error("A file or directory already exists at " + *relative + ".");
        if (mkdir(full.c_str(), 0777) != 0)
            return filesystemError("Cannot create directory " + *relative, errno);
        return "Created directory " + *relative + ".";
    }

    if (tool == "read_file") {
        std::size_t line;
        std::size_t byte;
        std::size_t maxLines;
        if (!integerArgument(args, "start_line", 1, fileLimit + 1, 1, line) ||
            !integerArgument(args, "start_byte", 0, fileLimit, 0, byte) ||
            !integerArgument(args, "max_lines", 1, 200, 80, maxLines))
            return error("Provide a valid integer start_line, start_byte and max_lines.");

        std::string fileContent;
        const std::string readError = loadText(full, info, fileContent);
        if (!readError.empty())
            return readError;
        return readPage(fileContent, *relative, line, byte, maxLines);
    }

    if (exists) {
        std::string original;
        const std::string readError = loadText(full, info, original);
        if (!readError.empty())
            return readError;
        if (original == *content)
            return "The workspace file already contains those bytes.";
    }
    return installFile(full, *relative, exists, *content);
}

} // namespace oc3ds
