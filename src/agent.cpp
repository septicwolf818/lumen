#include "agent.hpp"
#include "settings.hpp"
#include "util.hpp"
#include <sstream>
#include <algorithm>
#include <cstring>
#include <limits>
#include <unistd.h>

namespace {
// Marker stored with a compaction summary so replay can render it distinctly.
constexpr const char* kSummaryTag = "[conversation summary]";
// Shown instead of the reasoning text when show_thinking is disabled.
constexpr const char* kThinkingIndicator = "[thinking]";

// RAII working indicator (spinner); nested frames are depth-counted.
struct WorkingGuard {
    UI& ui;
    explicit WorkingGuard(UI& u) : ui(u) { ui.set_working(true); }
    ~WorkingGuard() { ui.set_working(false); }
};

// FIFO join of a drained batch of queued messages into one user turn.
std::string join_batch(const std::vector<std::string>& msgs) {
    std::string out;
    for (const auto& m : msgs) {
        if (!out.empty()) out += "\n\n";
        out += m;
    }
    return out;
}

// Role labels for prompts (compaction summary, title generation).
const char* role_name(Role r) {
    switch (r) {
        case Role::User: return "User";
        case Role::Assistant: return "Assistant";
        case Role::Tool: return "Tool";
        default: return "System";
    }
}

// Conversation as plain text for a prompt. include_tools=false drops tool
// results and the tool_calls JSON - titles only need user/assistant text.
std::string transcript(const std::vector<Message>& msgs, size_t max_msgs,
                       size_t per_msg, bool include_tools) {
    std::ostringstream out;
    size_t shown = 0;
    for (const auto& m : msgs) {
        if (m.role == Role::System) continue;
        if (!include_tools && m.role == Role::Tool) continue;
        if (shown >= max_msgs) break;
        ++shown;
        std::string c = m.content;
        if (c.size() > per_msg) c = c.substr(0, per_msg) + "\n[...truncated]";
        out << role_name(m.role) << ": " << c << "\n";
        if (include_tools && m.tool_calls.is_array() && !m.tool_calls.empty()) {
            std::string tc = m.tool_calls.dump();  // never throws: stored sanitized
            out << "Assistant tool calls: " << tc << "\n";
        }
    }
    return out.str();
}

// Compact only the conversational exchange, not raw tool output or serialized
// tool-call JSON. Bound the total transcript by the context budget rather than
// imposing the same arbitrary per-message truncation on every message.
std::string compaction_transcript(const std::vector<Message>& msgs,
                                 size_t max_bytes) {
    std::vector<std::string> entries;
    for (const auto& m : msgs) {
        if (m.role == Role::System) continue;
        if (m.role != Role::User && m.role != Role::Assistant) continue;

        std::string entry = std::string(m.role == Role::User ? "User: " : "Agent: ");
        entry += m.content;
        if (m.content.empty() && m.role == Role::Assistant &&
            m.tool_calls.is_array() && !m.tool_calls.empty()) {
            entry += "[called ";
            bool first = true;
            for (const auto& call : m.tool_calls) {
                if (!call.contains("function") || !call["function"].is_object() ||
                    !call["function"].contains("name") ||
                    !call["function"]["name"].is_string())
                    continue;
                if (!first) entry += ", ";
                entry += call["function"]["name"].get<std::string>();
                first = false;
            }
            entry += " tools]";
        }
        entry += "\n";
        entries.push_back(std::move(entry));
    }

    size_t total = 0;
    for (const auto& entry : entries) total += entry.size();
    if (total <= max_bytes) {
        std::string out;
        out.reserve(total);
        for (const auto& entry : entries) out += entry;
        return out;
    }

    // Keep the opening objective and as much of the newest discussion as fits.
    // This leaves a useful beginning-to-end handoff without allowing a long
    // tool-driven session to exceed the model's context window.
    std::string omitted = "[earlier conversation omitted to fit context]\n";
    if (omitted.size() > max_bytes) omitted.resize(max_bytes);
    std::vector<bool> keep(entries.size(), false);
    size_t used = std::min(max_bytes, omitted.size());
    if (!entries.empty() && entries[0].size() <= max_bytes - used) {
        keep[0] = true;
        used += entries[0].size();
    }
    for (size_t i = entries.size(); i > 1; --i) {
        size_t idx = i - 1;
        if (keep[idx]) continue;
        if (entries[idx].size() <= max_bytes - std::min(max_bytes, used)) {
            keep[idx] = true;
            used += entries[idx].size();
            continue;
        }
        size_t room = max_bytes - std::min(max_bytes, used);
        if (room > omitted.size() + 16) {
            entries[idx] = util::truncate(
                entries[idx], room, "\n[message truncated]\n");
            keep[idx] = true;
            used += entries[idx].size();
        }
        break;
    }

    std::string out;
    out.reserve(std::min(max_bytes, used));
    bool inserted_omission = false;
    for (size_t i = 0; i < entries.size(); ++i) {
        if (!keep[i]) {
            if (i > 0 && !inserted_omission) {
                out += omitted;
                inserted_omission = true;
            }
            continue;
        }
        out += entries[i];
    }
    return out;
}

// Names the app assigns itself ("default" / session-<hex>); anything else came
// from the user or title generation and must never be regenerated over.
bool auto_named(const std::string& n) {
    return n.empty() || n == "default" || n.rfind("session-", 0) == 0;
}
}  // namespace

Agent::Agent(Terminal& term, UI& ui, InputReader& input)
    : term_(term), ui_(ui), input_(input) {
    cfg_.load();
    ollama_ = std::make_unique<OllamaClient>(cfg_.ollama_url);
    char cwd[4096];
    std::string cwd_str = getcwd(cwd, sizeof(cwd)) ? cwd : ".";
    tools_ = std::make_unique<ToolRunner>(cfg_, cwd_str);
    tools_->set_ask_fn([this](const std::string& question,
                              const std::vector<std::string>& options)
                           -> std::optional<std::string> {
        return ui_.ask_question(input_, question, options);
    });
}

std::string Agent::system_prompt() const {
    return
        "You are a coding assistant running in a minimal Linux terminal agent.\n"
        "You can use tools to read/write files, list directories, search, and execute shell commands.\n"
        "Use the ask tool when you need clarification, a decision, or input before continuing: "
        "provide a concise question and 2-4 short options.\n"
        "Working directory: " + tools_->cwd() + "\n"
        "Prefer small, focused tool calls. After tools return, explain results clearly.\n"
        "When editing code, use edit_file with exact old_text matches when possible.\n"
        "Do not invent file contents; read them first.";
}

// The system prompt names the working directory, so a cd has to rewrite the
// stored copy: left stale, the model keeps prefixing paths with the old
// directory and the tools reject them as escapes. Only the one line is
// replaced, so a session prompt shaped by an older build stays intact.
void Agent::refresh_cwd_prompt() {
    if (session_.messages.empty() || session_.messages[0].role != Role::System) return;
    const std::string key = "Working directory: ";
    std::string& s = session_.messages[0].content;
    size_t at = s.find(key);
    if (at == std::string::npos) return;  // unexpected shape; leave it alone
    size_t eol = s.find('\n', at);
    if (eol == std::string::npos) return;
    s.replace(at, eol - at + 1, key + tools_->cwd() + "\n");
}

void Agent::init_session() {
    if (!cfg_.last_session.empty()) {
        auto s = Session::load(cfg_.last_session);
        if (s) {
            session_ = *s;
            if (!session_.model.empty()) cfg_.model = session_.model;
            if (!session_.cwd.empty()) {
                // Claim the stored cwd only if it still exists.
                if (chdir(session_.cwd.c_str()) == 0) {
                    tools_->set_cwd(session_.cwd);
                } else {
                    ui_.message("Session cwd is gone, keeping " + tools_->cwd(),
                                STYLE_YELLOW);
                }
            }
            refresh_cwd_prompt();  // prompt must name the cwd actually in use
            for (const auto& m : session_.messages) replay_message(m);
            update_status();
            maybe_generate_title();  // auto-named sessions get an AI title
            return;
        }
    }
    new_session("default");
}

void Agent::update_status() {
    refresh_ctx_limit();
    ui_.set_status(cfg_.model, session_.name, tools_->cwd());
    update_ctx_display();
}

void Agent::refresh_ctx_limit() {
    if (ctx_model_ != cfg_.model) {
        ctx_model_ = cfg_.model;
        ctx_limit_ = 0;
        ctx_used_ = -1;  // counts belong to the previous model
        ctx_usage_matches_session_ = false;
    }
    if (ctx_limit_ > 0 || cfg_.model.empty()) return;
    if (cfg_.context_limit > 0) {
        ctx_limit_ = static_cast<int>(cfg_.context_limit);
        return;
    }
    ctx_limit_ = ollama_->context_length(cfg_.model);
}

