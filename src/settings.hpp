#pragma once

// Metadata and validation for the settings editable through /settings.
// Header-only and free of terminal dependencies, like completion.hpp.

#include <string>
#include <vector>
#include "config.hpp"

namespace settings {

enum class Kind { Bool, Number, String };

struct Info {
    const char* key;
    Kind kind;
    const char* hint;
    std::vector<std::string> values;  // finite set offered by tab completion
};

inline const char* bool_string(bool b) { return b ? "true" : "false"; }

// Single source of truth for key names, types, hints and finite value sets.
inline const std::vector<Info>& catalog() {
    static const std::vector<Info> v = {
        {"ollama_url",           Kind::String, "Ollama base URL", {}},
        {"model",                Kind::String, "model name (see /model)", {}},
        {"auto_approve_tools",   Kind::Bool,   "skip confirmation for destructive tools", {"true", "false"}},
        {"allow_path_escape",    Kind::Bool,   "let tools access paths outside the working directory", {"true", "false"}},
        {"markdown",             Kind::Bool,   "render messages as Markdown", {"true", "false"}},
        {"show_thinking",        Kind::Bool,   "show model reasoning; false still shows [thinking]", {"true", "false"}},
        {"max_file_bytes",       Kind::Number, "read/write size cap in bytes", {}},
        {"max_tool_output_bytes",Kind::Number, "tool output truncation cap in bytes", {}},
        {"command_timeout",      Kind::Number, "seconds for one execute call; 0 = no limit", {}},
        {"max_history_messages", Kind::Number, "recent messages sent per request; 0 disables the cap", {}},
        {"auto_compact",         Kind::Bool,   "compact at the reported context threshold", {"true", "false"}},
        {"compaction_threshold", Kind::Number, "percentage of the context window; 10..99", {}},
        {"context_limit",        Kind::Number, "override the detected window; 0 = detect from Ollama", {}},
        {"last_session",         Kind::String, "session restored on startup (managed by lumen)", {}},
    };
    return v;
}

inline const Info* find(const std::string& key) {
    for (const auto& i : catalog()) {
        if (key == i.key) return &i;
    }
    return nullptr;
}

inline bool editable(const std::string& key) { return key != "last_session"; }

inline std::vector<std::string> keys() {
    std::vector<std::string> out;
    for (const auto& i : catalog()) out.push_back(i.key);
    return out;
}

inline std::vector<std::string> values(const std::string& key) {
    const Info* i = find(key);
    return i ? i->values : std::vector<std::string>{};
}

inline std::string current_value(const Config& cfg, const std::string& key) {
    if (key == "ollama_url") return cfg.ollama_url;
    if (key == "model") return cfg.model;
    if (key == "auto_approve_tools") return bool_string(cfg.auto_approve_tools);
    if (key == "allow_path_escape") return bool_string(cfg.allow_path_escape);
    if (key == "markdown") return bool_string(cfg.markdown);
    if (key == "show_thinking") return bool_string(cfg.show_thinking);
    if (key == "max_file_bytes") return std::to_string(cfg.max_file_bytes);
    if (key == "max_tool_output_bytes") return std::to_string(cfg.max_tool_output_bytes);
    if (key == "command_timeout") return std::to_string(cfg.command_timeout);
    if (key == "max_history_messages") return std::to_string(cfg.max_history_messages);
    if (key == "auto_compact") return bool_string(cfg.auto_compact);
    if (key == "compaction_threshold") return std::to_string(cfg.compaction_threshold);
    if (key == "context_limit") return std::to_string(cfg.context_limit);
    if (key == "last_session") return cfg.last_session;
    return "";
}

inline bool parse_bool(const std::string& s, bool& out) {
    if (s == "true") { out = true; return true; }
    if (s == "false") { out = false; return true; }
    return false;
}

inline bool parse_number(const std::string& s, unsigned long long& out) {
    if (s.empty()) return false;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
    }
    try {
        out = std::stoull(s);
    } catch (...) {
        return false;
    }
    return true;
}

// Validate and apply one setting to cfg. Config::from_json() is reused so the
// existing clamping rules (e.g. compaction_threshold 10..99) stay in one place.
inline bool set(Config& cfg, const std::string& key,
                const std::string& value, std::string* err) {
    const Info* info = find(key);
    if (!info) {
        if (err) *err = "Unknown setting: " + key;
        return false;
    }
    if (!editable(key)) {
        if (err) *err = "Setting is read-only: " + key;
        return false;
    }
    nlohmann::json j = cfg.to_json();
    if (info->kind == Kind::Bool) {
        bool b = false;
        if (!parse_bool(value, b)) {
            if (err) *err = "Expected true or false for " + key;
            return false;
        }
        j[key] = b;
    } else if (info->kind == Kind::Number) {
        unsigned long long n = 0;
        if (!parse_number(value, n)) {
            if (err) *err = "Expected a non-negative integer for " + key;
            return false;
        }
        j[key] = n;
    } else {
        if (value.empty()) {
            if (err) *err = "Expected a value for " + key;
            return false;
        }
        j[key] = value;
    }
    cfg.from_json(j);
    return true;
}

}  // namespace settings
