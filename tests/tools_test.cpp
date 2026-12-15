#include "tools.hpp"
#include "util.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;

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

std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream contents;
    contents << in.rdbuf();
    return contents.str();
}

bool has_temp_file(const fs::path& directory) {
    std::error_code ec;
    for (fs::directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().filename().string().find(".lumen-tmp-") != std::string::npos)
            return true;
    }
    return false;
}

}  // namespace

int main() {
    {
        nlohmann::json parsed;
        std::string error;
        check(parse_tool_arguments("{\"path\":\"README.md\"}", parsed, &error) &&
                  parsed.value("path", std::string()) == "README.md",
              "parse serialized function arguments");
        check(parse_tool_arguments(nlohmann::json{{"path", "README.md"}},
                                  parsed, &error) &&
                  parsed.value("path", std::string()) == "README.md",
              "accept object-form function arguments");
        check(!parse_tool_arguments("<arguments><path>README.md</path></arguments>",
                                    parsed, &error) &&
                  error.find("not valid JSON") != std::string::npos,
              "reject malformed XML/function arguments with a diagnostic", error);
        check(!parse_tool_arguments("[]", parsed, &error) &&
                  error.find("JSON object") != std::string::npos,
              "reject non-object function arguments", error);
    }

    std::string temp_template =
        (fs::temp_directory_path() / "lumen-tools-test-XXXXXX").string();
    std::vector<char> temp_name(temp_template.begin(), temp_template.end());
    temp_name.push_back('\0');
    char* created = ::mkdtemp(temp_name.data());
    if (!created) {
        std::cerr << "FAIL: create test directory\n";
        return 1;
    }
    const fs::path root(created);
    std::error_code ec;
    fs::create_directories(root / "existing", ec);
    if (ec) {
        std::cerr << "FAIL: create fixture directory: " << ec.message() << '\n';
        fs::remove_all(root, ec);
        return 1;
    }

    Config cfg;
    cfg.auto_approve_tools = true;
    ToolRunner tools(cfg, root.string());
    const auto confirm = [](const std::string&) { return true; };
    const auto pump = [] { return false; };

    std::string streamed;
    bool observed_while_running = false;
    nlohmann::json execute_args = {
        {"command", "printf 'first\\n'; sleep 0.2; printf 'second\\r\\n'"}};
    ToolResult execute_result = tools.run(
        "execute", execute_args, confirm,
        [&] {
            if (streamed.find("first\n") != std::string::npos)
                observed_while_running = true;
            return false;
        },
        [&](const std::string& chunk) { streamed += chunk; });
    check(execute_result.ok && streamed == "first\nsecond\r\n" &&
              observed_while_running,
          "execute streams output chunks before the command exits", streamed);

    streamed.clear();
    execute_args = {{"command", "readlink /proc/self/fd/0"}};
    execute_result = tools.run(
        "execute", execute_args, confirm, pump,
        [&](const std::string& chunk) { streamed += chunk; });
    check(execute_result.ok && streamed.find("/dev/null") != std::string::npos,
          "execute does not let child commands consume the UI's terminal input",
          streamed);

    nlohmann::json read_definition;
    for (const auto& definition : tool_definitions()) {
        if (definition["function"]["name"] == "read_file") {
            read_definition = definition["function"];
            break;
        }
    }
    const auto& read_properties = read_definition["parameters"]["properties"];
    check(read_properties.contains("offset") && !read_properties.contains("start"),
          "advertise offset, not start, in read_file schema");
    check(read_definition["description"].get<std::string>().find(
              "offset=20, limit=10 returns lines 21-30") != std::string::npos,
          "explain zero-based offset with an example");

    nlohmann::json args = {
        {"path", "existing/paging.txt"},
        {"content", "line-1\nline-2\nline-3\nline-4\nline-5\nline-6\nline-7\nline-8"}};
    ToolResult result = tools.run("write_file", args, confirm, pump);
    check(result.ok, "create read_file pagination fixture", result.output);

    args = {{"path", "existing/paging.txt"}, {"offset", 2}, {"limit", 3}};
    result = tools.run("read_file", args, confirm, pump);
    check(result.ok && result.output.find("lines 3-5; more lines below") != std::string::npos &&
              result.output.find("line-3\nline-4\nline-5") != std::string::npos &&
              result.output.find("line-6") == std::string::npos,
          "offset skips lines and limit selects the requested page", result.output);

    args = {{"path", "existing/paging.txt"}, {"offset", 0}, {"limit", 2}};
    result = tools.run("read_file", args, confirm, pump);
    check(result.ok && result.output.find("lines 1-2; more lines below") != std::string::npos &&
              result.output.find("line-1\nline-2") != std::string::npos,
          "zero offset starts at the first line", result.output);

    args = {{"path", "existing/paging.txt"}, {"offset", 7}, {"limit", 5}};
    result = tools.run("read_file", args, confirm, pump);
    check(result.ok && result.output.find("lines 8-8 of 8") != std::string::npos &&
              result.output.find("line-8") != std::string::npos,
          "offset near end returns remaining lines", result.output);

    args = {{"path", "existing/paging.txt"}, {"offset", 8}, {"limit", 5}};
    result = tools.run("read_file", args, confirm, pump);
    check(!result.ok && result.output.find("offset 8 is past the end") != std::string::npos,
          "report an offset past end of file", result.output);

    args = {{"path", "existing/paging.txt"}, {"offset", -1}};
    result = tools.run("read_file", args, confirm, pump);
    check(!result.ok && result.output.find("offset") != std::string::npos,
          "reject a negative offset", result.output);

    args = {{"path", "existing/paging.txt"}, {"start", 2}, {"limit", 2}};
    result = tools.run("read_file", args, confirm, pump);
    check(!result.ok && result.output.find("use \"offset\"") != std::string::npos,
          "reject the old start parameter with offset guidance", result.output);

    args = {{"path", "existing/PLAN.MD"}, {"content", "# Plan\n"}};
    result = tools.run("write_file", args, confirm, pump);
    check(result.ok, "create a new file in an existing directory", result.output);
    check(read_file(root / "existing/PLAN.MD") == "# Plan\n", "new file contents");

    args = {{"path", "new/deep/notes.txt"}, {"content", "nested"}};
    result = tools.run("write_file", args, confirm, pump);
    check(result.ok, "create a file and missing parent directories", result.output);
    check(read_file(root / "new/deep/notes.txt") == "nested", "nested file contents");

    args = {{"path", "existing/PLAN.MD"}, {"content", "replacement"}};
    result = tools.run("write_file", args, confirm, pump);
    check(result.ok && read_file(root / "existing/PLAN.MD") == "replacement",
          "overwrite an existing file", result.output);

    bool all_stress_writes_succeeded = true;
    std::string stress_failure;
    for (int i = 0; i < 256; ++i) {
        const std::string name = "existing/stress-" + std::to_string(i) + ".txt";
        args = {{"path", name}, {"content", std::to_string(i)}};
        result = tools.run("write_file", args, confirm, pump);
        if (!result.ok || read_file(root / name) != std::to_string(i)) {
            all_stress_writes_succeeded = false;
            stress_failure = name + ": " + result.output;
            break;
        }
    }
    check(all_stress_writes_succeeded, "create 256 distinct new files", stress_failure);

    const long name_max = ::pathconf((root / "existing").c_str(), _PC_NAME_MAX);
    if (name_max > 32) {
        const std::string long_name = "existing/" +
            std::string(static_cast<size_t>(name_max - 1), 'n');
        args = {{"path", long_name}, {"content", "long valid filename"}};
        result = tools.run("write_file", args, confirm, pump);
        check(result.ok && read_file(root / long_name) == "long valid filename",
              "write a valid filename near the filesystem name limit", result.output);
    } else {
        check(true, "skip long filename test (filesystem name limit unavailable)");
    }

    const fs::path plan_path = root / "existing/PLAN.MD";
    fs::permissions(plan_path,
                    fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read,
                    fs::perm_options::replace, ec);
    check(!ec, "set fixture permissions", ec.message());
    args = {{"path", "existing/PLAN.MD"}, {"content", "replacement"}};
    result = tools.run("write_file", args, confirm, pump);
    struct stat plan_stat{};
    const bool mode_preserved =
        ::stat(plan_path.c_str(), &plan_stat) == 0 && (plan_stat.st_mode & 0777) == 0640;
    check(result.ok && mode_preserved, "preserve existing file permissions", result.output);

    fs::create_symlink("existing/PLAN.MD", root / "plan-link.md", ec);
    check(!ec, "create symlink fixture", ec.message());
    args = {{"path", "plan-link.md"}, {"content", "written through symlink"}};
    result = tools.run("write_file", args, confirm, pump);
    check(result.ok && fs::is_symlink(root / "plan-link.md") &&
              read_file(plan_path) == "written through symlink",
          "write through a symlink to an existing file", result.output);

    args = {{"path", "existing/empty.txt"}, {"content", ""}};
    result = tools.run("write_file", args, confirm, pump);
    check(result.ok && fs::exists(root / "existing/empty.txt") &&
              read_file(root / "existing/empty.txt").empty(),
          "write an empty file", result.output);

    args = {{"path", "existing"}, {"content", "not a directory"}};
    result = tools.run("write_file", args, confirm, pump);
    check(!result.ok && result.output.find("is a directory") != std::string::npos,
          "reject a directory as the file target", result.output);

    const fs::path fifo_path = root / "existing/pipe";
    const bool fifo_created = ::mkfifo(fifo_path.c_str(), 0600) == 0;
    check(fifo_created, "create FIFO fixture");
    args = {{"path", "existing/pipe"}, {"content", "not a FIFO"}};
    result = tools.run("write_file", args, confirm, pump);
    check(fifo_created && !result.ok &&
              result.output.find("not a regular file") != std::string::npos,
          "reject a non-regular file target", result.output);

    args = {{"path", "existing/PLAN.MD/child.txt"}, {"content", "x"}};
    result = tools.run("write_file", args, confirm, pump);
    check(!result.ok && result.output.find("Not a directory") != std::string::npos,
          "report a regular file used as a parent directory", result.output);

    args = {{"path", "../../lumen-tools-test-escape.txt"}, {"content", "x"}};
    result = tools.run("write_file", args, confirm, pump);
    check(!result.ok && result.output.find("path escape is disabled") != std::string::npos,
          "deny a path outside the working directory", result.output);

    args = {{"path", "existing/too-large.txt"},
            {"content", std::string(cfg.max_file_bytes + 1, 'x')}};
    result = tools.run("write_file", args, confirm, pump);
    check(!result.ok && result.output.find("content exceeds max_file_bytes") != std::string::npos,
          "reject content over the configured file-size limit", result.output);

    args = {{"path", "existing/PLAN.MD"},
            {"old_text", "written through symlink"},
            {"new_text", "edited"}};
    result = tools.run("edit_file", args, confirm, pump);
    check(result.ok && read_file(root / "existing/PLAN.MD") == "edited",
          "edit an existing file using the atomic writer", result.output);

    args = {{"path", "existing/not-created.txt"},
            {"old_text", "old"},
            {"new_text", "new"}};
    result = tools.run("edit_file", args, confirm, pump);
    check(!result.ok && result.output.find("file does not exist") != std::string::npos,
          "reject editing a missing file", result.output);

    std::string write_error;
    check(!util::write_file_atomic((root / "missing-parent/file.txt").string(),
                                   "data", &write_error) &&
              write_error.find("create temporary file:") != std::string::npos &&
              write_error.find("No such file or directory") != std::string::npos,
          "report a temp-file creation failure with its OS error", write_error);

    write_error.clear();
    check(!util::write_file_atomic((root / "existing").string(), "data", &write_error) &&
              write_error.find("rename temporary file into place:") != std::string::npos &&
              !has_temp_file(root),
          "report rename failure and clean up the temporary file", write_error);

    fs::remove_all(root, ec);
    if (ec) {
        std::cerr << "FAIL: remove test directory: " << ec.message() << '\n';
        ++failures;
    }
    std::cout << (failures == 0 ? "All tests passed\n" : "Tests failed: ")
              << (failures == 0 ? "" : std::to_string(failures) + "\n");
    return failures == 0 ? 0 : 1;
}
