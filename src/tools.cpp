#include "tools.hpp"
#include "util.hpp"
#include <fstream>
#include <sstream>
#include <cstring>
#include <cerrno>
#include <csignal>
#include <algorithm>
#include <climits>
#include <limits>
#include <iterator>
#include <set>
#include <unistd.h>
#include <poll.h>
#include <sys/wait.h>
#include <fcntl.h>

bool parse_tool_arguments(const nlohmann::json& raw,
                          nlohmann::json& arguments,
                          std::string* err) {
    if (err) err->clear();

    if (raw.is_string()) {
        try {
            arguments = nlohmann::json::parse(raw.get<std::string>());
        } catch (const nlohmann::json::parse_error& e) {
            if (err) *err = std::string("arguments are not valid JSON: ") + e.what();
            return false;
        }
    } else {
        arguments = raw;
    }

    if (!arguments.is_object()) {
        if (err) *err = "arguments must be a JSON object";
        return false;
    }
    return true;
}

namespace {

// Ceiling on a per-call timeout, so a model cannot ask execute() to hang for
// hours; the config default is the usual budget and this only bounds overrides.
constexpr int64_t kMaxCommandTimeoutSecs = 3600;

// Upper bound on one poll() slice. The wait also ends on child exit, so this
// only decides how coarsely a still-running child is re-checked, not how long
// the caller waits past the command finishing.
constexpr int kPollSliceMs = 50;

bool json_integer(const nlohmann::json& value, int64_t& out) {
    if (value.is_number_unsigned()) {
        uint64_t n = value.get<uint64_t>();
        if (n > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) return false;
        out = static_cast<int64_t>(n);
        return true;
    }
    if (!value.is_number_integer()) return false;
    out = value.get<int64_t>();
    return true;
}

// Reason a file path cannot be opened; "" means "exists, not a directory"
// (the caller's open() decides the rest).
std::string file_reason(const std::string& p) {
    std::error_code ec;
    auto st = fs::status(p, ec);
    if (st.type() == fs::file_type::not_found || ec == std::errc::no_such_file_or_directory)
        return "file does not exist: " + p;
    if (ec == std::errc::permission_denied) return "permission denied: " + p;
    if (ec) return "cannot access " + p + ": " + ec.message();
    if (st.type() == fs::file_type::directory)
        return "\"" + p + "\" is a directory - use list_directory instead";
    if (st.type() != fs::file_type::regular)
        return "not a regular file: " + p;
    return "";
}

// Reason a directory cannot be listed; "" means "is a directory".
std::string dir_reason(const std::string& p) {
    std::error_code ec;
    auto st = fs::status(p, ec);
    if (st.type() == fs::file_type::not_found || ec == std::errc::no_such_file_or_directory)
        return "directory does not exist: " + p;
    if (ec == std::errc::permission_denied) return "permission denied: " + p;
    if (ec) return "cannot access " + p + ": " + ec.message();
    if (st.type() != fs::file_type::directory) return "\"" + p + "\" is a file, not a directory";
    if (::access(p.c_str(), R_OK | X_OK) != 0)
        return std::string("permission denied: ") + p;
    return "";
}

std::string os_error(const char* verb, const std::string& p) {
    int e = errno;
    return std::string(verb) + " " + p + ": " + (e ? std::strerror(e) : "unknown error");
}

}  // namespace