void Agent::reset_ctx_tracking() {
    ctx_model_.clear();
    ctx_limit_ = 0;
    ctx_used_ = -1;
    ctx_usage_matches_session_ = false;
    ctx_measurement_required_ = false;
}

void Agent::update_ctx_display() {
    // Never estimate token usage from message bytes or characters.
    std::string s = ctx_used_ >= 0
                        ? util::fmt_tokens(static_cast<size_t>(ctx_used_))
                        : "?";
    if (ctx_limit_ > 0) {
        s += "/" + util::fmt_tokens(static_cast<size_t>(ctx_limit_));
        if (ctx_used_ >= 0)
            s += " (" + std::to_string(ctx_used_ * 100 / ctx_limit_) + "%)";
    }
    ui_.set_context(s);
}

bool Agent::measure_ctx_usage() {
    OllamaUsage usage;
    std::string err;
    if (!ollama_->measure_context(cfg_.model, build_messages(), tool_definitions(),
                                  &usage, &err) ||
        usage.prompt_eval < 0) {
        ctx_used_ = -1;
        ctx_usage_matches_session_ = false;
        ctx_measurement_required_ = true;
        update_ctx_display();
        ui_.message("[ctx] exact usage unavailable" +
                    (err.empty() ? std::string() : ": " + err), STYLE_YELLOW);
        ui_.redraw();
        return false;
    }

    refresh_ctx_limit();
    ctx_used_ = usage.prompt_eval;  // the probe's one generated token is discarded
    ctx_usage_matches_session_ = true;
    ctx_measurement_required_ = false;
    update_ctx_display();
    ui_.redraw();
    return true;
}

void Agent::new_session(const std::string& name) {
    session_ = Session{};
    session_.id = Session::make_id();
    std::string requested_name = name.empty() ? "session-" + session_.id.substr(2, 6) : name;
    session_.name = Session::unique_title(requested_name, "");
    title_attempted_ = false;
    session_.model = cfg_.model;
    session_.created = util::now_iso8601();
    session_.modified = session_.created;
    session_.cwd = tools_->cwd();
    session_.messages.clear();
    Message sys;
    sys.role = Role::System;
    sys.content = system_prompt();
    session_.messages.push_back(sys);
    ui_.clear_conversation();
    ui_.append("New session: " + session_.name, STYLE_BOLD);
    if (session_.name != requested_name)
        ui_.message("That session name already exists; using " + session_.name, STYLE_YELLOW);
    ui_.append("");
    cfg_.last_session = session_.name;
    cfg_.save();
    update_status();
}

bool Agent::save_session(bool notify) {
    session_.model = cfg_.model;
    session_.modified = util::now_iso8601();
    session_.cwd = tools_->cwd();
    if (session_.save()) {
        cfg_.last_session = session_.name;
        cfg_.save();
        if (notify) ui_.message("Session saved: " + session_.name);
        return true;
    }
    ui_.message("Failed to save session", STYLE_RED);
    return false;
}

std::function<bool()> Agent::abort_watcher() {
    return [this]() -> bool {
        if (Terminal::got_sigterm.load()) return true;
        if (Terminal::got_sigint.load()) {
            abort_gen_ = true;
            Terminal::got_sigint.store(false);
        }
        pump_input();  // keep the input line alive while generating
        return abort_gen_.load();
    };
}

bool Agent::rename_session(const std::string& new_name) {
    if (new_name.empty() || new_name == session_.name) return false;
    std::string old_name = session_.name;
    std::string old_stem = Session::sanitize_filename(old_name);
    if (Session::unique_title(new_name, old_stem) != new_name) {
        ui_.message("A session with that name already exists", STYLE_YELLOW);
        return false;
    }
    session_.name = new_name;
    if (save_session(false)) {
        if (Session::sanitize_filename(old_name) !=
            Session::sanitize_filename(new_name)) {
            Session::remove(old_name);
        }
        update_status();
        return true;
    }
    session_.name = old_name;  // keep the old identity on failure
    return false;
}

namespace {

// Caps on the <conversation> context fed to title generation.
constexpr size_t kTitleMaxMessages = 8;
constexpr size_t kTitleMaxMsgChars = 300;

}  // namespace

void Agent::maybe_generate_title() {
    if (title_attempted_) return;
    if (!auto_named(session_.name)) return;
    if (cfg_.model.empty()) return;
    if (Terminal::got_sigterm.load()) return;
    bool has_ctx = false;
    for (const auto& m : session_.messages) {
        if (m.role != Role::System) { has_ctx = true; break; }
    }
    if (!has_ctx) return;
    title_attempted_ = true;

    std::ostringstream prompt;
    prompt << "Name this terminal chat session.\n"
           << "Reply with exactly one title and nothing else: 2 to 5 lowercase "
              "words made of letters and digits, separated by single hyphens. "
              "No quotes, no punctuation, no explanation.\n"
              "Example: debugging-application\n\n"
           << "<conversation>\n"
           << transcript(session_.messages, kTitleMaxMessages, kTitleMaxMsgChars, false)
           << "</conversation>\n";

    WorkingGuard work(ui_);
    ui_.append("", STYLE_DIM);
    ui_.append("[title] naming session from conversation...", STYLE_DIM);
    ui_.redraw();

    abort_gen_ = false;
    cancel_all_ = false;
    Terminal::got_sigint.store(false);
    Terminal::sigint_count.store(0);
    auto should_abort = abort_watcher();

    // Runs after the turn, so the flags it consumes cannot affect a response
    // in flight; aborting only cancels the naming, never clears the flow.
    std::vector<nlohmann::json> msgs = {
        {{"role", "user"}, {"content", prompt.str()}}};
    nlohmann::json final_msg;
    std::string err;
    bool ok = ollama_->chat_stream(cfg_.model, msgs, nlohmann::json::array(),
                                   nullptr, nullptr, nullptr, should_abort,
                                   &err, &final_msg);
    if (abort_gen_) {  // stay runnable whatever the naming outcome
        abort_gen_ = false;
        cancel_all_ = false;
    }
    ui_.append("");

    if (err == "interrupted") {
        cancel_all_ = false;
        ui_.message("[title] cancelled", STYLE_YELLOW);
        ui_.redraw();
        return;
    }
    if (!ok) {
        ui_.message("[title] failed: " + err, STYLE_YELLOW);
        ui_.redraw();
        return;
    }
    std::string raw =
        final_msg.contains("content") && final_msg["content"].is_string()
            ? final_msg["content"].get<std::string>()
            : "";
    std::string slug = Session::slugify(util::trim(raw));
    if (slug.empty()) {
        ui_.message("[title] model returned no usable title", STYLE_YELLOW);
        ui_.redraw();
        return;
    }
    std::string target =
        Session::unique_title(slug, Session::sanitize_filename(session_.name));
    if (target == session_.name) {
        ui_.redraw();
        return;
    }
    if (rename_session(target)) {
        ui_.message("Session title: " + session_.name);
    } else {
        ui_.message("[title] failed to save session", STYLE_RED);
    }
    ui_.redraw();
}

void Agent::load_session(const std::string& name) {
    auto s = Session::load(name);
    if (!s) {
        ui_.message("Session not found: " + name, STYLE_RED);
        return;
    }
    session_ = *s;
    title_attempted_ = false;
    if (!session_.model.empty()) cfg_.model = session_.model;
    if (!session_.cwd.empty()) {
        if (chdir(session_.cwd.c_str()) == 0) {
            tools_->set_cwd(session_.cwd);
        } else {
            ui_.message("Session cwd is gone, keeping " + tools_->cwd(), STYLE_YELLOW);
        }
    }
    refresh_cwd_prompt();  // a session stored with a different cwd must not keep it
    save_session(false);
    cfg_.last_session = session_.name;
    cfg_.save();
    ui_.clear_conversation();
    ui_.append("Loaded session: " + session_.name, STYLE_BOLD);
    for (const auto& m : session_.messages) replay_message(m);
    ui_.append("");
    update_status();
    maybe_generate_title();  // auto-named sessions get an AI title
}

