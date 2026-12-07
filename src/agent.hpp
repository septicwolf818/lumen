#pragma once

#include "config.hpp"
#include "session.hpp"
#include "ollama.hpp"
#include "tools.hpp"
#include "ui.hpp"
#include "input.hpp"
#include "terminal.hpp"
#include "completion.hpp"
#include <atomic>
#include <functional>
#include <string>
#include <vector>
#include <deque>
#include <memory>

class Agent {
public:
    Agent(Terminal& term, UI& ui, InputReader& input);

    int run();

private:
    Terminal& term_;
    UI& ui_;
    InputReader& input_;
    Config cfg_;
    Session session_;
    std::unique_ptr<OllamaClient> ollama_;
    std::unique_ptr<ToolRunner> tools_;
    std::atomic<bool> generating_{false};
    std::atomic<bool> abort_gen_{false};
    bool running_ = true;

    // Tab completion cycling state: active while the user keeps pressing Tab
    // on the same token; any edit invalidates it.
    struct TabCycle {
        bool active = false;
        size_t start = 0;
        std::string context;                // input before the token, guards stale cycles
        std::string input;                  // exact input after our last completion edit
        std::string token;                  // token written by the first Tab
        std::vector<std::string> matches;
        size_t idx = 0;
        bool started = false;               // a candidate has been selected
    };
    TabCycle tab_cycle_;

    // Input typed while responding, messages and slash commands alike, in the
    // order typed: flushed FIFO once the response finishes, consecutive plain
    // messages batched into one combined turn. The single lane is what keeps a
    // command from overtaking a message typed before it.
    std::deque<std::string> queue_;
    // Cancel requested (Ctrl+C or slash): stop generation and tool rounds.
    bool cancel_all_ = false;

    // Title generation: at most one AI naming attempt per session per run.
    bool title_attempted_ = false;

    // Context tracking for the status bar and auto-compaction. Every displayed
    // count comes from Ollama. ctx_used_ = -1 means unknown, limit 0 = unknown.
    std::string ctx_model_;      // model the tracking state belongs to
    int ctx_limit_ = 0;          // allocated window (config or /api/ps)
    int ctx_used_ = -1;          // Ollama-reported tokens for the last request
    bool ctx_usage_matches_session_ = false;
    bool ctx_measurement_required_ = false;

    void init_session();
    void update_status();
    void handle_command(const std::string& line);
    void handle_settings(const std::vector<std::string>& tok);
    void reset_tab_completion();
    void handle_tab();
    void handle_prompt(const std::string& text);
    void run_turn(const std::string& text);       // one user turn + generation
    void pump_input();                            // read keys while generating
    void flush_queue();                           // send queued messages and commands
    void restore_queue_to_input();                // keep queued input on cancellation
    void replay_message(const Message& m);        // redraw one stored message
    void run_generation();
    void process_tool_calls(const nlohmann::json& assistant_msg);
    bool select_model_interactive();
    void show_help();
    void do_compact(bool automatic = false);
    void maybe_auto_compact();                    // threshold check, Ollama counts only
    void refresh_ctx_limit();                     // detect model switch / /api/ps
    void update_ctx_display();                    // push "12.4k/32k (39%)" to UI
    void reset_ctx_tracking();                    // drop counts + limit
    bool measure_ctx_usage();                     // exact Ollama prompt preflight
    bool save_session(bool notify = true);
    // Rename the current session: save under the new name first, delete the
    // old file only after the save succeeded, roll back the name on failure.
    bool rename_session(const std::string& new_name);
    // Ask the model for a title when the session still has an auto-generated
    // name but real conversation context to derive one from.
    void maybe_generate_title();
    // Shared abort watcher for background generations (compaction, titles):
    // Ctrl-C sets abort_gen_, the input line keeps pumping.
    std::function<bool()> abort_watcher();
    void new_session(const std::string& name = "");
    void load_session(const std::string& name);
    std::vector<nlohmann::json> build_messages() const;
    std::string system_prompt() const;
    // Keep the stored system message's working directory in step with the tools.
    void refresh_cwd_prompt();
};