nlohmann::json tool_definitions() {
    return nlohmann::json::array({
        {
            {"type", "function"},
            {"function", {
                {"name", "read_file"},
                {"description", "Read a text file. Path is relative to the working directory, e.g. src/main.cpp. To read part of a large file, set offset to the number of lines to skip from the beginning (zero-based; default 0) and limit to the maximum number of lines to return. Example: offset=20, limit=10 returns lines 21-30. If offset and limit are omitted, the whole file is returned. Paginated output includes the actual 1-based line range and says when more lines remain. On failure, the error names the path that was tried."},
                {"parameters", {
                    {"type", "object"},
                    {"properties", {
                        {"path", {{"type", "string"}, {"description", "File path"}}},
                        {"offset", {{"type", "integer"}, {"minimum", 0}, {"description", "Zero-based number of lines to skip from the beginning (default 0). For example, offset=20 starts at line 21."}}},
                        {"limit", {{"type", "integer"}, {"minimum", 1}, {"description", "Maximum number of lines to return (default: all remaining lines)"}}}
                    }},
                    {"required", nlohmann::json::array({"path"})}
                }}
            }}
        },
        {
            {"type", "function"},
            {"function", {
                {"name", "write_file"},
                {"description", "Write or replace the entire contents of a file. Creates parent directories if needed."},
                {"parameters", {
                    {"type", "object"},
                    {"properties", {
                        {"path", {{"type", "string"}}},
                        {"content", {{"type", "string"}}}
                    }},
                    {"required", nlohmann::json::array({"path", "content"})}
                }}
            }}
        },
        {
            {"type", "function"},
            {"function", {
                {"name", "edit_file"},
                {"description", "Replace a specific substring in a file with new text. old_text must match exactly once."},
                {"parameters", {
                    {"type", "object"},
                    {"properties", {
                        {"path", {{"type", "string"}}},
                        {"old_text", {{"type", "string"}}},
                        {"new_text", {{"type", "string"}}}
                    }},
                    {"required", nlohmann::json::array({"path", "old_text", "new_text"})}
                }}
            }}
        },
        {
            {"type", "function"},
            {"function", {
                {"name", "list_directory"},
                {"description", "List files and directories at path. Output is prefixed with the path so entries can be passed to other tools directly."},
                {"parameters", {
                    {"type", "object"},
                    {"properties", {
                        {"path", {{"type", "string"}, {"description", "Directory path (default .)"}}}
                    }},
                    {"required", nlohmann::json::array()}
                }}
            }}
        },
        {
            {"type", "function"},
            {"function", {
                {"name", "execute"},
                {"description", "Run a shell command in the working directory. Prefer non-interactive commands. A command still running when its timeout expires is killed."},
                {"parameters", {
                    {"type", "object"},
                    {"properties", {
                        {"command", {{"type", "string"}}},
                        {"timeout_seconds", {{"type", "integer"},
                                             {"minimum", 0},
                                             {"maximum", 3600},
                                             {"description", "Kill the command after this many seconds (default 120; 0 disables the timeout; max 3600). Raise it for slow builds or test suites."}}}
                    }},
                    {"required", nlohmann::json::array({"command"})}
                }}
            }}
        },
        {
            {"type", "function"},
            {"function", {
                {"name", "search"},
                {"description", "Search for a text pattern recursively under path using ripgrep (or grep). Each match is one line of path:line:text, with path relative to the working directory. No matches is a normal result, not an error."},
                {"parameters", {
                    {"type", "object"},
                    {"properties", {
                        {"pattern", {{"type", "string"}}},
                        {"path", {{"type", "string"}, {"description", "Root path (default .)"}}}
                    }},
                    {"required", nlohmann::json::array({"pattern"})}
                }}
            }}
        },
        {
            {"type", "function"},
            {"function", {
                {"name", "ask"},
                {"description", "Ask the user a question with selectable options. Use when you need clarification, a decision, or input before continuing. Provide a concise question and 2-4 short options; a \"Type your own answer...\" option is added automatically and lets the user type a custom answer. Returns the user's selected or typed answer as text."},
                {"parameters", {
                    {"type", "object"},
                    {"properties", {
                        {"question", {{"type", "string"}, {"description", "Question to show the user"}}},
                        {"options", {{"type", "array"}, {"description", "Answer options to choose from (2-4 short labels)"}, {"items", {{"type", "string"}}}, {"minItems", 1}}}
                    }},
                    {"required", nlohmann::json::array({"question", "options"})}
                }}
            }}
        }
    });
}

ToolRunner::ToolRunner(Config& cfg, std::string cwd) : cfg_(cfg), cwd_(std::move(cwd)) {}

bool ToolRunner::is_readonly(const std::string& name) {
    // ask is read-only in the sense that it changes nothing on disk, so it
    // never needs the y/N destructive-tool prompt; it runs its own
    // interactive picker instead.
    return name == "read_file" || name == "list_directory" || name == "search" ||
           name == "ask";
}

std::optional<std::string> ToolRunner::safe_path(const std::string& user_path) {
    auto p = util::resolve_safe_path(cwd_, user_path, cfg_.allow_path_escape);
    if (!p) return std::nullopt;
    return p->string();
}

std::string ToolRunner::path_denied(const std::string& user_path) const {
    return "path \"" + user_path + "\" resolves outside the working directory (" + cwd_ +
           ") - path escape is disabled";
}

