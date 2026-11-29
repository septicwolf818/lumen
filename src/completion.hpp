#pragma once

// Slash-command completion.
// Pure, header-only logic so it can be unit tested without a TTY.

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>
#include "settings.hpp"

namespace completion {

// Every command name accepted by Agent::handle_command (including aliases).
inline const std::vector<std::string>& command_names() {
    static const std::vector<std::string> names = {
        "/help", "/?",
        "/quit", "/exit",
        "/model",
        "/session",
        "/cd",
        "/pwd",
        "/clear",
        "/compact",
        "/tools",
        "/config",
        "/settings",
        "/reload",
    };
    return names;
}

// Subcommands accepted after /session
inline const std::vector<std::string>& session_subcommands() {
    static const std::vector<std::string> subs = {
        "new", "list", "load", "delete", "rename",
    };
    return subs;
}

struct Target {
    bool valid = false;                 // completion applies at the cursor
    size_t start = 0;                   // token start offset in input
    size_t end = 0;                     // token end offset (exclusive)
    std::vector<std::string> matches;   // candidates (may be empty -> no match)
};

namespace detail {

inline bool ieq(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x = static_cast<char>(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = static_cast<char>(y - 'A' + 'a');
        if (x != y) return false;
    }
    return true;
}

inline bool iprefix(const std::string& word, const std::string& candidate) {
    if (word.size() > candidate.size()) return false;
    for (size_t i = 0; i < word.size(); ++i) {
        char x = word[i], y = candidate[i];
        if (x >= 'A' && x <= 'Z') x = static_cast<char>(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = static_cast<char>(y - 'A' + 'a');
        if (x != y) return false;
    }
    return true;
}

inline std::vector<std::string> filter(const std::vector<std::string>& pool,
                                       const std::string& word) {
    std::vector<std::string> out;
    for (const auto& c : pool) {
        if (iprefix(word, c)) out.push_back(c);
    }
    return out;
}

}  // namespace detail

// A cycle may continue only if the input still exactly matches the text last
// produced by completion. This prevents manually typing an old candidate from
// reusing stale matches, while allowing a selected directory to have no
// completions of its own.
inline bool continues_cycle(const std::string& input, size_t start,
                            size_t expected_start, const std::string& context,
                            const std::string& expected_context,
                            const std::string& previous_input,
                            const std::string& word,
                            const std::string& token,
                            const std::vector<std::string>& matches) {
    return input == previous_input && start == expected_start &&
           context == expected_context && start <= input.size() &&
           input.compare(0, start, context) == 0 &&
           (word == token ||
            std::find(matches.begin(), matches.end(), word) != matches.end());
}

// Candidates for a path argument. Returns full replacement tokens; directories
// keep a trailing '/'. "~/..." resolves via $HOME but stays as typed; hidden
// entries appear only when the word starts with '.'. With directories_only,
// files are omitted entirely (used by /cd, which accepts directories only).
inline std::vector<std::string> path_candidates(const std::string& word,
                                                bool directories_only = false) {
    namespace fs = std::filesystem;
    std::vector<std::string> out;
    if (word == "~") {
        out.push_back("~/");
        return out;
    }

    // Split into the directory prefix as typed and the name being completed.
    std::string dir, name;
    size_t slash = word.rfind('/');
    if (slash == std::string::npos) {
        name = word;  // relative to the working directory
    } else {
        dir = word.substr(0, slash + 1);
        name = word.substr(slash + 1);
    }

    std::string list_dir = dir;
    if (dir.rfind("~/", 0) == 0) {
        const char* home = std::getenv("HOME");
        if (!home || !*home) return out;
        list_dir = std::string(home) + dir.substr(1);
    }

    // An empty argument means "complete from the current directory". Always
    // offer . and .. as well, so /cd <Tab> can start even where there are no
    // child directories (and hidden entries do not hide the parent).
    if (name.empty() && dir.empty()) {
        out.push_back("./");
        out.push_back("../");
    }

    std::error_code ec;
    fs::directory_iterator it(list_dir.empty() ? fs::path(".") : fs::path(list_dir),
                              fs::directory_options::skip_permission_denied, ec);
    if (ec) return out;
    for (; !ec && it != fs::directory_iterator(); it.increment(ec)) {
        const std::string fname = it->path().filename().string();
        if (fname.empty()) continue;
        if (fname[0] == '.' && (name.empty() || name[0] != '.')) continue;
        if (fname.compare(0, name.size(), name) != 0) continue;
        std::error_code tec;
        bool is_dir = fs::is_directory(it->path(), tec);  // follows symlinks
        if (directories_only && !is_dir) continue;
        out.push_back(dir + fname + (is_dir ? "/" : ""));
    }
    std::sort(out.begin(), out.end());
    return out;
}

// Find the token at `cursor` and its candidates, if completable. Positions:
// first token (when input starts with '/'), second token of "/session",
// "/cd" or "/settings", the name argument of "/session load|delete|rename",
// and the value argument of "/settings KEY". `sessions` supplies candidates
// for the session-name case.
inline Target analyze(const std::string& input, size_t cursor,
                      const std::vector<std::string>& sessions = {}) {
    Target t;
    if (input.empty() || input[0] != '/') return t;
    if (cursor > input.size()) cursor = input.size();

    // /cd treats the entire remainder as one path (including spaces), unlike
    // the other slash commands whose arguments are whitespace-separated.
    // Complete only at the end of that remainder; replacing a prefix in the
    // middle of a path containing spaces would otherwise lose its suffix.
    size_t command_end = input.find(' ');
    if (command_end != std::string::npos &&
        detail::ieq(input.substr(0, command_end), "/cd")) {
        size_t path_start = command_end;
        while (path_start < input.size() && input[path_start] == ' ')
            ++path_start;
        if (cursor != input.size()) return t;
        t.valid = true;
        t.start = path_start;
        t.end = input.size();
        t.matches = path_candidates(input.substr(path_start), true);
        return t;
    }

    // Collect tokens (offsets) separated by single spaces.
    struct Tok { size_t start; size_t end; };
    std::vector<Tok> toks;
    size_t i = 0;
    while (i < input.size()) {
        while (i < input.size() && input[i] == ' ') ++i;
        if (i >= input.size()) break;
        size_t s = i;
        while (i < input.size() && input[i] != ' ') ++i;
        toks.push_back({s, i});
    }
    if (toks.empty()) return t;

    // Token the cursor sits in (cursor at a token end belongs to that token).
    int idx = -1;
    for (size_t k = 0; k < toks.size(); ++k) {
        if (cursor >= toks[k].start && cursor <= toks[k].end) {
            idx = static_cast<int>(k);
            break;
        }
    }
    if (idx < 0) {
        // Cursor past the last token on whitespace: an empty token, so that
        // e.g. "/session <Tab>" offers every subcommand.
        size_t from = toks.back().end;
        bool spaces = true;
        for (size_t k = from; k < cursor; ++k) {
            if (input[k] != ' ') { spaces = false; break; }
        }
        if (!spaces) return t;
        toks.push_back({cursor, cursor});
        idx = static_cast<int>(toks.size()) - 1;
    }

    const Tok& tok = toks[static_cast<size_t>(idx)];
    std::string word = input.substr(tok.start, tok.end - tok.start);
    t.start = tok.start;
    t.end = tok.end;

    if (idx == 0) {
        t.valid = true;
        t.matches = detail::filter(command_names(), word);
        return t;
    }
    if (idx == 1) {
        std::string first = input.substr(toks[0].start, toks[0].end - toks[0].start);
        if (detail::ieq(first, "/session")) {
            t.valid = true;
            t.matches = detail::filter(session_subcommands(), word);
            return t;
        }
        if (detail::ieq(first, "/cd")) {
            t.valid = true;
            // /cd only accepts directories, so never offer file paths.
            t.matches = path_candidates(word, true);
            return t;
        }
        if (detail::ieq(first, "/settings")) {
            t.valid = true;
            t.matches = detail::filter(settings::keys(), word);
            return t;
        }
    }
    if (idx == 2) {
        std::string first = input.substr(toks[0].start, toks[0].end - toks[0].start);
        std::string second = input.substr(toks[1].start, toks[1].end - toks[1].start);
        if (detail::ieq(first, "/settings")) {
            // Only keys with a finite value set can be completed (bools).
            for (auto& c : second)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            auto vals = settings::values(second);
            if (!vals.empty()) {
                t.valid = true;
                t.matches = detail::filter(vals, word);
            }
            return t;
        }
        if (detail::ieq(first, "/session") &&
            (detail::ieq(second, "load") || detail::ieq(second, "delete") ||
             detail::ieq(second, "rename"))) {
            t.valid = true;
            t.matches = detail::filter(sessions, word);
            return t;
        }
    }
    return t;  // valid = false: not a completable position
}

inline std::string common_prefix(const std::vector<std::string>& v) {
    if (v.empty()) return "";
    std::string p = v[0];
    for (size_t i = 1; i < v.size(); ++i) {
        size_t n = 0;
        while (n < p.size() && n < v[i].size() && p[n] == v[i][n]) ++n;
        p.resize(n);
        if (p.empty()) break;
    }
    // Candidate names may be UTF-8. Keep the common prefix on a complete
    // character boundary before it is used as an input cursor byte offset.
    size_t i = 0, valid_end = 0;
    while (i < p.size()) {
        unsigned char c = static_cast<unsigned char>(p[i]);
        size_t len = c < 0x80 ? 1 :
                     (c >= 0xC2 && c <= 0xDF) ? 2 :
                     (c >= 0xE0 && c <= 0xEF) ? 3 :
                     (c >= 0xF0 && c <= 0xF4) ? 4 : 1;
        if (i + len > p.size()) break;
        bool continuations = true;
        for (size_t j = 1; j < len; ++j)
            if ((static_cast<unsigned char>(p[i + j]) & 0xC0) != 0x80)
                continuations = false;
        if (!continuations) break;
        i += len;
        valid_end = i;
    }
    p.resize(valid_end);
    return p;
}

}  // namespace completion
