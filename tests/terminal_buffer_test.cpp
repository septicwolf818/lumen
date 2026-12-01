#include "terminal.hpp"

#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <unistd.h>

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

std::string read_capture(int fd) {
    if (::lseek(fd, 0, SEEK_SET) < 0) return {};
    std::string output;
    char buffer[4096];
    for (;;) {
        ssize_t n = ::read(fd, buffer, sizeof(buffer));
        if (n <= 0) break;
        output.append(buffer, static_cast<size_t>(n));
    }
    return output;
}

void clear_capture(int fd) {
    ::ftruncate(fd, 0);
    ::lseek(fd, 0, SEEK_SET);
}

void draw_frame(Terminal& terminal, const std::string& title,
                const std::string& title_style = "\033[1;32m") {
    terminal.begin_frame();
    terminal.hide_cursor();
    terminal.move_cursor(1, 1);
    terminal.clear_line();
    terminal.write(title_style);
    terminal.write(title);
    terminal.reset_attrs();
    terminal.move_cursor(2, 1);
    terminal.clear_line();
    terminal.write("stable row");
    terminal.move_cursor(4, 5);
    terminal.show_cursor();
    terminal.end_frame();
}

}  // namespace

int main() {
    ::setenv("LINES", "4", 1);
    ::setenv("COLUMNS", "16", 1);
    FILE* capture = ::tmpfile();
    if (!capture) {
        std::cerr << "FAIL: create output capture\n";
        return 1;
    }
    const int capture_fd = ::fileno(capture);
    const int saved_stdout = ::dup(STDOUT_FILENO);
    if (saved_stdout < 0 || ::dup2(capture_fd, STDOUT_FILENO) < 0) {
        std::cerr << "FAIL: redirect stdout\n";
        if (saved_stdout >= 0) ::close(saved_stdout);
        ::fclose(capture);
        return 1;
    }

    {
        Terminal terminal;
        draw_frame(terminal, "hello");
        const std::string first = read_capture(capture_fd);
        check(first.find("\033[H\033[2J") != std::string::npos &&
                  first.find("hello") != std::string::npos &&
                  first.find("stable") != std::string::npos &&
                  first.find("row") != std::string::npos,
              "first frame initializes and paints the screen");

        clear_capture(capture_fd);
        draw_frame(terminal, "hello");
        const std::string unchanged = read_capture(capture_fd);
        check(unchanged.empty(), "unchanged frame emits no screen output", unchanged);

        clear_capture(capture_fd);
        draw_frame(terminal, "hellX");
        const std::string changed = read_capture(capture_fd);
        check(changed.find("X") != std::string::npos &&
                  changed.find("hello") == std::string::npos &&
                  changed.find("stable row") == std::string::npos &&
                  changed.find("\033[2K") == std::string::npos &&
                  changed.size() < 32,
              "single-cell change emits only the changed cell run", changed);

        clear_capture(capture_fd);
        draw_frame(terminal, "A界B");
        (void)read_capture(capture_fd);
        clear_capture(capture_fd);
        draw_frame(terminal, "AX B");
        const std::string wide_change = read_capture(capture_fd);
        check(wide_change.find("X ") != std::string::npos,
              "wide-character replacement clears its trailing cell", wide_change);

        clear_capture(capture_fd);
        draw_frame(terminal, "AX B", "\033[1;31m");
        const std::string style_change = read_capture(capture_fd);
        check(style_change.find("\033[1;31m") != std::string::npos,
              "style-only changes are detected and repainted", style_change);

        clear_capture(capture_fd);
        ::setenv("LINES", "5", 1);
        ::setenv("COLUMNS", "20", 1);
        terminal.update_size();
        draw_frame(terminal, "resized");
        const std::string resized = read_capture(capture_fd);
        check(resized.find("\033[H\033[2J") != std::string::npos &&
                  resized.find("resized") != std::string::npos,
              "resize invalidates and repaints the complete screen", resized);
    }

    ::dup2(saved_stdout, STDOUT_FILENO);
    ::close(saved_stdout);
    ::fclose(capture);
    std::cout << (failures == 0 ? "All tests passed\n" :
                  "Tests failed: " + std::to_string(failures) + "\n");
    return failures == 0 ? 0 : 1;
}