ToolResult ToolRunner::run(const std::string& name,
                           const nlohmann::json& arguments,
                           std::function<bool(const std::string& prompt)> confirm_fn,
                           std::function<bool()> pump_fn,
                           OutputFn output_fn) {
    // Validate before prompting: confirming a nonexistent tool would waste a
    // prompt on a call that cannot run.
    bool known = name == "read_file" || name == "write_file" || name == "edit_file" ||
                 name == "list_directory" || name == "execute" || name == "search" ||
                 name == "ask";
    if (!known) {
        return {false, "unknown tool \"" + name +
                           "\" - available: read_file, write_file, edit_file, "
                           "list_directory, execute, search, ask"};
    }

    // ask runs its own interactive picker; it never takes the y/N prompt.
    // A cancellation stays a plain "Cancelled by user." like the y/N path,
    // so it renders as a normal result rather than a red error.
    if (name == "ask") {
        auto r = ask(arguments);
        r.output = util::sanitize_utf8(r.output);
        if (!r.ok && r.output != "Cancelled by user." &&
            r.output.rfind("ERROR:", 0) != 0)
            r.output = "ERROR: " + r.output;
        return r;
    }

    bool readonly = is_readonly(name);
    if (!readonly && !cfg_.auto_approve_tools) {
    // The caller already prints the tool name and arguments, so the prompt is
    // just the question.
        std::string prompt = "Execute " + name + "? [y/N] ";
        if (!confirm_fn || !confirm_fn(prompt)) {
            return {false, "Cancelled by user."};
        }
    }

    ToolResult r;
    if (name == "read_file") r = read_file(arguments);
    else if (name == "write_file") r = write_file(arguments);
    else if (name == "edit_file") r = edit_file(arguments);
    else if (name == "list_directory") r = list_directory(arguments);
    else if (name == "execute") r = execute(arguments, pump_fn, output_fn);
    else r = search(arguments, pump_fn);

    // execute/search can emit arbitrary bytes: always sanitize first.
    r.output = util::sanitize_utf8(r.output);
    if (r.output.size() > cfg_.max_tool_output_bytes) {
        r.output = util::truncate(r.output, cfg_.max_tool_output_bytes);
        r.output = util::sanitize_utf8(r.output);
    }
    if (!r.ok && r.output.rfind("ERROR:", 0) != 0) r.output = "ERROR: " + r.output;
    return r;
}

