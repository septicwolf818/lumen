#pragma once

#include <string>
#include <vector>
#include <functional>
#include <optional>
#include "json.hpp"
#include "session.hpp"

struct OllamaModel {
    std::string name;
};

// Token counts reported by Ollama for the last request (-1 = not reported).
struct OllamaUsage {
    int prompt_eval = -1;  // input tokens actually fed to the model
    int eval = -1;         // output tokens generated
};

class OllamaClient {
public:
    explicit OllamaClient(std::string base_url);

    void set_base_url(const std::string& url) { base_url_ = url; }
    const std::string& base_url() const { return base_url_; }

    // GET /api/tags
    std::optional<std::vector<OllamaModel>> list_models(std::string* err = nullptr);

    // Streaming chat. on_token/on_thinking fire per content/reasoning delta
    // (plain models never call on_thinking); on_tool_call fires per completed
    // tool call. Transient server/transport failures are retried up to ten
    // times with 1, 2, 4, then 8 second delays (capped at 8). A response is
    // not retried after any answer data was streamed. Returns true on success
    // (a requested abort is still a success). usage, if given, receives the
    // token counts from the final chunk.
    bool chat_stream(
        const std::string& model,
        const std::vector<nlohmann::json>& messages,
        const nlohmann::json& tools,  // array of tool defs, or null
        std::function<void(const std::string& token)> on_token,
        std::function<void(const std::string& token)> on_thinking,
        std::function<void(const nlohmann::json& tool_call)> on_tool_call,
        std::function<bool()> should_abort,  // return true to abort
        std::string* err = nullptr,
        nlohmann::json* final_message = nullptr,  // filled with full assistant message
        OllamaUsage* usage = nullptr,
        // Called before each retry with 1-based retry number, delay, and cause.
        std::function<void(int, int, const std::string&)> on_retry = nullptr,
        const nlohmann::json& options = nullptr
    );

    // Measure prompt usage through Ollama without adding a response to the
    // conversation. Generates at most one ignored token to obtain exact usage.
    bool measure_context(const std::string& model,
                        const std::vector<nlohmann::json>& messages,
                        const nlohmann::json& tools,
                        OllamaUsage* usage,
                        std::string* err = nullptr);

    // Load a local model with a tiny, thinking-off request so /api/ps can
    // report its allocated context window before the first real prompt.
    // should_abort is polled while waiting (e.g. typed user input).
    bool warmup(const std::string& model,
                std::function<bool()> should_abort = nullptr,
                std::string* err = nullptr);

    // Allocated context length of the running model (GET /api/ps); 0 if unknown.
    int context_length(const std::string& model);

private:
    std::string base_url_;
    static size_t write_cb(char* ptr, size_t size, size_t nmemb, void* userdata);
    static size_t stream_cb(char* ptr, size_t size, size_t nmemb, void* userdata);
};
