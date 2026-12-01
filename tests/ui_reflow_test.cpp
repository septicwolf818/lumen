#include "ui.hpp"

#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

int failures = 0;

void check(bool condition, const std::string& name) {
    if (condition) std::cout << "PASS: " << name << '\n';
    else {
        std::cerr << "FAIL: " << name << '\n';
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

class CapturedScreen {
public:
    CapturedScreen(int rows, int cols)
        : rows_(rows), cols_(cols),
          cells_(static_cast<size_t>(rows) * static_cast<size_t>(cols), ' ') {}

    void apply(const std::string& bytes) {
        for (size_t i = 0; i < bytes.size();) {
            if (static_cast<unsigned char>(bytes[i]) == 0x1B &&
                i + 1 < bytes.size() && bytes[i + 1] == '[') {
                size_t end = i + 2;
                while (end < bytes.size() &&
                       !(static_cast<unsigned char>(bytes[end]) >= 0x40 &&
                         static_cast<unsigned char>(bytes[end]) <= 0x7E))
                    ++end;
                if (end == bytes.size()) break;
                apply_csi(bytes.substr(i + 2, end - i - 2), bytes[end]);
                i = end + 1;
                continue;
            }
            const unsigned char c = static_cast<unsigned char>(bytes[i++]);
            if (c == '\r') {
                col_ = 0;
            } else if (c == '\n') {
                row_ = std::min(rows_ - 1, row_ + 1);
            } else if (c >= 0x20 && c != 0x7F) {
                if (row_ >= 0 && row_ < rows_ && col_ >= 0 && col_ < cols_)
                    cells_[static_cast<size_t>(row_) * static_cast<size_t>(cols_) +
                           static_cast<size_t>(col_)] = static_cast<char>(c);
                ++col_;
            }
        }
    }

    std::string row(int index) const {
        return cells_.substr(static_cast<size_t>(index) * static_cast<size_t>(cols_),
                             static_cast<size_t>(cols_));
    }

private:
    int rows_;
    int cols_;
    int row_ = 0;
    int col_ = 0;
    std::string cells_;

    void apply_csi(const std::string& params, char final) {
        if (final == 'H' || final == 'f') {
            size_t sep = params.find(';');
            row_ = std::max(0, std::atoi(params.substr(0, sep).c_str()) - 1);
            col_ = sep == std::string::npos
                       ? 0
                       : std::max(0, std::atoi(params.substr(sep + 1).c_str()) - 1);
        } else if (final == 'J' && params == "2") {
            std::fill(cells_.begin(), cells_.end(), ' ');
            row_ = col_ = 0;
        } else if (final == 'K' && params == "2" &&
                   row_ >= 0 && row_ < rows_) {
            std::fill(cells_.begin() + static_cast<size_t>(row_) * cols_,
                      cells_.begin() + static_cast<size_t>(row_ + 1) * cols_, ' ');
        }
    }
};

}  // namespace

int main() {
    ::setenv("NO_COLOR", "1", 1);
    ::setenv("LINES", "10", 1);
    ::setenv("COLUMNS", "12", 1);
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
        UI ui(terminal);
        const std::string message = "This is a fairly long conversation sentence that must wrap";
        ui.append(message);
        ui.redraw();

        CapturedScreen narrow(10, 12);
        narrow.apply(read_capture(capture_fd));
        bool narrow_wrapped = true;
        std::string narrow_text;
        for (int row = 1; row < 8; ++row) {
            narrow_text += narrow.row(row);
            if (narrow.row(row).find("This is a fairly long conversation") != std::string::npos)
                narrow_wrapped = false;
        }
        check(narrow_wrapped && narrow_text.find("conversation") != std::string::npos,
              "message is visible and wraps at the initial narrow width");

        ::ftruncate(capture_fd, 0);
        ::lseek(capture_fd, 0, SEEK_SET);
        ::setenv("COLUMNS", "40", 1);
        ui.on_resize();

        CapturedScreen wide(10, 40);
        wide.apply(read_capture(capture_fd));
        bool reflowed = false;
        for (int row = 1; row < 8; ++row) {
            if (wide.row(row).find("This is a fairly long conversation") != std::string::npos)
                reflowed = true;
        }
        check(reflowed, "resize reflows the original conversation text");
    }

    ::dup2(saved_stdout, STDOUT_FILENO);
    ::close(saved_stdout);
    ::fclose(capture);
    std::cout << (failures == 0 ? "All tests passed\n" :
                  "Tests failed: " + std::to_string(failures) + "\n");
    return failures == 0 ? 0 : 1;
}