ToolResult ToolRunner::read_file(const nlohmann::json& args) {
    if (!args.contains("path")) return {false, "missing required argument \"path\""};
    if (!args["path"].is_string()) return {false, "argument \"path\" must be a string"};
    std::string arg = args["path"].get<std::string>();
    auto sp = safe_path(arg);
    if (!sp) return {false, path_denied(arg)};

    std::string why = file_reason(*sp);
    if (!why.empty()) return {false, why};

    bool paging = false;
    long start = 1;
    long limit = 0;  // 0 = to end of file
    if (args.contains("start"))
        return {false, "argument \"start\" is no longer supported; use \"offset\""};
    if (args.contains("offset")) {
        int64_t n = 0;
        if (!json_integer(args["offset"], n) || n < 0 ||
            static_cast<uint64_t>(n) >= static_cast<uint64_t>(LONG_MAX))
            return {false, "argument \"offset\" must be a non-negative integer in range"};
        start = static_cast<long>(n) + 1;
        paging = true;
    }
    if (args.contains("limit")) {
        int64_t n = 0;
        if (!json_integer(args["limit"], n) || n < 1 ||
            static_cast<uint64_t>(n) > static_cast<uint64_t>(LONG_MAX))
            return {false, "argument \"limit\" must be a positive integer"};
        limit = static_cast<long>(n);
        paging = true;
    }

    errno = 0;
    std::ifstream in(*sp, std::ios::binary);
    if (!in) return {false, os_error("cannot open", *sp)};

    if (paging) {
        // Stream with getline and stop at the limit so paging huge files is
        // cheap.
        char sample[8192];
        in.read(sample, sizeof(sample));
        std::string head(sample, static_cast<size_t>(in.gcount()));
        if (util::looks_binary(head)) {
            return {false,
                    "refusing to read binary/non-text file: " + *sp +
                        ". Use execute with hexdump/od/file if you need binary inspection."};
        }
        in.clear();
        in.seekg(0);

        char chunk[4096];
        size_t chunk_pos = 0;
        size_t chunk_size = 0;
        bool chunk_eof = false;
        auto next_line = [&in, &chunk_pos, &chunk_size, &chunk_eof, &chunk]
                         (std::string* dst, size_t cap, bool& truncated) {
            if (dst) dst->clear();
            truncated = false;
            bool got = false;
            for (;;) {
                if (chunk_pos == chunk_size) {
                    if (chunk_eof) return got;
                    in.read(chunk, sizeof(chunk));
                    chunk_size = static_cast<size_t>(in.gcount());
                    chunk_pos = 0;
                    if (chunk_size < sizeof(chunk)) chunk_eof = true;
                    if (chunk_size == 0) return got;
                }
                const size_t available = chunk_size - chunk_pos;
                const void* found = std::memchr(chunk + chunk_pos, '\n', available);
                const size_t count = found
                    ? static_cast<const char*>(found) - (chunk + chunk_pos)
                    : available;
                if (count > 0) {
                    got = true;
                    if (dst) {
                        const size_t room = dst->size() < cap ? cap - dst->size() : 0;
                        const size_t take = std::min(count, room);
                        dst->append(chunk + chunk_pos, take);
                        if (take < count) truncated = true;
                    }
                    chunk_pos += count;
                }
                if (found) {
                    ++chunk_pos;  // consume the newline
                    return true;
                }
            }
        };

        std::string text;
        long lineno = 0;
        long selected = 0;
        bool content_truncated = false;
        bool total_known = false;
        long total = -1;
        for (;;) {
            if (limit > 0 && selected >= limit) {
                bool ignored = false;
                if (next_line(nullptr, 0, ignored)) {
                    // There are more lines, but do not scan an unrequested tail.
                } else {
                    total = lineno;
                    total_known = true;
                }
                break;
            }

            std::string line;
            bool line_truncated = false;
            size_t remaining = text.size() < cfg_.max_file_bytes
                                   ? cfg_.max_file_bytes - text.size()
                                   : 0;
            if (selected > 0 && remaining > 0) --remaining;  // separating newline
            bool keep_line = lineno + 1 >= start;
            if (!next_line(keep_line ? &line : nullptr, remaining, line_truncated)) {
                total = lineno;
                total_known = true;
                break;
            }
            ++lineno;
            if (lineno < start) continue;

            if (selected > 0) {
                if (text.size() < cfg_.max_file_bytes) text.push_back('\n');
                else content_truncated = true;
            }
            size_t room = text.size() < cfg_.max_file_bytes
                              ? cfg_.max_file_bytes - text.size()
                              : 0;
            text.append(line, 0, room);
            content_truncated = content_truncated || line_truncated || line.size() > room;
            ++selected;
        }

        if (selected == 0) {
            if (lineno == 0) return {false, "file is empty: " + *sp};
            return {false, "offset " + std::to_string(start - 1) + " is past the end of " +
                                *sp + " (" + std::to_string(lineno) +
                                (lineno == 1 ? " line)" : " lines)")};
        }

        long last = start + selected - 1;
        std::string header = "[" + *sp + " lines " + std::to_string(start) + "-" +
                             std::to_string(last);
        if (total_known) header += " of " + std::to_string(total);
        else header += "; more lines below - increase offset/limit to continue";
        header += "]";
        if (content_truncated)
            text += "\n[content truncated at " +
                    std::to_string(cfg_.max_file_bytes) + " bytes]";
        text = util::sanitize_utf8(header + "\n" + text);
        return {true, text};
    }

    in.seekg(0, std::ios::end);
    auto sz = in.tellg();
    if (sz < 0) return {false, "cannot size file"};

    size_t to_read = static_cast<size_t>(sz);
    bool truncated = false;
    if (to_read > cfg_.max_file_bytes) {
        to_read = cfg_.max_file_bytes;
        truncated = true;
    }

    in.seekg(0);
    std::string buf(to_read, '\0');
    in.read(&buf[0], static_cast<std::streamsize>(to_read));
    buf.resize(static_cast<size_t>(in.gcount()));

    if (util::looks_binary(buf)) {
        return {false,
                "refusing to read binary/non-text file: " + *sp +
                    " (" + std::to_string(static_cast<size_t>(sz)) + " bytes). "
                    "Use execute with hexdump/od/file if you need binary inspection."};
    }

    std::string text = util::sanitize_utf8(buf);  // valid UTF-8 for JSON/Ollama
    if (truncated) {
        text += "\n[output truncated at " + std::to_string(cfg_.max_file_bytes) + " bytes]\n";
    }
    if (!util::is_valid_utf8(text)) text = util::sanitize_utf8(text);  // belt-and-braces
    return {true, text};
}

