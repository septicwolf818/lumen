#include "ollama.hpp"

#include <curl/curl.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cstring>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

int failures = 0;

void check(bool condition, const std::string& name, const std::string& detail = {}) {
    if (condition) {
        std::cout << "PASS: " << name << '\n';
    } else {
        std::cerr << "FAIL: " << name;
        if (!detail.empty()) std::cerr << " (" << detail << ')';
        std::cerr << '\n';
        ++failures;
    }
}

struct Reply {
    int status;
    std::string body;
};

class MockOllamaServer {
public:
    explicit MockOllamaServer(std::vector<Reply> replies)
        : replies_(std::move(replies)) {
        listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listener_ < 0) throw std::runtime_error("socket failed");

        int reuse = 1;
        ::setsockopt(listener_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        if (::bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
            ::listen(listener_, 8) != 0) {
            ::close(listener_);
            listener_ = -1;
            throw std::runtime_error("bind/listen failed");
        }
        socklen_t address_size = sizeof(address);
        if (::getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &address_size) != 0) {
            ::close(listener_);
            listener_ = -1;
            throw std::runtime_error("getsockname failed");
        }
        port_ = ntohs(address.sin_port);
        worker_ = std::thread([this] { serve(); });
    }

    ~MockOllamaServer() {
        if (listener_ >= 0) {
            ::shutdown(listener_, SHUT_RDWR);
            ::close(listener_);
            listener_ = -1;
        }
        if (worker_.joinable()) worker_.join();
    }

    std::string url() const {
        return "http://127.0.0.1:" + std::to_string(port_);
    }

    int request_count() const { return requests_.load(); }
    std::string last_request() const {
        std::lock_guard<std::mutex> lock(request_mutex_);
        return last_request_;
    }

private:
    static bool send_all(int fd, const std::string& data) {
        size_t sent = 0;
        while (sent < data.size()) {
            ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
            if (n <= 0) return false;
            sent += static_cast<size_t>(n);
        }
        return true;
    }

    static std::string read_request(int fd) {
        std::string request;
        char buffer[2048];
        size_t header_end = std::string::npos;
        size_t content_length = 0;
        while (header_end == std::string::npos || request.size() < header_end + 4 + content_length) {
            ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
            if (n <= 0) return {};
            request.append(buffer, static_cast<size_t>(n));
            header_end = request.find("\r\n\r\n");
            if (header_end != std::string::npos && content_length == 0) {
                std::string headers = request.substr(0, header_end);
                size_t at = headers.find("Content-Length:");
                if (at != std::string::npos) {
                    at += std::strlen("Content-Length:");
                    while (at < headers.size() && headers[at] == ' ') ++at;
                    content_length = static_cast<size_t>(std::stoull(headers.substr(at)));
                }
            }
        }
        return header_end == std::string::npos
                   ? std::string()
                   : request.substr(header_end + 4, content_length);
    }

    void serve() {
        for (const Reply& reply : replies_) {
            int client = ::accept(listener_, nullptr, nullptr);
            if (client < 0) return;
            timeval timeout{5, 0};
            ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
            {
                std::lock_guard<std::mutex> lock(request_mutex_);
                last_request_ = read_request(client);
            }
            ++requests_;

            const char* reason = reply.status == 200 ? "OK" :
                                 reply.status == 404 ? "Not Found" :
                                 reply.status == 503 ? "Service Unavailable" : "Internal Server Error";
            std::string response = "HTTP/1.1 " + std::to_string(reply.status) + " " + reason +
                "\r\nContent-Type: application/x-ndjson\r\nContent-Length: " +
                std::to_string(reply.body.size()) +
                "\r\nConnection: close\r\n\r\n" + reply.body;
            send_all(client, response);
            ::shutdown(client, SHUT_RDWR);
            ::close(client);
        }
    }

    std::vector<Reply> replies_;
    int listener_ = -1;
    uint16_t port_ = 0;
    std::atomic<int> requests_{0};
    mutable std::mutex request_mutex_;
    std::string last_request_;
    std::thread worker_;
};

const std::string kSuccessBody =
    "{\"message\":{\"role\":\"assistant\",\"content\":\"hello\"},\"done\":false}\n"
    "{\"done\":true,\"prompt_eval_count\":3,\"eval_count\":1}\n";

bool run_chat(OllamaClient& client, std::string& err, nlohmann::json& final_message,
              const std::function<void(int, int, const std::string&)>& on_retry,
              const std::function<bool()>& should_abort = [] { return false; },
              std::string* streamed = nullptr, OllamaUsage* usage = nullptr) {
    const std::vector<nlohmann::json> messages = {
        {{"role", "user"}, {"content", "hello"}}};
    return client.chat_stream(
        "test-model", messages, nlohmann::json::array(),
        [streamed](const std::string& token) {
            if (streamed) *streamed += token;
        },
        nullptr, nullptr, should_abort, &err, &final_message, usage, on_retry);
}

}  // namespace