namespace {

// Shared by the live tool loop and replay so params render identically.
constexpr size_t kToolArgPreview = 120;
constexpr size_t kToolResultPreview = 2000;

std::vector<std::string> tool_arg_lines(const nlohmann::json& tc) {
    std::vector<std::string> lines;
    if (!tc.is_object() || !tc.contains("function")) return lines;
    const auto& fn = tc["function"];
    if (!fn.contains("arguments")) return lines;
    nlohmann::json args = nlohmann::json::object();
    if (fn["arguments"].is_string()) {
        try {
            args = nlohmann::json::parse(fn["arguments"].get<std::string>());
        } catch (...) {
            return lines;
        }
    } else if (fn["arguments"].is_object()) {
        args = fn["arguments"];
    } else {
        return lines;
    }
    for (auto it = args.begin(); it != args.end(); ++it) {
        std::string v = it.value().is_string() ? it.value().get<std::string>()
                                               : it.value().dump();
        if (v.size() > kToolArgPreview) v = v.substr(0, kToolArgPreview) + "...";
        lines.push_back("  " + it.key() + ": " + v);
    }
    return lines;
}

}  // namespace

// Draw one stored message as on startup / load, including tool calls/results.
void Agent::replay_message(const Message& m) {
    if (m.role == Role::System) return;
    if (m.role == Role::User) {
        if (m.content.rfind(kSummaryTag, 0) == 0) {
            ui_.append("[conversation summary]", 1);  // own block, not a prompt
            std::string rest = util::trim(m.content.substr(std::strlen(kSummaryTag)));
            if (!rest.empty()) ui_.append(rest);
            ui_.append("");
        } else {
            ui_.append("You:", STYLE_BOLD);
            if (cfg_.markdown) ui_.append_markdown(m.content);
            else ui_.append(m.content);
            ui_.append("");
        }
    } else if (m.role == Role::Assistant) {
        ui_.append("Agent:", STYLE_BOLD | STYLE_CYAN);
        bool has_content = !m.content.empty();
        bool has_tools = m.tool_calls.is_array() && !m.tool_calls.empty();
        bool has_thinking = !m.thinking.empty();
        if (has_thinking) {
            if (cfg_.show_thinking) ui_.append_thinking(m.thinking);
            else ui_.append(kThinkingIndicator, STYLE_DIM);
            if (has_content || has_tools) ui_.append("");
        }
        if (has_content) {
            if (cfg_.markdown) ui_.append_markdown(m.content);
            else ui_.append(m.content);
        }
        if (has_tools) {
            // Mirror the live layout so the following [result] attaches the
            // same way it does while generating.
            if (has_content || !has_thinking) ui_.append("");
            for (const auto& tc : m.tool_calls) {
                std::string name = "tool";
                if (tc.contains("function") && tc["function"].is_object() &&
                    tc["function"].contains("name") &&
                    tc["function"]["name"].is_string())
                    name = tc["function"]["name"].get<std::string>();
                ui_.append("[tool] " + name, STYLE_YELLOW);
                for (const auto& l : tool_arg_lines(tc)) ui_.append(l);
            }
        } else {
            ui_.append("");
        }
    } else if (m.role == Role::Tool) {
        ui_.append("[result]", 1);
        std::string c = m.content;
        if (c.size() > kToolResultPreview)
            c = c.substr(0, kToolResultPreview) + "\n[truncated]";
        ui_.append(c, c.rfind("ERROR:", 0) == 0 ? STYLE_RED : STYLE_NORMAL);
        ui_.append("");
    }
}

std::vector<nlohmann::json> Agent::build_messages() const {
    std::vector<nlohmann::json> out;
    size_t system_index = session_.messages.size();
    for (size_t i = 0; i < session_.messages.size(); ++i) {
        if (session_.messages[i].role == Role::System) {
            system_index = i;
            break;
        }
    }

    // The system prompt is not conversation history. Keep it, then send only
    // the most recent configured number of conversation messages. If a window
    // starts in the middle of a tool-result run, drop those orphaned results.
    size_t start = 0;
    const size_t cap = cfg_.max_history_messages;
    size_t conversation_count = session_.messages.size() -
                                (system_index < session_.messages.size() ? 1 : 0);
    if (cap < conversation_count) {
        start = session_.messages.size() - cap;
        if (system_index < start) start = std::max(start, system_index + 1);
        while (start < session_.messages.size() &&
               session_.messages[start].role == Role::Tool) ++start;
    }

    if (system_index < session_.messages.size()) {
        auto j = session_.messages[system_index].to_json();
        j.erase("thinking");
        out.push_back(std::move(j));
    }
    for (size_t i = start; i < session_.messages.size(); ++i) {
        const auto& m = session_.messages[i];
        if (m.role == Role::System) continue;
        auto j = m.to_json();
        j.erase("thinking");  // display-only; resent thinking only bloats context
        out.push_back(std::move(j));
    }
    return out;
}

void Agent::show_help() {
    ui_.append("Commands:", STYLE_BOLD);
    ui_.append("/help                             Show this help");
    ui_.append("/model [NAME]                     List or select model");
    ui_.append("/session                          Show current session");
    ui_.append("/session new [NAME]               New session");
    ui_.append("/session list                     List sessions");
    ui_.append("/session load [NAME]              Load session");
    ui_.append("/session rename [NAME] [NEWNAME]  Rename");
    ui_.append("/session delete [NAME]            Delete (not the active session)");
    ui_.append("/cd [PATH]                        Change directory");
    ui_.append("/pwd                              Print directory");
    ui_.append("/clear                            Clear display");
    ui_.append("/compact                          Compact conversation");
    ui_.append("/tools                            List tools");
    ui_.append("/config                           Show config");
    ui_.append("/settings [KEY [VALUE]]           Show or change config settings");
    ui_.append("/quit                             Exit");
    ui_.append("");
    ui_.append("Keys: Ctrl-C interrupt, Ctrl-L model, Ctrl-N new, Ctrl-S save, Ctrl-Q quit");
    ui_.append("      PageUp/Down scroll, Up/Down history");
    ui_.append("");
}

bool Agent::select_model_interactive() {
    std::string err;
    auto models = ollama_->list_models(&err);
    if (!models) {
        ui_.message("Error: " + err, STYLE_RED);
        return false;
    }
    if (models->empty()) {
        ui_.message("No models found. Pull one with: ollama pull <name>", STYLE_RED);
        return false;
    }
    ui_.append("Available models:", STYLE_BOLD);
    for (size_t i = 0; i < models->size(); ++i) {
        ui_.append(std::to_string(i + 1) + ". " + (*models)[i].name);
    }
    ui_.append("Select number or name (empty cancels):");
    ui_.redraw();

    std::string line;
    ui_.set_input("");
    for (;;) {
        ui_.redraw();
        auto ev = input_.read(100);
        if (Terminal::got_sigterm.load()) return false;
        if (!ev) continue;
        if (ev->key == Key::Enter) {
            line = ui_.input_buf();
            break;
        }
        if (ev->key == Key::CtrlC || ev->key == Key::Escape) {
            ui_.set_input("");
            return false;
        }
        if (ev->key == Key::Char) ui_.input_insert(ev->codepoint);
        if (ev->key == Key::Backspace) ui_.input_backspace();
        if (ev->key == Key::Left) ui_.input_left();
        if (ev->key == Key::Right) ui_.input_right();
    }
    ui_.set_input("");
    line = util::trim(line);
    if (line.empty()) return false;

    try {
        size_t idx = static_cast<size_t>(std::stoul(line));
        if (idx >= 1 && idx <= models->size()) {
            cfg_.model = (*models)[idx - 1].name;
            session_.model = cfg_.model;
            cfg_.save();
            update_status();
            ui_.message("Model: " + cfg_.model);
            return true;
        }
    } catch (...) {}

    for (auto& m : *models) {
        if (m.name == line || m.name.find(line) != std::string::npos) {
            cfg_.model = m.name;
            session_.model = cfg_.model;
            cfg_.save();
            update_status();
            ui_.message("Model: " + cfg_.model);
            return true;
        }
    }
    ui_.message("Unknown model: " + line, STYLE_RED);
    return false;
}