ToolResult ToolRunner::write_file(const nlohmann::json& args) {
    if (!args.contains("path")) return {false, "missing required argument \"path\""};
    if (!args["path"].is_string()) return {false, "argument \"path\" must be a string"};
    if (!args.contains("content")) return {false, "missing required argument \"content\""};
    if (!args["content"].is_string()) return {false, "argument \"content\" must be a string"};
    std::string arg = args["path"].get<std::string>();
    const std::string& content = args["content"].get_ref<const std::string&>();
    if (content.size() > cfg_.max_file_bytes)
        return {false, "content exceeds max_file_bytes (" +
                           std::to_string(cfg_.max_file_bytes) + " bytes)"};
    auto sp = safe_path(arg);
    if (!sp) return {false, path_denied(arg)};

    // A missing target is the normal case for write_file, not an error.
    // Some filesystem implementations set ec=ENOENT when status() reports
    // not_found. Treat that one status as absence, but retain other errors.
    std::error_code ec;
    fs::file_status target_status = fs::status(*sp, ec);
    bool exists = fs::exists(target_status);
    // status() reports a missing path as not_found and may also set ENOENT.
    // Treat only that condition as the expected "new file" case; errors such
    // as permission_denied or not_a_directory remain actionable failures.
    if (ec == std::errc::no_such_file_or_directory) {
        ec.clear();
        exists = false;
    }
    if (ec) return {false, "cannot access " + *sp + ": " + ec.message()};
    if (exists) {
        if (fs::is_directory(target_status))
            return {false, "\"" + *sp + "\" is a directory - cannot write a file over it"};
        if (!fs::is_regular_file(target_status)) {
            return {false, "not a regular file: " + *sp};
        }
    }

    fs::path p(*sp);
    if (p.has_parent_path()) {
        fs::create_directories(p.parent_path(), ec);
        if (ec)
            return {false, "cannot create parent directories for " + *sp + ": " + ec.message()};
    }

    std::string write_error;
    if (!util::write_file_atomic(*sp, content, &write_error))
        return {false, "cannot write " + *sp + ": " + write_error};
    return {true, "Wrote " + *sp + " (" + std::to_string(content.size()) + " bytes)"};
}

ToolResult ToolRunner::edit_file(const nlohmann::json& args) {
    if (!args.contains("path")) return {false, "missing required argument \"path\""};
    if (!args["path"].is_string()) return {false, "argument \"path\" must be a string"};
    if (!args.contains("old_text")) return {false, "missing required argument \"old_text\""};
    if (!args["old_text"].is_string()) return {false, "argument \"old_text\" must be a string"};
    if (!args.contains("new_text")) return {false, "missing required argument \"new_text\""};
    if (!args["new_text"].is_string()) return {false, "argument \"new_text\" must be a string"};
    std::string arg = args["path"].get<std::string>();
    auto sp = safe_path(arg);
    if (!sp) return {false, path_denied(arg)};

    std::string why = file_reason(*sp);
    if (!why.empty()) return {false, why};

    std::error_code size_ec;
    uintmax_t file_size = fs::file_size(*sp, size_ec);
    if (!size_ec && file_size > cfg_.max_file_bytes)
        return {false, "file exceeds max_file_bytes (" +
                           std::to_string(cfg_.max_file_bytes) + " bytes): " + *sp};

    errno = 0;
    std::ifstream in(*sp, std::ios::binary);
    if (!in) return {false, os_error("cannot open", *sp)};
    std::ostringstream ss;
    ss << in.rdbuf();
    std::string content = ss.str();
    std::string old_t = args["old_text"].get<std::string>();
    std::string new_t = args["new_text"].get<std::string>();
    if (old_t.empty())
        return {false, "argument \"old_text\" must not be empty"};

    size_t pos = content.find(old_t);
    if (pos == std::string::npos)
        return {false, "old_text not found in " + *sp};
    size_t matches = 1;
    for (size_t p = content.find(old_t, pos + old_t.size()); p != std::string::npos;
         p = content.find(old_t, p + old_t.size())) {
        ++matches;
    }
    if (matches > 1)
        return {false, "old_text matches " + std::to_string(matches) + " times in " + *sp +
                           " - add more surrounding context so it matches exactly once"};

    content.replace(pos, old_t.size(), new_t);
    if (content.size() > cfg_.max_file_bytes)
        return {false, "edited content exceeds max_file_bytes (" +
                           std::to_string(cfg_.max_file_bytes) + " bytes)"};
    std::string write_error;
    if (!util::write_file_atomic(*sp, content, &write_error))
        return {false, "cannot write " + *sp + ": " + write_error};
    return {true, "Edited " + *sp};
}

