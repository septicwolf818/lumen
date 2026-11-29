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

    nlohmann::json args = {{"path", "existing/PLAN.MD"}, {"content", "# Plan\n"}};
    ToolResult result = tools.run("write_file", args, confirm, pump);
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