void Agent::handle_settings(const std::vector<std::string>& tok) {
    if (tok.size() == 1) {
        ui_.append("Settings:", STYLE_BOLD);
        for (const auto& info : settings::catalog()) {
            std::string line = std::string(info.key) + " = " +
                               settings::current_value(cfg_, info.key);
            if (!settings::editable(info.key)) line += "  (read-only)";
            ui_.append(line);
        }
        ui_.append("Use /settings KEY VALUE to change a value.", STYLE_DIM);
        return;
    }

    std::string key = tok[1];
    for (auto& c : key)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const settings::Info* info = settings::find(key);
    if (!info) {
        ui_.message("Unknown setting: " + key, STYLE_RED);
        return;
    }
    if (tok.size() == 2) {
        ui_.append(key + " = " + settings::current_value(cfg_, key));
        ui_.append(info->hint, STYLE_DIM);
        if (!info->values.empty()) {
            std::string allowed;
            for (const auto& v : info->values) {
                if (!allowed.empty()) allowed += "  ";
                allowed += v;
            }
            ui_.append("Allowed: " + allowed);
        } else if (info->kind == settings::Kind::Number) {
            ui_.append("Expected: non-negative integer");
        }
        return;
    }

    std::string value;
    for (size_t i = 2; i < tok.size(); ++i) {
        if (i > 2) value += " ";
        value += tok[i];
    }
    std::string err;
    if (!settings::set(cfg_, key, value, &err)) {
        ui_.message(err, STYLE_RED);
        return;
    }
    cfg_.save();
    if (key == "markdown") ui_.set_markdown(cfg_.markdown);
    else if (key == "ollama_url") ollama_->set_base_url(cfg_.ollama_url);
    else if (key == "model") {
        session_.model = cfg_.model;
        reset_ctx_tracking();
    } else if (key == "context_limit" || key == "compaction_threshold" ||
               key == "auto_compact") {
        reset_ctx_tracking();
    }
    update_status();
    ui_.message(key + " = " + settings::current_value(cfg_, key));
}

void Agent::handle_command(const std::string& line) {
    std::vector<std::string> tok;
    {
        std::istringstream iss(line);
        std::string t;
        while (iss >> t) tok.push_back(t);
    }
    if (tok.empty()) return;
    std::string cmd = tok[0];
    for (auto& c : cmd) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

    if (cmd == "/help" || cmd == "/?") {
        show_help();
    } else if (cmd == "/quit" || cmd == "/exit") {
        running_ = false;
    } else if (cmd == "/model") {
        if (tok.size() >= 2) {
            cfg_.model = tok[1];
            session_.model = cfg_.model;
            cfg_.save();
            update_status();
            ui_.message("Model: " + cfg_.model);
        } else {
            select_model_interactive();
        }
    } else if (cmd == "/session") {
        if (tok.size() == 1) {
            ui_.append("Session: " + session_.name + " id=" + session_.id, STYLE_BOLD);
            ui_.append("Model: " + session_.model);
            ui_.append("Messages: " + std::to_string(session_.messages.size()));
            ui_.append("cwd: " + session_.cwd);
        } else if (tok[1] == "new") {
            std::string n = tok.size() >= 3 ? tok[2] : "";
            new_session(n);
        } else if (tok[1] == "list") {
            auto infos = Session::list_info();
            std::string cur = session_.name.empty() ? session_.id
                                                    : Session::sanitize_filename(session_.name);
            ui_.append("Sessions (most recent first):", STYLE_BOLD);
            if (infos.empty()) ui_.append("(none)");
            for (auto& info : infos) {
                std::string mark = (info.name == cur) ? "* " : "  ";
                std::string when = info.modified.empty() ? "          " : info.modified;
                ui_.append(mark + when + "  " + info.name);
            }
        } else if (tok[1] == "load" && tok.size() >= 3) {
            load_session(tok[2]);
        } else if (tok[1] == "delete" && tok.size() >= 3) {
            const std::string& target = tok[2];
            if (target == session_.name || target == session_.id ||
                target == Session::sanitize_filename(session_.name)) {
                ui_.message("Cannot delete the active session. Load or create another session first.",
                            STYLE_YELLOW);
            } else if (Session::remove(target)) {
                ui_.message("Deleted " + target);
            } else {
                ui_.message("Not found", STYLE_RED);
            }
        } else if (tok[1] == "rename" && tok.size() >= 4) {
            // Renames the current session only: the first argument must name
            // it, so "/session rename A B" cannot silently ignore A.
            if (tok[2] != session_.name) {
                ui_.message("Current session is '" + session_.name +
                                "' - usage: /session rename " + session_.name +
                                " NEWNAME",
                            STYLE_YELLOW);
            } else if (tok[3] == session_.name) {
                ui_.message("Session is already named " + session_.name);
            } else {
                if (rename_session(tok[3]))
                    ui_.message("Renamed to " + session_.name);
            }
        } else {
            ui_.message("Usage: /session [new|list|load|delete|rename] ...", STYLE_YELLOW);
        }
    } else if (cmd == "/cd") {
        if (tok.size() < 2) {
            ui_.message("Usage: /cd PATH", STYLE_YELLOW);
            return;
        }
        std::string path = line.substr(line.find_first_not_of(' ', 3));
        path = util::trim(path);
        auto sp = util::resolve_safe_path(tools_->cwd(), path, true);
        if (!sp || !fs::is_directory(*sp)) {
            ui_.message("Cannot cd: " + path, STYLE_RED);
            return;
        }
        if (chdir(sp->c_str()) != 0) {
            ui_.message("chdir failed", STYLE_RED);
            return;
        }
        tools_->set_cwd(sp->string());
        session_.cwd = sp->string();
        refresh_cwd_prompt();
        update_status();
        save_session(false);  // persist the new cwd even if no turn follows
        ui_.message("cwd: " + sp->string());
    } else if (cmd == "/pwd") {
        ui_.message(tools_->cwd());
    } else if (cmd == "/clear") {
        ui_.clear_conversation();
    } else if (cmd == "/compact") {
        do_compact();
    } else if (cmd == "/tools") {
        ui_.append("Tools: read_file, write_file, edit_file, list_directory, execute, search, ask", STYLE_BOLD);
        ui_.append("auto_approve_tools=" + std::string(cfg_.auto_approve_tools ? "true" : "false"));
    } else if (cmd == "/config") {
        ui_.append(cfg_.to_json().dump(2));
    } else if (cmd == "/settings") {
        handle_settings(tok);
    } else if (cmd == "/reload") {
        cfg_.load();
        session_.model = cfg_.model;
        ollama_->set_base_url(cfg_.ollama_url);
        ui_.set_markdown(cfg_.markdown);
        reset_ctx_tracking();
        update_status();
        ui_.message("Config reloaded");
    } else {
        ui_.message("Unknown command: " + cmd + " (try /help)", STYLE_RED);
    }
}

namespace {

// Replace input[start, end) with repl and put the cursor after it.
void replace_token(UI& ui, size_t start, size_t end, const std::string& repl) {
    std::string in = ui.input_buf();
    if (start > in.size()) return;
    if (end > in.size()) end = in.size();
    ui.set_input(in.substr(0, start) + repl + in.substr(end), start + repl.size());
}

}  // namespace

void Agent::reset_tab_completion() {
    tab_cycle_ = TabCycle{};
    ui_.clear_hints();
}

// Tab completion: first press extends to the longest common prefix and lists
// candidates; further presses cycle through them.
void Agent::handle_tab() {
    std::string in = ui_.input_buf();
    auto t = completion::analyze(in, ui_.cursor(), Session::list());
    if (!t.valid) {
        ui_.clear_hints();
        return;
    }
    std::string word = in.substr(t.start, t.end - t.start);

    // Keep cycling only within the same completion context. Without the
    // context check, a stale cycle from another command at the same offset
    // (e.g. "/cd " after "/settings ") would reuse the wrong candidates.
    std::string context = in.substr(0, t.start);
    if (tab_cycle_.active &&
        completion::continues_cycle(in, t.start, tab_cycle_.start, context,
                                    tab_cycle_.context, tab_cycle_.input, word,
                                    tab_cycle_.token, tab_cycle_.matches)) {
        if (tab_cycle_.started) {
            tab_cycle_.idx = (tab_cycle_.idx + 1) % tab_cycle_.matches.size();
        } else {
            tab_cycle_.started = true;
            tab_cycle_.idx = 0;
        }
        replace_token(ui_, t.start, t.end, tab_cycle_.matches[tab_cycle_.idx]);
        tab_cycle_.input = ui_.input_buf();
        if (tab_cycle_.matches.size() > 1)
            ui_.set_hints(tab_cycle_.matches, tab_cycle_.idx);
        return;
    }

    // Fresh completion.
    if (t.matches.empty()) {
        tab_cycle_ = TabCycle{};
        ui_.clear_hints();
        term_.write("\a");  // no match: bell
        return;
    }
    if (t.matches.size() == 1) {
        tab_cycle_ = TabCycle{};
        ui_.clear_hints();
        bool at_end = (t.end == in.size());
        bool opens_dir = t.matches[0].back() == '/';  // dir: no trailing space
        replace_token(ui_, t.start, t.end, t.matches[0] + (at_end && !opens_dir ? " " : ""));
        return;
    }

    std::string common = completion::common_prefix(t.matches);
    tab_cycle_.active = true;
    tab_cycle_.start = t.start;
    tab_cycle_.context = context;
    // Path candidates may share no prefix, and an empty word ("/cd ") must
    // stay empty: anchor cycling on what is actually in the input.
    tab_cycle_.token = (common.empty() || word.empty()) ? word : common;
    tab_cycle_.matches = t.matches;
    tab_cycle_.idx = 0;
    tab_cycle_.started = false;
    // With an empty word (e.g. "/cd "), keep the input untouched and just show
    // the candidates; inserting a common prefix like "." would pre-empt them.
    if (!common.empty() && !word.empty())
        replace_token(ui_, t.start, t.end, common);
    tab_cycle_.input = ui_.input_buf();

    // Replace (never append to) the hint list so old candidates do not linger.
    ui_.set_hints(t.matches, 0);
}