ToolResult ToolRunner::list_directory(const nlohmann::json& args) {
    std::string path = ".";
    if (args.contains("path")) {
        if (!args["path"].is_string())
            return {false, "argument \"path\" must be a string"};
        path = args["path"].get<std::string>();
    }
    auto sp = safe_path(path);
    if (!sp) return {false, path_denied(path)};

    std::string why = dir_reason(*sp);
    if (!why.empty()) return {false, why};

    // Prefix entries with the requested path so results can be passed straight
    // to read_file/edit_file.
    std::string prefix;
    if (path != "." && path != "./" && path != "/") {
        prefix = path;
        if (prefix.back() != '/') prefix += '/';
    }

    std::error_code ec;
    const std::string header = "Listing " + path + ":\n";
    constexpr const char* kTruncated = "[listing truncated]\n";
    const size_t max_output = cfg_.max_tool_output_bytes;
    const size_t marker_size = std::strlen(kTruncated);
    const size_t budget = max_output > header.size() + marker_size
                              ? max_output - header.size() - marker_size
                              : 0;
    std::set<std::string> entries;
    size_t entry_bytes = 0;
    bool truncated = false;
    // Manual iteration with ec: the throwing overloads would terminate on a
    // stat error mid-listing.
    fs::directory_iterator it(*sp, ec);
    if (ec) return {false, "cannot list " + *sp + ": " + ec.message()};
    for (fs::directory_iterator end; it != end; it.increment(ec)) {
        if (ec) break;
        std::string name = it->path().filename().string();
        std::error_code tec;
        if (it->is_directory(tec)) name += "/";
        std::string entry = prefix + name;
        const size_t cost = entry.size() + 1;  // newline
        if (cost > budget) {
            truncated = true;
            continue;
        }
        auto inserted = entries.insert(std::move(entry));
        if (!inserted.second) continue;
        entry_bytes += cost;
        while (entry_bytes > budget && !entries.empty()) {
            auto last = std::prev(entries.end());
            entry_bytes -= last->size() + 1;
            entries.erase(last);
            truncated = true;
        }
    }
    if (ec) return {false, "cannot list " + *sp + ": " + ec.message()};
    std::string output = header;
    if (entries.empty() && !truncated) output += "(empty)\n";
    for (const auto& e : entries) output += e + "\n";
    if (truncated) output += kTruncated;
    return {true, output};
}