int main() {
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != 0) {
        std::cerr << "curl_global_init failed\n";
        return 1;
    }

    {
        MockOllamaServer server({
            {500, "{\"error\":\"temporarily unavailable\"}\n"},
            {503, "{\"error\":\"still unavailable\"}\n"},
            {200, kSuccessBody}
        });
        OllamaClient client(server.url());
        std::vector<int> retry_numbers;
        std::vector<int> delays;
        std::string reasons;
        std::string err;
        std::string streamed;
        nlohmann::json final_message;
        OllamaUsage usage;
        bool ok = run_chat(
            client, err, final_message,
            [&](int retry, int delay, const std::string& reason) {
                retry_numbers.push_back(retry);
                delays.push_back(delay);
                reasons += reason + "\n";
            }, [] { return false; }, &streamed, &usage);
        check(ok && err.empty(), "retry transient 5xx responses until success", err);
        check(server.request_count() == 3 && retry_numbers == std::vector<int>({1, 2}),
              "retry twice with numbered attempts");
        check(delays == std::vector<int>({1, 2}),
              "use exponential 1s, 2s delays");
        check(streamed == "hello" &&
                  final_message.value("content", std::string()) == "hello",
              "deliver only the successful response");
        check(usage.prompt_eval == 3 && usage.eval == 1,
              "report Ollama prompt and generated token counts");
        check(reasons.find("temporarily unavailable") != std::string::npos &&
                  reasons.find("still unavailable") != std::string::npos,
              "include server errors in retry notifications");
    }

    {
        MockOllamaServer server({{200, kSuccessBody}});
        OllamaClient client(server.url());
        const std::vector<nlohmann::json> messages = {
            {{"role", "user"}, {"content", "measure this prompt"}}};
        OllamaUsage usage;
        std::string err;
        bool ok = client.measure_context("test-model", messages,
                                         nlohmann::json::array(), &usage, &err);
        auto request = nlohmann::json::parse(server.last_request());
        check(ok && usage.prompt_eval == 3 && server.request_count() == 1,
              "measure exact prompt usage with Ollama", err);
        check(request["options"]["num_predict"] == 1 &&
                  request["messages"] == nlohmann::json(messages),
              "bound the exact-usage probe to one token and the same prompt");
    }

    {
        MockOllamaServer server({{404, "{\"error\":\"model not found\"}\n"}});
        OllamaClient client(server.url());
        int retries = 0;
        std::string err;
        nlohmann::json final_message;
        bool ok = run_chat(client, err, final_message,
                           [&](int, int, const std::string&) { ++retries; });
        check(!ok && server.request_count() == 1 && retries == 0,
              "do not retry non-transient 4xx responses", err);
    }

    {
        MockOllamaServer server({
            {400, "{\"error\":\"prompt exceeds context window\"}"}
        });
        OllamaClient client(server.url());
        std::string err;
        nlohmann::json final_message;
        bool ok = run_chat(client, err, final_message,
                           [](int, int, const std::string&) {});
        check(!ok && err.find("prompt exceeds context window") != std::string::npos,
              "surface JSON error bodies without a trailing newline", err);
    }

    {
        const std::string partial_body =
            "{\"message\":{\"role\":\"assistant\",\"content\":\"partial\"},\"done\":false}\n";
        MockOllamaServer server({{500, partial_body}, {200, kSuccessBody}});
        OllamaClient client(server.url());
        int retries = 0;
        std::string streamed;
        std::string err;
        nlohmann::json final_message;
        bool ok = run_chat(client, err, final_message,
                           [&](int, int, const std::string&) { ++retries; },
                           [] { return false; }, &streamed);
        check(!ok && server.request_count() == 1 && retries == 0 &&
                  streamed == "partial",
              "do not replay a response after partial output", err);
    }

    {
        MockOllamaServer server({{503, "{\"error\":\"temporarily unavailable\"}\n"},
                                 {200, kSuccessBody}});
        OllamaClient client(server.url());
        bool abort = false;
        int retries = 0;
        std::string err;
        nlohmann::json final_message;
        bool ok = run_chat(
            client, err, final_message,
            [&](int, int, const std::string&) {
                ++retries;
                abort = true;
            }, [&] { return abort; });
        check(ok && err == "interrupted" && retries == 1 &&
                  server.request_count() == 1,
              "allow cancellation during the backoff delay", err);
    }

    curl_global_cleanup();
    std::cout << (failures == 0 ? "All tests passed\n" :
                  "Tests failed: " + std::to_string(failures) + "\n");
    return failures == 0 ? 0 : 1;
}