void Agent::do_compact(bool automatic) {
    if (cfg_.model.empty()) {
        ui_.message("Select a model first (/model)", STYLE_YELLOW);
        return;
    }
    if (session_.messages.size() <= 2) {
        ui_.message("Nothing to compact");
        return;
    }
    // Also called from a finished response in the middle of a tool round. An
    // in-flight cancellation must survive a compaction that gets interrupted.
    const bool in_turn = generating_.load();
    WorkingGuard work(ui_);

    size_t before = session_.messages.size();
    std::string tag = automatic ? "[auto-compact]" : "[compact]";
    ui_.append("");
    ui_.append(tag + " summarizing " + std::to_string(before) + " messages...", 1);
    ui_.redraw();

    // Keep room for the summary response and chat-template overhead. The
    // transcript budget is in bytes, deliberately conservative versus the
    // context limit in tokens, and adapts to the actual loaded model window.
    const size_t context = ctx_limit_ > 0 ? static_cast<size_t>(ctx_limit_) : 32768;
    const size_t reserve = std::min<size_t>(8192, std::max<size_t>(1024, context / 10));
    const std::string prompt_prefix = "Here is the conversation so far:\n\n<conversation>\n";
    std::ostringstream suffix_stream;
    suffix_stream << "</conversation>\n\n"
        << "Create a new anchored summary of the conversation history above "
           "so another coding agent can continue the work.\n\n"
        << "Output exactly the Markdown structure shown inside <template> and "
           "keep the section order unchanged. Do not include the <template> "
           "tags in your response.\n"
           "<template>\n"
           "## Objective\n"
           "- [one or two brief sentences describing what the user is trying to "
           "accomplish]\n"
           "\n"
           "## Important Details\n"
           "- [constraints/preferences, decisions and why, important "
           "facts/assumptions, exact context needed to continue, or \"(none)\"]\n"
           "\n"
           "## Work State\n"
           "### Completed\n"
           "- [finished work, verified facts, or changes made; otherwise "
           "\"(none)\"]\n"
           "\n"
           "### Active\n"
           "- [current work, partial changes, or investigation state; otherwise "
           "\"(none)\"]\n"
           "\n"
           "### Blocked\n"
           "- [blockers, failing commands, or unknowns; otherwise \"(none)\"]\n"
           "\n"
           "## Next Move\n"
           "1. [immediate concrete action, or \"(none)\"]\n"
           "2. [next action if known, or \"(none)\"]\n"
           "\n"
           "## Relevant Files\n"
           "- [file or directory path: why it matters, or \"(none)\"]\n"
           "</template>\n\n"
           "Rules:\n"
           "- Keep every section, even when empty.\n"
           "- Use terse bullets, not prose paragraphs.\n"
           "- Preserve exact file paths, symbols, commands, error strings, "
           "URLs, and identifiers when known.\n"
           "- Do not mention the summary process or that context was "
           "compacted.\n"
           "- Do not continue the conversation or answer questions from it; "
           "output only the summary.\n"
           "- Respond in the same language as the conversation.\n"
           "- If the conversation contains a previous [conversation summary], "
           "carry forward its still-relevant details.\n";
    const std::string prompt_suffix = suffix_stream.str();
    const size_t fixed_bytes = prompt_prefix.size() + prompt_suffix.size();
    const size_t transcript_budget =
        context > fixed_bytes + reserve + 1024
            ? context - fixed_bytes - reserve - 1024
            : 0;
    std::ostringstream prompt;
    prompt << prompt_prefix
           << compaction_transcript(session_.messages, transcript_budget)
           << prompt_suffix;

    // Stream the summary so the user sees what is kept; Ctrl+C-cancellable.
    // Strictly sequential: this runs only after a response has finished, never
    // alongside token streaming. Preserve the agent loop's cancel state.
    abort_gen_ = false;
    if (!in_turn) cancel_all_ = false;
    Terminal::got_sigint.store(false);
    Terminal::sigint_count.store(0);
    auto should_abort = abort_watcher();

    std::vector<nlohmann::json> msgs = {
        {{"role", "user"}, {"content", prompt.str()}}};
    nlohmann::json final_msg;
    std::string err;
    int phase = 0;  // same two-phase display as run_generation
    bool thinking_noted = false;
    std::function<void(const std::string&)> on_thinking;
    if (cfg_.show_thinking) {
        on_thinking = [this, &phase](const std::string& tok) {
            if (phase == 2) return;  // summary already started
            if (phase == 0) ui_.begin_stream(STYLE_DIM);
            phase = 1;
            ui_.stream_token(tok);
            static uint64_t last = 0;
            uint64_t now = util::steady_ms();
            if (now - last > 80) {
                ui_.redraw();
                last = now;
            }
        };
    } else {
        on_thinking = [this, &phase, &thinking_noted](const std::string&) {
            if (phase == 2) return;  // summary already started: drop late thinking
            if (thinking_noted) return;
            thinking_noted = true;
            ui_.append(kThinkingIndicator, STYLE_DIM);
            ui_.redraw();
        };
    }
    bool ok = ollama_->chat_stream(
        cfg_.model, msgs, nlohmann::json::array(),
        [this, &phase](const std::string& tok) {
            if (phase == 1) {  // thinking block open: close it, then summary
                ui_.end_stream();
                ui_.append("");
                ui_.begin_stream();
            } else if (phase == 0) {
                ui_.begin_stream();
            }
            phase = 2;
            ui_.stream_token(tok);
            static uint64_t last = 0;
            uint64_t now = util::steady_ms();
            if (now - last > 80) {
                ui_.redraw();
                last = now;
            }
        },
        on_thinking,
        nullptr, should_abort, &err, &final_msg);
    ui_.end_stream();
    ui_.append("");

    if (err == "interrupted" || abort_gen_) {
        ui_.message(tag + " cancelled - conversation unchanged", STYLE_YELLOW);
        abort_gen_ = false;
        if (!in_turn) cancel_all_ = false;  // keep Ctrl-C if we are mid-loop
        ui_.redraw();
    } else if (!ok) {
        ui_.message("Compaction failed: " + err, STYLE_RED);
        ui_.redraw();
    } else {
        std::string sum = final_msg.contains("content") && final_msg["content"].is_string()
                              ? final_msg["content"].get<std::string>()
                              : "";
        sum = util::trim(util::sanitize_utf8(sum));
        if (sum.empty()) {
            ui_.message("Compaction failed: empty summary", STYLE_RED);
            ui_.redraw();
        } else {
            Message sys;
            if (!session_.messages.empty() && session_.messages[0].role == Role::System) {
                sys = session_.messages[0];
            } else {
                sys.role = Role::System;
                sys.content = system_prompt();
            }

            std::vector<Message> kept;
            kept.push_back(sys);
            Message summary;
            summary.role = Role::User;
            summary.content = std::string(kSummaryTag) + "\n" + sum;
            kept.push_back(summary);

            size_t from = session_.messages.size() > 4 ? session_.messages.size() - 4 : 1;
            // Never start the tail on a tool result: pull back to the assistant
            // message that requested it, keeping pairs intact.
            while (from > 1 && session_.messages[from].role == Role::Tool) --from;
            for (size_t i = from; i < session_.messages.size(); ++i) {
                if (session_.messages[i].role != Role::System)
                    kept.push_back(session_.messages[i]);
            }
            // Drop a trailing tool-call-only assistant message (unfinished turn).
            while (kept.size() > 2 && kept.back().role == Role::Assistant &&
                   kept.back().tool_calls.is_array() && !kept.back().tool_calls.empty()) {
                kept.pop_back();
            }
            session_.messages = kept;

            ctx_used_ = -1;  // Ollama's counts no longer describe the new history
            ctx_usage_matches_session_ = false;
            ctx_measurement_required_ = true;
            update_ctx_display();
            ui_.message(tag + " done: " + std::to_string(before) + " -> " +
                        std::to_string(kept.size()) + " messages");
            save_session(false);
        }
    }

    ui_.redraw();
}