ToolResult ToolRunner::execute(const nlohmann::json& args,
                              const std::function<bool()>& pump,
                              const OutputFn& output_callback) {
    if (!args.contains("command")) return {false, "missing required argument \"command\""};
    if (!args["command"].is_string()) return {false, "argument \"command\" must be a string"};
    std::string cmd = args["command"].get<std::string>();

    // Wall-clock budget. A per-call timeout_seconds wins over the config
    // default; 0 in the config means no limit. It is a ceiling, never a delay:
    // the wait below ends the moment the command is done, however much of the
    // budget is left.
    uint64_t budget_ms = 0;
    uint64_t secs = static_cast<uint64_t>(cfg_.command_timeout);
    if (args.contains("timeout_seconds")) {
        int64_t requested = 0;
        if (!json_integer(args["timeout_seconds"], requested) || requested < 0)
            return {false, "argument \"timeout_seconds\" must be a non-negative integer"};
        secs = static_cast<uint64_t>(requested);
    }
    if (secs > 0)
        budget_ms = std::min(secs, static_cast<uint64_t>(kMaxCommandTimeoutSecs)) * 1000;

    // /bin/sh -c in cwd, stdout+stderr captured, output capped.
    int pipefd[2];
    if (pipe(pipefd) != 0)
        return {false, std::string("pipe failed: ") + std::strerror(errno)};

    pid_t pid = fork();
    if (pid < 0) {
        int e = errno;
        close(pipefd[0]); close(pipefd[1]);
        return {false, std::string("fork failed: ") + std::strerror(e)};
    }
    if (pid == 0) {
        // child: async-signal-safe calls only from here on
        // Own process group, so the timeout can kill the whole tree. Killing
        // only the shell would leave a backgrounded grandchild running.
        setpgid(0, 0);
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[1]);
        int nullfd = open("/dev/null", O_RDONLY);
        if (nullfd < 0 || dup2(nullfd, STDIN_FILENO) < 0) {
            static const char m[] = "stdin setup failed: cannot isolate command input\n";
            ssize_t w = ::write(STDERR_FILENO, m, sizeof(m) - 1); (void)w;
            _exit(127);
        }
        if (nullfd != STDIN_FILENO) close(nullfd);
        if (chdir(cwd_.c_str()) != 0) {
            static const char m[] = "chdir failed: cannot change to the working directory\n";
            ssize_t w = ::write(STDOUT_FILENO, m, sizeof(m) - 1); (void)w;
            _exit(127);
        }
        execl("/bin/sh", "sh", "-c", cmd.c_str(), static_cast<char*>(nullptr));
        static const char m[] = "exec failed: cannot start /bin/sh\n";
        ssize_t w = ::write(STDOUT_FILENO, m, sizeof(m) - 1); (void)w;
        _exit(127);
    }
    // Also set it here: whichever of parent and child gets there first, the
    // group exists before the timeout can try to signal it. EACCES just means
    // the child already exec'd, which is fine.
    setpgid(pid, pid);
    close(pipefd[1]);

    std::string output;
    char buf[4096];
    size_t limit = cfg_.max_tool_output_bytes;
    const uint64_t start = util::steady_ms();
    bool timed_out = false;
    bool truncated = false;
    bool cancelled = false;
    bool reaped = false;
    int status = 0;

    // Watch the pipe and the child together. poll() returns on whichever
    // happens first, so a command that finishes early ends the wait at once
    // instead of idling out the rest of its timeout.
    for (;;) {
        // Let the caller keep its UI alive while the command runs, and let it
        // call the wait off. Skipped once the child is reaped: that tail is a
        // pure drain of the pipe buffer, not a wait on anything.
        if (pump && !reaped && pump()) {
            cancelled = true;
            break;
        }
        int slice = kPollSliceMs;
        if (budget_ms) {
            uint64_t elapsed = util::steady_ms() - start;
            if (elapsed >= budget_ms) {
                timed_out = true;
                break;
            }
            slice = static_cast<int>(std::min<uint64_t>(budget_ms - elapsed,
                                                        static_cast<uint64_t>(kPollSliceMs)));
        }
        // Once the child is reaped, only what is already buffered can arrive:
        // poll non-blocking so the tail of its output is picked up without
        // waiting on a write end a surviving grandchild may still hold open.
        if (reaped) slice = 0;

        struct pollfd pfd{};
        pfd.fd = pipefd[0];
        pfd.events = POLLIN;
        int pr = ::poll(&pfd, 1, slice);
        if (pr < 0) {
            // Signals lack SA_RESTART, so resize/Ctrl-C fails poll with EINTR -
            // not EOF, so retry rather than cut output short.
            if (errno == EINTR) continue;
            break;
        }
        // Child already reaped and nothing left buffered: its output is
        // complete, so stop rather than spin on a zero-timeout poll.
        if (reaped && (pr == 0 || !(pfd.revents & (POLLIN | POLLHUP | POLLERR)))) break;
        if (pr > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n = read(pipefd[0], buf, sizeof(buf));
            if (n > 0) {
                size_t remaining = limit - output.size();
                size_t take = std::min(static_cast<size_t>(n), remaining);
                output.append(buf, take);
                if (take > 0 && output_callback)
                    output_callback(std::string(buf, take));
                if (static_cast<size_t>(n) > remaining) {
                    truncated = true;
                    break;
                }
            } else if (n == 0) {
                break;  // EOF: the command closed its output
            } else if (errno != EINTR && errno != EAGAIN) {
                break;
            }
        }
        // The child can exit while a grandchild still holds the write end, so
        // EOF alone is not "finished". Reaping here ends the wait at the real
        // end of the command rather than at the end of the timeout.
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            reaped = true;
        } else if (w < 0 && errno != EINTR) {
            break;
        }
    }

    if (timed_out || cancelled || truncated)
        killpg(pid, SIGKILL);  // the group, not just the shell
    close(pipefd[0]);
    if (!reaped) {
        // Retry until the child is reaped: giving up would leave a zombie and
        // let status 0 misreport a failure as success.
        pid_t w;
        while ((w = waitpid(pid, &status, 0)) < 0 && errno == EINTR) {
        }
        reaped = (w == pid);
    }
    if (!reaped) {
        // status was never filled in; reporting it would claim success.
        return {false, std::string("waitpid failed: ") + std::strerror(errno)};
    }
    if (cancelled) {
        // Whatever the command printed before it was killed is still its output;
        // the exit status belongs to our SIGKILL, not to the command.
        if (output.empty()) output = "(no output)";
        return {false, output + "\n[cancelled by user - command killed]\n"};
    }
    if (timed_out) {
        if (output.empty()) output = "(no output)";
        output += "\n[timed out after " + std::to_string(budget_ms / 1000) +
                  "s - command killed]\n";
        return {false, output};
    }
    // Hitting the limit closes the pipe under the child (SIGPIPE, reported as
    // 141), so that exit status is our doing, not a failure.
    if (truncated) output += "\n[output truncated]\n";
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (WIFSIGNALED(status)) {
        if (!(truncated && WTERMSIG(status) == SIGPIPE))
            output += "\n[killed by signal " + std::to_string(WTERMSIG(status)) + "]\n";
    } else if (code != 0 && !truncated) {
        output += "\n[exit code " + std::to_string(code) + "]\n";
    }
    if (output.empty()) output = "(no output)";
    return {code == 0 || truncated, output};
}