// Compact as soon as Ollama reports the context has reached the configured
// percentage of the window. Called after a response has finished (including
// between tool rounds), never while tokens are streaming. Only Ollama's own
// counts are used - no character-based estimation.
void Agent::maybe_auto_compact() {
    if (!cfg_.auto_compact || cfg_.model.empty()) return;
    refresh_ctx_limit();
    size_t conversation_count = 0;
    for (const auto& m : session_.messages)
        if (m.role != Role::System) ++conversation_count;
    const bool history_pressure =
        cfg_.max_history_messages > 0 &&
        conversation_count >= cfg_.max_history_messages;

    // The latest Ollama usage may not include newly appended user/tool
    // messages. Account conservatively so a large result cannot jump over the
    // threshold before the next exact measurement.
    size_t pending_bytes = 0;
    if (!ctx_usage_matches_session_) {
        for (size_t i = session_.messages.size(); i > 0;) {
            const auto& m = session_.messages[--i];
            if (m.role != Role::Tool && m.role != Role::User) break;
            pending_bytes += m.content.size() + 32;
        }
    }
    size_t effective_used = ctx_used_ >= 0
                                ? static_cast<size_t>(ctx_used_) + pending_bytes
                                : pending_bytes;
    size_t pct = ctx_limit_ > 0
                     ? effective_used * 100u / static_cast<size_t>(ctx_limit_)
                     : 0;
    const bool context_pressure =
        ctx_limit_ > 0 && effective_used > 0 &&
        pct >= cfg_.compaction_threshold;
    if (!history_pressure && !context_pressure) return;
    // Only compact if messages exist beyond the retained tail, else it would
    // replace nothing and loop every turn.
    size_t from = session_.messages.size() > 4 ? session_.messages.size() - 4 : 1;
    while (from > 1 && session_.messages[from].role == Role::Tool) --from;
    size_t droppable = 0;
    for (size_t i = 1; i < from; ++i)
        if (session_.messages[i].role != Role::System) ++droppable;
    if (droppable == 0) return;
    if (context_pressure) {
        ui_.message("[auto-compact] context " +
                    util::fmt_tokens(effective_used) + "/" +
                    util::fmt_tokens(static_cast<size_t>(ctx_limit_)) + " (" +
                    std::to_string(pct) + "%) >= threshold " +
                    std::to_string(cfg_.compaction_threshold) + "%");
    } else {
        ui_.message("[auto-compact] preserving history before the " +
                    std::to_string(cfg_.max_history_messages) +
                    "-message request limit");
    }
    do_compact(true);
}

void Agent::run_turn(const std::string& text) {
    if (text.empty()) return;
    if (cfg_.model.empty()) {
        ui_.message("No model selected. Use /model", STYLE_YELLOW);
        // The caller may have popped this text off the queue already, so say
        // it was dropped instead of letting it vanish without a trace.
        if (!select_model_interactive() || cfg_.model.empty()) {
            ui_.message("Message not sent: no model selected", STYLE_YELLOW);
            return;
        }
    }
    cancel_all_ = false;

    // Compact known pressure before adding the next user message. If the last
    // exact measurement failed, wait until we can measure the full next prompt.
    if (!ctx_measurement_required_) maybe_auto_compact();
    if (!running_ || Terminal::got_sigterm.load()) return;  // e.g. /quit

    Message user;
    user.role = Role::User;
    user.content = text;
    session_.messages.push_back(user);
    ctx_usage_matches_session_ = false;

    ui_.append("You:", STYLE_BOLD);
    if (cfg_.markdown) ui_.append_markdown(text);
    else ui_.append(text);
    ui_.append("");
    if (ctx_measurement_required_) {
        if (!measure_ctx_usage()) {
            save_session(false);
            ui_.message("Message not sent: unable to verify context usage", STYLE_YELLOW);
            ui_.redraw();
            return;
        }
    }
    // Include a potentially large new prompt in the preflight pressure check.
    maybe_auto_compact();
    if (ctx_measurement_required_ && !measure_ctx_usage()) {
        save_session(false);
        ui_.message("Message not sent: unable to verify context usage", STYLE_YELLOW);
        ui_.redraw();
        return;
    }
    ui_.append("Agent:", STYLE_BOLD | STYLE_CYAN);
    ui_.redraw();
    save_session(false);  // keep the user message even if we crash mid-response

    run_generation();
}

void Agent::handle_prompt(const std::string& text) {
    if (text.empty()) return;
    run_turn(text);
    flush_queue();
    // Title only after the batch/queue is done: it must never interrupt a
    // still-running AI loop.
    if (running_ && !generating_) maybe_generate_title();
}

// Send queued input FIFO, batching consecutive plain messages into one combined
// turn; a queued slash command runs at its position, flushing any batch before
// it. Messages and commands share this one lane so they keep the order they were
// typed in. A slash command cancels the current generation but leaves this queue
// intact for the normal flush; Ctrl+C returns pending input to the editor.
void Agent::flush_queue() {
    cancel_all_ = false;
    while (running_ && !Terminal::got_sigterm.load() && !queue_.empty()) {
        std::vector<std::string> batch;
        while (running_ && !Terminal::got_sigterm.load() && !queue_.empty()) {
            std::string next = std::move(queue_.front());
            queue_.pop_front();
            ui_.set_queue(queue_.size());
            ui_.redraw();
            if (!next.empty() && next[0] == '/') {
                if (!batch.empty()) {
                    run_turn(join_batch(batch));
                    batch.clear();
                }
                // Break, never return: a command can end the session, and the
                // queue indicator below must still be refreshed. The batch is
                // always empty here, so nothing is lost by leaving the loop.
                if (!running_ || Terminal::got_sigterm.load()) break;
                handle_command(next);
                if (!running_ || Terminal::got_sigterm.load()) break;
            } else {
                batch.push_back(next);
            }
        }
        if (!batch.empty()) run_turn(join_batch(batch));
    }
    ui_.set_queue(queue_.size());
    if (!queue_.empty()) ui_.redraw();
}

// Cancellation should stop pending work without losing input the user already
// submitted. Keep the queue's FIFO batch separator and append any in-progress
// draft after it, since that draft was typed later.
void Agent::restore_queue_to_input() {
    std::string restored;
    for (const auto& queued : queue_) {
        if (!restored.empty()) restored += "\n\n";
        restored += queued;
    }

    const std::string& draft = ui_.input_buf();
    if (!draft.empty()) {
        if (!restored.empty()) restored += "\n\n";
        restored += draft;
    }

    queue_.clear();
    ui_.set_queue(0);
    ui_.set_input(restored);
}

// Read keys while generating. Called from curl callbacks and from a running
// tool's wait, so it may edit/complete the input and queue submissions, but
// never dispatch a prompt or command directly.
void Agent::pump_input() {
    // A resize mid-response would otherwise leave the viewport sized for the
    // old terminal until the next pass returned; the main loop is the only
    // other place that handles this signal.
    if (Terminal::got_sigwinch.exchange(false)) ui_.on_resize();
    ui_.tick_spinner();  // animate the separator while the model works
    ui_.tick_marquee();
    while (auto ev = input_.read(0)) {
        if (ev->key == Key::CtrlC) {
            if (Terminal::sigint_count.fetch_add(1) + 1 >= 2) {
                running_ = false;
                abort_gen_ = true;
                cancel_all_ = true;
                restore_queue_to_input();
                ui_.redraw();
                return;
            }
        } else {
            Terminal::sigint_count.store(0);
        }
        if (ev->key != Key::Tab) reset_tab_completion();
        switch (ev->key) {
            case Key::Enter: {
                std::string line = util::trim(ui_.input_buf());
                ui_.push_history(line);
                ui_.set_input("");
                if (!line.empty()) {
                    // Messages and commands share the queue so the drain keeps
                    // them in the order typed; a command additionally cancels the
                    // turn in flight. Kept even while an interrupt unwinds; only
                    // an explicit Ctrl+C drops the queue.
                    queue_.push_back(line);
                    ui_.set_queue(queue_.size());
                    if (line[0] == '/') {
                        abort_gen_ = true;
                        cancel_all_ = true;
                    }
                }
                ui_.redraw();
                break;
            }
            case Key::CtrlC:
                abort_gen_ = true;
                cancel_all_ = true;
                restore_queue_to_input();
                ui_.redraw();
                break;
            case Key::Char:
                if (ev->codepoint >= 32) {
                    ui_.input_insert(ev->codepoint);
                    ui_.redraw();
                }
                break;
            case Key::Backspace:
                ui_.input_backspace();
                ui_.redraw();
                break;
            case Key::Delete:
                ui_.input_delete();
                ui_.redraw();
                break;
            case Key::Left:      ui_.input_left();      ui_.redraw(); break;
            case Key::Right:     ui_.input_right();     ui_.redraw(); break;
            case Key::Home:      ui_.input_home();      ui_.redraw(); break;
            case Key::End:       ui_.input_end();       ui_.redraw(); break;
            case Key::Up:        ui_.input_history_up();   ui_.redraw(); break;
            case Key::Down:      ui_.input_history_down(); ui_.redraw(); break;
            case Key::Escape:    ui_.set_input(""); ui_.redraw(); break;
            case Key::PageUp:    ui_.scroll_page_up();   ui_.redraw(); break;
            case Key::PageDown:  ui_.scroll_page_down(); ui_.redraw(); break;
            case Key::Tab:
                handle_tab();  // completion does not interrupt generation
                ui_.redraw();
                break;
            default: break;
        }
    }
}