ToolResult ToolRunner::search(const nlohmann::json& args,
                             const std::function<bool()>& pump) {
    if (!args.contains("pattern")) return {false, "missing required argument \"pattern\""};
    if (!args["pattern"].is_string()) return {false, "argument \"pattern\" must be a string"};
    std::string pattern = args["pattern"].get<std::string>();
    if (pattern.empty()) return {false, "argument \"pattern\" must not be empty"};
    std::string path = ".";
    if (args.contains("path")) {
        if (!args["path"].is_string())
            return {false, "argument \"path\" must be a string"};
        path = args["path"].get<std::string>();
    }
    auto sp = safe_path(path);
    if (!sp) return {false, path_denied(path)};
    std::error_code ec;
    if (!fs::exists(*sp, ec) || ec)
        return {false, "search path does not exist: " + *sp};

    // Prefer rg, fall back to grep -r (probed at run time; rg is not always in
    // /usr/bin). Exit code 1 = "no matches", a normal result, normalized to 0.
    std::string root = *sp;
    std::error_code rec;
    fs::path rel = fs::relative(*sp, fs::weakly_canonical(cwd_), rec);
    if (!rec) {
        std::string rs = rel.string();
        if (rs.empty()) {
            root = ".";
        } else if (rs.rfind("..", 0) != 0) {
            root = rs;  // stays under cwd, so matches read back as relative paths
        }
    }
    std::string pat = util::shell_escape(pattern);
    std::string rt = util::shell_escape(root);
    std::string cmd = "if command -v rg >/dev/null 2>&1; then "
                      "rg -n --no-heading --with-filename -S --max-count 50 -- " + pat + " " + rt +
                      " || [ $? -eq 1 ]; else "
                      "grep -rnH --max-count=50 -E -- " + pat + " " + rt +
                      " || [ $? -eq 1 ]; fi";
    nlohmann::json a;  // reuse the execute path (no extra confirmation)
    a["command"] = cmd;
    auto r = execute(a, pump, {});
    if (r.ok && r.output == "(no output)")
        r.output = "no matches for " + util::shell_escape(pattern) + " in " + root;
    return r;
}

ToolResult ToolRunner::ask(const nlohmann::json& args) {
    if (!args.contains("question")) return {false, "missing required argument \"question\""};
    if (!args["question"].is_string()) return {false, "argument \"question\" must be a string"};
    std::string question = util::trim(util::sanitize_utf8(args["question"].get<std::string>()));
    if (question.empty()) return {false, "argument \"question\" must not be empty"};
    if (question.size() > 2000) question = util::trim(question.substr(0, 2000));

    if (!args.contains("options")) return {false, "missing required argument \"options\""};
    if (!args["options"].is_array()) return {false, "argument \"options\" must be an array of strings"};
    if (args["options"].empty()) return {false, "argument \"options\" must not be empty"};
    if (args["options"].size() > 10)
        return {false, "argument \"options\" must have at most 10 items"};
    std::vector<std::string> options;
    for (const auto& o : args["options"]) {
        if (!o.is_string()) return {false, "argument \"options\" must be an array of strings"};
        std::string s = util::trim(util::sanitize_utf8(o.get<std::string>()));
        if (s.empty()) return {false, "argument \"options\" must not contain empty strings"};
        if (s.size() > 500) s = util::trim(s.substr(0, 500));
        options.push_back(std::move(s));
    }

    if (!ask_fn_) return {false, "ask tool has no interactive handler in this context"};
    auto answer = ask_fn_(question, options);
    if (!answer) return {false, "Cancelled by user."};
    std::string a = util::trim(util::sanitize_utf8(*answer));
    if (a.empty()) return {false, "Cancelled by user."};
    return {true, a};
}