void Agent::run_generation() {
    generating_ = true;
    abort_gen_ = false;
    Terminal::got_sigint.store(false);
    Terminal::sigint_count.store(0);
    WorkingGuard work(ui_);

    auto should_abort = [this]() -> bool {
        if (Terminal::got_sigterm.load()) return true;
        if (Terminal::got_sigint.load()) {
            abort_gen_ = true;
            cancel_all_ = true;
            restore_queue_to_input();
            Terminal::got_sigint.store(false);
        }
        pump_input();  // keep the input line alive while generating
        return abort_gen_.load();
    };

    nlohmann::json final_msg;
    std::string err;
    OllamaUsage usage;
    auto messages = build_messages();

    // Display phase: 0 = nothing, 1 = thinking (dim), 2 = content (normal).
    // Thinking models open the dim block on the first reasoning token; others
    // stream normally from the first content token.
    int phase = 0;
    uint64_t last_redraw = 0;
    auto maybe_redraw = [this, &last_redraw]() {
        // Token callbacks can arrive continuously inside libcurl's perform
        // call, delaying the normal input-pump heartbeat. Advance here too;
        // the redraw below paints both the token and the current spinner frame.
        ui_.tick_spinner(false);
        uint64_t now = util::steady_ms();
        if (now - last_redraw >= 80) {
            ui_.redraw();
            last_redraw = now;
        }
    };
    // Reasoning is stored in the session either way; the setting only controls
    // its display. When hidden, a one-line indicator still marks that the
    // model thought before answering, without revealing the reasoning text.
    bool thinking_noted = false;
    std::function<void(const std::string&)> on_thinking;
    if (cfg_.show_thinking) {
        on_thinking = [this, &phase, &maybe_redraw](const std::string& tok) {
            if (phase == 2) return;  // content already started: drop late thinking
            if (phase == 0) ui_.begin_stream(STYLE_DIM);
            phase = 1;
            ui_.stream_token(tok);
            maybe_redraw();
        };
    } else {
        on_thinking = [this, &phase, &thinking_noted, &maybe_redraw](const std::string&) {
            if (phase == 2) return;  // content already started: drop late thinking
            if (!thinking_noted) {
                thinking_noted = true;
                ui_.append(kThinkingIndicator, STYLE_DIM);
            }
            maybe_redraw();
        };
    }
    ui_.redraw();  // "Agent:" header reaches the screen before the first token
    bool ok = ollama_->chat_stream(
        cfg_.model,
        messages,
        tool_definitions(),
        [this, &phase, &maybe_redraw](const std::string& tok) {
            if (phase == 1) {  // thinking block open: close it, then content
                ui_.end_stream();
                ui_.append("");
                ui_.begin_stream();
            } else if (phase == 0) {
                ui_.begin_stream();
            }
            phase = 2;
            ui_.stream_token(tok);
            maybe_redraw();
        },
        on_thinking,
        nullptr,  // tool calls collected in final_msg
        should_abort,
        &err,
        &final_msg,
        &usage,
        [this](int retry, int delay, const std::string& reason) {
            ui_.message("Ollama unavailable (" + reason + "); retry " +
                        std::to_string(retry) + "/10 in " +
                        std::to_string(delay) + "s", STYLE_YELLOW);
            ui_.redraw();
        }
    );

    ui_.end_stream();

    if (err == "interrupted") {
        // Cancelled: drop the unfinished assistant message, but keep everything
        // that did complete (tool results etc).
        ui_.append("");
        ui_.message("(interrupted)", STYLE_YELLOW);
        generating_ = false;
        bool have_exact_usage = false;
        if (usage.prompt_eval >= 0) {
            refresh_ctx_limit();
            ctx_used_ = usage.prompt_eval;
            ctx_usage_matches_session_ = true;
            ctx_measurement_required_ = false;
            have_exact_usage = true;
            update_ctx_display();
            ui_.redraw();
        } else {
            ctx_used_ = -1;
            ctx_usage_matches_session_ = false;
            ctx_measurement_required_ = true;
            have_exact_usage = measure_ctx_usage();
        }
        if (have_exact_usage) {
            maybe_auto_compact();
            if (ctx_measurement_required_) measure_ctx_usage();
        }
        save_session(false);
        ui_.redraw();
        return;
    }
    if (!ok) {
        ui_.append("");
        ui_.message("Error: " + err, STYLE_RED);
        generating_ = false;
        save_session(false);  // keep the user message and prior turns
        ui_.redraw();
        return;
    }

    // Exact context occupancy from Ollama: the tokens it evaluated for this
    // request plus the tokens it generated. No char/token approximation.
    if (usage.prompt_eval >= 0) {
        ctx_used_ = usage.prompt_eval + (usage.eval > 0 ? usage.eval : 0);
        if (ctx_limit_ <= 0) refresh_ctx_limit();  // model is loaded now
    } else {
        ctx_used_ = -1;
        ctx_usage_matches_session_ = false;
    }

    Message asst;
    asst.role = Role::Assistant;
    if (final_msg.contains("content") && final_msg["content"].is_string())
        asst.content = util::sanitize_utf8(final_msg["content"].get<std::string>());
    if (final_msg.contains("thinking") && final_msg["thinking"].is_string())
        asst.thinking = util::sanitize_utf8(final_msg["thinking"].get<std::string>());
    if (final_msg.contains("tool_calls") && final_msg["tool_calls"].is_array()) {
        asst.tool_calls = final_msg["tool_calls"];
        util::sanitize_json(asst.tool_calls);
    }
    session_.messages.push_back(asst);
    ctx_usage_matches_session_ = ctx_used_ >= 0 && usage.eval >= 0;
    ctx_measurement_required_ = false;
    save_session(false);   // persist every completed model response
    update_ctx_display();  // assistant tokens are now part of the history

    ui_.append("");
    ui_.redraw();

    if (!cancel_all_ && !asst.tool_calls.is_null() && asst.tool_calls.is_array() &&
        !asst.tool_calls.empty()) {
        process_tool_calls(final_msg);  // compaction between rounds, after results
    } else {
        // This response is finished and no tools are pending: compact right
        // away at threshold instead of waiting for the next user message.
        maybe_auto_compact();
    }

    generating_ = false;
    save_session(false);
}

void Agent::process_tool_calls(const nlohmann::json& assistant_msg) {
    if (!assistant_msg.contains("tool_calls")) return;
    WorkingGuard work(ui_);  // spinner stays up between tool rounds
    for (const auto& tc : assistant_msg["tool_calls"]) {
        if (cancel_all_ || !running_ || Terminal::got_sigterm.load()) return;
        std::string name;
        nlohmann::json args = nlohmann::json::object();
        std::string id = "call";
        if (tc.contains("id") && tc["id"].is_string()) id = tc["id"].get<std::string>();
        if (tc.contains("function")) {
            auto& fn = tc["function"];
            if (fn.contains("name") && fn["name"].is_string())
                name = fn["name"].get<std::string>();
            if (fn.contains("arguments")) {
                if (fn["arguments"].is_string()) {
                    try {
                        args = nlohmann::json::parse(fn["arguments"].get<std::string>());
                    } catch (...) {
                        args = nlohmann::json::object();
                    }
                } else {
                    args = fn["arguments"];
                }
            }
        }
        ui_.append("[tool] " + name, STYLE_YELLOW);
        for (const auto& l : tool_arg_lines(tc)) ui_.append(l);
        ui_.redraw();

        // A command can run for an hour, and nothing else would redraw or read
        // a key until it returned. The pump keeps the spinner and the input
        // line live across the wait, and returns cancel_all_ so Ctrl-C kills
        // the command instead of waiting out its timeout.
        bool streamed_output = false;
        uint64_t last_output_redraw = util::steady_ms();
        std::string pending_output;
        auto flush_output = [this, &pending_output, &last_output_redraw]() {
            if (pending_output.empty()) return;
            ui_.tick_spinner(false);
            ui_.live_output(pending_output);
            pending_output.clear();
            last_output_redraw = util::steady_ms();
            ui_.redraw();
        };
        ToolRunner::OutputFn output_fn;
        if (name == "execute") {
            output_fn = [this, &streamed_output, &pending_output,
                         &last_output_redraw, &flush_output](
                            const std::string& chunk) {
                streamed_output = true;
                pending_output += chunk;
                const uint64_t now = util::steady_ms();
                if (now - last_output_redraw >= 80) {
                    flush_output();
                }
            };
        }

        auto result = tools_->run(
            name, args, [this](const std::string& prompt) {
                return ui_.confirm(input_, prompt);
            },
            [this]() -> bool {
                pump_input();
                return cancel_all_ || !running_ || Terminal::got_sigterm.load();
            },
            output_fn);

        if (name == "execute") {
            flush_output();
            ui_.end_live_output();
        }

        if (name == "execute" && streamed_output) {
            if (result.output.find("[output truncated]") != std::string::npos) {
                ui_.message("[command output truncated]", STYLE_YELLOW);
            } else if (result.output.find("[timed out after") != std::string::npos) {
                ui_.message("[command timed out]", STYLE_YELLOW);
            } else if (result.output.find("[cancelled by user") != std::string::npos) {
                ui_.message("[command cancelled]", STYLE_YELLOW);
            } else if (!result.ok) {
                ui_.message("[command failed]", STYLE_RED);
            }
        } else {
            ui_.append("[result]", 1);
            std::string out = result.output;
            if (out.size() > kToolResultPreview)
                out = out.substr(0, kToolResultPreview) + "\n[truncated]";
            ui_.append(out, out.rfind("ERROR:", 0) == 0 ? STYLE_RED : STYLE_NORMAL);
            ui_.append("");
        }
        ui_.redraw();

        Message tool_msg;
        tool_msg.role = Role::Tool;
        tool_msg.content = result.output;
        tool_msg.tool_call_id = id;
        tool_msg.name = name;
        session_.messages.push_back(tool_msg);
        ctx_usage_matches_session_ = false;
        // Persist after each result so a mid-batch interrupt/crash never loses
        // results that already came back.
        save_session(false);
    }

    if (cancel_all_ || !running_ || Terminal::got_sigterm.load()) return;

    // Tool results are not counted until Ollama evaluates the next prompt.
    // Ask Ollama to measure that exact prompt before starting another round.
    if (!measure_ctx_usage()) {
        ctx_measurement_required_ = true;
        return;
    }

    // Mid-loop compaction: the response and its tool results are complete, so
    // the model is idle. Compact at threshold here, then continue the loop
    // exactly as before with the (possibly compacted) history.
    maybe_auto_compact();
    if (cancel_all_ || !running_ || Terminal::got_sigterm.load()) return;
    if (ctx_measurement_required_ && !measure_ctx_usage()) return;

    ui_.append("Agent:", STYLE_BOLD | STYLE_CYAN);  // continue with the results
    run_generation();
}

int Agent::run() {
    ui_.set_markdown(cfg_.markdown);
    init_session();
    // Local Ollama: load the configured model once so /api/ps can report the
    // window before the first prompt. Type anything to skip the wait.
    if (!cfg_.model.empty() && ctx_limit_ <= 0) {
        ui_.append("Warming up " + cfg_.model + "... (type to skip)", STYLE_DIM);
        ui_.redraw();
        auto watch = abort_watcher();  // signal/keys/input pump, reused as-is
        auto warmup_abort = [this, watch]() -> bool {
            return watch() || !queue_.empty();  // a typed message skips warmup
        };
        std::string err;
        if (!ollama_->warmup(cfg_.model, warmup_abort, &err) && err != "interrupted")
            ui_.message("[ctx] warmup failed: " + err, STYLE_YELLOW);
    }
    update_status();
    if (cfg_.model.empty()) {
        ui_.append("Welcome to lumen. Select a model with /model or Ctrl-L.", 1);
        ui_.append("");
    }
    // Help only for a fresh session; a restored one opens on its replayed tail.
    if (session_.messages.size() <= 1) show_help();
    ui_.redraw();

    while (running_) {
        if (Terminal::got_sigterm.load()) break;
        if (Terminal::got_sigwinch.exchange(false)) {
            ui_.on_resize();
        }

        if (Terminal::sigint_count.load() >= 2 && !generating_) break;  // double Ctrl-C
        if (Terminal::got_sigint.exchange(false) && !generating_) {
            ui_.set_input("");  // first Ctrl-C at the prompt clears the input
            ui_.redraw();
        }

        // A background pass (title naming, compaction) keeps pumping the input
        // line, so anything typed during one is queued with no flush of its own
        // left to send it. Drain here, the single place every pass returns to,
        // before the next key - or a later prompt would overtake the queue.
        if (!queue_.empty()) flush_queue();
        if (!running_ || Terminal::got_sigterm.load()) break;

        ui_.tick_marquee();

        auto ev = input_.read(100);
        if (!ev) continue;

        // Count keyboard Ctrl-C as well as process-delivered SIGINT. Raw mode
        // disables ISIG, so the console normally sends Ctrl-C as an input byte.
        if (ev->key == Key::CtrlC) {
            if (Terminal::sigint_count.fetch_add(1) + 1 >= 2) break;
        } else {
            Terminal::sigint_count.store(0);
        }

        // A completion cycle is valid only across consecutive Tab presses.
        // Any intervening key invalidates it, even if the user later edits
        // the input back to the exact same bytes (e.g. add/remove a space).
        if (ev->key != Key::Tab) reset_tab_completion();

        switch (ev->key) {
            case Key::CtrlQ:
                running_ = false;
                break;
            case Key::CtrlC:
                if (generating_) {
                    abort_gen_ = true;
                } else {
                    ui_.set_input("");
                    ui_.redraw();
                }
                break;
            case Key::CtrlD:
                if (ui_.input_buf().empty()) running_ = false;
                break;
            case Key::CtrlL:
                select_model_interactive();
                ui_.redraw();
                break;
            case Key::CtrlN:
                new_session();
                ui_.redraw();
                break;
            case Key::CtrlS:
                save_session();
                ui_.redraw();
                break;
            case Key::Enter: {
                std::string line = util::trim(ui_.input_buf());
                ui_.clear_hints();
                ui_.push_history(line);
                ui_.set_input("");
                if (line.empty()) {
                    ui_.redraw();
                    break;
                }
                if (line[0] == '/') {
                    handle_command(line);
                } else {
                    handle_prompt(line);
                }
                ui_.redraw();
                break;
            }
            case Key::Backspace:
                ui_.input_backspace();
                ui_.redraw();
                break;
            case Key::Tab:
                handle_tab();
                ui_.redraw();
                break;
            case Key::Left:
                ui_.input_left();
                ui_.redraw();
                break;
            case Key::Right:
                ui_.input_right();
                ui_.redraw();
                break;
            case Key::Home:
                ui_.input_home();
                ui_.redraw();
                break;
            case Key::End:
                ui_.input_end();
                ui_.redraw();
                break;
            case Key::Up:
                ui_.input_history_up();
                ui_.redraw();
                break;
            case Key::Down:
                ui_.input_history_down();
                ui_.redraw();
                break;
            case Key::PageUp:
                ui_.scroll_page_up();
                ui_.redraw();
                break;
            case Key::PageDown:
                ui_.scroll_page_down();
                ui_.redraw();
                break;
            case Key::Char:
                if (ev->codepoint >= 32) {
                    ui_.input_insert(ev->codepoint);
                    ui_.redraw();
                }
                break;
            case Key::Escape:
                ui_.clear_hints();
                ui_.set_input("");
                ui_.redraw();
                break;
            default:
                break;
        }
    }

    save_session();
    return 0;
}
