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
          cells_(static_cast<size_t>(rows) * static_cast<size_t>(cols), ' '),
          styles_(static_cast<size_t>(rows) * static_cast<size_t>(cols), 0) {}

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
                {
                    const size_t index = static_cast<size_t>(row_) *
                                             static_cast<size_t>(cols_) +
                                         static_cast<size_t>(col_);
                    cells_[index] = static_cast<char>(c);
                    styles_[index] = style_;
                }
                ++col_;
            }
        }
    }

    std::string row(int index) const {
        return cells_.substr(static_cast<size_t>(index) * static_cast<size_t>(cols_),
                             static_cast<size_t>(cols_));
    }
    int style_at(int row, int col) const {
        return styles_[static_cast<size_t>(row) * static_cast<size_t>(cols_) +
                       static_cast<size_t>(col)];
    }
    bool contains_text_with_style(const std::string& text, int style) const {
        for (int row = 0; row < rows_; ++row) {
            std::string current = this->row(row);
            size_t at = current.find(text);
            if (at == std::string::npos) continue;
            bool matches = true;
            for (size_t i = 0; i < text.size(); ++i) {
                if (style_at(row, static_cast<int>(at + i)) != style) {
                    matches = false;
                    break;
                }
            }
            if (matches) return true;
        }
        return false;
    }

private:
    int rows_;
    int cols_;
    int row_ = 0;
    int col_ = 0;
    int style_ = 0;
    std::string cells_;
    std::vector<int> styles_;

    void apply_csi(const std::string& params, char final) {
        if (final == 'H' || final == 'f') {
            size_t sep = params.find(';');
            row_ = std::max(0, std::atoi(params.substr(0, sep).c_str()) - 1);
            col_ = sep == std::string::npos
                       ? 0
                       : std::max(0, std::atoi(params.substr(sep + 1).c_str()) - 1);
        } else if (final == 'J' && params == "2") {
            std::fill(cells_.begin(), cells_.end(), ' ');
            std::fill(styles_.begin(), styles_.end(), 0);
            row_ = col_ = 0;
        } else if (final == 'K' && params == "2" &&
                   row_ >= 0 && row_ < rows_) {
            size_t begin = static_cast<size_t>(row_) * static_cast<size_t>(cols_);
            std::fill(cells_.begin() + begin, cells_.begin() + begin + cols_, ' ');
            std::fill(styles_.begin() + begin, styles_.begin() + begin + cols_, 0);
        } else if (final == 'm') {
            size_t begin = 0;
            while (begin <= params.size()) {
                size_t end = params.find(';', begin);
                int code = std::atoi(params.substr(begin, end - begin).c_str());
                if (code == 0) style_ = 0;
                else if (code == 1) style_ |= 0x100;
                else if (code == 2) style_ |= 0x200;
                else if (code == 4) style_ |= 0x400;
                else if (code == 7) style_ |= 0x800;
                else if (code >= 30 && code <= 36)
                    style_ = (style_ & ~0x7F) | code;
                if (end == std::string::npos) break;
                begin = end + 1;
            }
        }
    }
};

}  // namespace

int main() {
    ::setenv("NO_COLOR", "", 1);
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

        ui.append_markdown("[linked](https://example.com) plain text following the link");
        ui.redraw();
        CapturedScreen styled(10, 40);
        styled.apply(read_capture(capture_fd));
        bool style_isolated = false;
        for (int row = 1; row < 8; ++row) {
            std::string text = styled.row(row);
            size_t linked = text.find("linked");
            size_t plain = text.find("plain");
            if (linked != std::string::npos && plain != std::string::npos) {
                style_isolated = styled.style_at(row, static_cast<int>(linked)) ==
                                     (0x400 | 34) &&
                                 styled.style_at(row, static_cast<int>(plain)) == 0;
            }
        }
        check(style_isolated, "Markdown link styling resets before following text");

        ::ftruncate(capture_fd, 0);
        ::lseek(capture_fd, 0, SEEK_SET);
        ::setenv("COLUMNS", "12", 1);
        ui.on_resize();
        CapturedScreen styled_narrow(10, 12);
        styled_narrow.apply(read_capture(capture_fd));
        bool link_stays_styled = false;
        for (int row = 1; row < 8; ++row) {
            std::string text = styled_narrow.row(row);
            size_t linked = text.find("linked");
            if (linked != std::string::npos && linked < 12)
                link_stays_styled = styled_narrow.style_at(row, static_cast<int>(linked)) ==
                                    (0x400 | 34);
        }
        check(link_stays_styled, "Markdown link style remains isolated after reflow");

        ui.clear_conversation();
        ui.set_markdown(true);
        const std::string thought = "dim before `cyan code` dim after";
        ui.begin_stream(STYLE_DIM);
        ui.stream_token(thought);
        ui.end_stream();
        ui.redraw();
        CapturedScreen thinking_narrow(10, 12);
        thinking_narrow.apply(read_capture(capture_fd));
        bool narrow_thinking_styles =
            thinking_narrow.contains_text_with_style("dim before", 0x200) &&
            thinking_narrow.contains_text_with_style("cyan", 36) &&
            thinking_narrow.contains_text_with_style("code", 36) &&
            thinking_narrow.contains_text_with_style("dim after", 0x200);
        check(narrow_thinking_styles,
              "thinking line resets dim and cyan styles without resizing");

        ::ftruncate(capture_fd, 0);
        ::lseek(capture_fd, 0, SEEK_SET);
        ::setenv("COLUMNS", "40", 1);
        ui.on_resize();
        CapturedScreen thinking_wide(10, 40);
        thinking_wide.apply(read_capture(capture_fd));
        bool thinking_styles_isolated =
            thinking_wide.contains_text_with_style("dim before", 0x200) &&
            thinking_wide.contains_text_with_style("cyan", 36) &&
            thinking_wide.contains_text_with_style("code", 36) &&
            thinking_wide.contains_text_with_style("dim after", 0x200);
        check(thinking_styles_isolated,
              "thinking dim text and cyan code remain isolated after reflow");

        ::ftruncate(capture_fd, 0);
        ::lseek(capture_fd, 0, SEEK_SET);
        ui.clear_conversation();
        ui.begin_live_output();
        ui.live_output("line\r\nprogress\r\x1b[2KDone!\n\x1b[31mred\x1b[0m\n");
        ui.end_live_output();
        ui.redraw();
        CapturedScreen live_output(10, 40);
        live_output.apply(read_capture(capture_fd));
        bool line_visible = false;
        bool done_visible = false;
        bool progress_replaced = true;
        bool ansi_red = false;
        for (int row = 1; row < 8; ++row) {
            std::string text = live_output.row(row);
            if (text.find("line") != std::string::npos) line_visible = true;
            if (text.find("Done!") != std::string::npos) done_visible = true;
            if (text.find("progress") != std::string::npos) progress_replaced = false;
            size_t red = text.find("red");
            if (red != std::string::npos)
                ansi_red = live_output.style_at(row, static_cast<int>(red)) == 31;
        }
        check(line_visible && done_visible && progress_replaced,
              "live command output preserves CRLF and replaces carriage-return progress");
        check(ansi_red, "live command output converts ANSI SGR colors to UI styles");

        ::ftruncate(capture_fd, 0);
        ::lseek(capture_fd, 0, SEEK_SET);
        ui.set_input("first\n\nsecond");
        ui.redraw();
        const std::string restored_input = read_capture(capture_fd);
        check(restored_input.find("↵") != std::string::npos &&
                  restored_input.find('\n') == std::string::npos,
              "restored queued-message separators render safely in the input line");

        ::ftruncate(capture_fd, 0);
        ::lseek(capture_fd, 0, SEEK_SET);
        ui.set_working(true);
        ui.redraw();
        CapturedScreen spinner_before(10, 40);
        spinner_before.apply(read_capture(capture_fd));
        ::ftruncate(capture_fd, 0);
        ::lseek(capture_fd, 0, SEEK_SET);
        ::usleep(320 * 1000);
        ui.tick_spinner(false);  // token callbacks redraw the frame themselves
        ui.append("stream heartbeat");
        ui.redraw();
        CapturedScreen spinner_after(10, 40);
        spinner_after.apply(read_capture(capture_fd));
        check(spinner_before.row(8)[0] == '|' && spinner_after.row(8)[0] == '/',
              "spinner advances when streaming callbacks own the redraw");
        ui.set_working(false);
    }

    ::dup2(saved_stdout, STDOUT_FILENO);
    ::close(saved_stdout);
    ::fclose(capture);
    std::cout << (failures == 0 ? "All tests passed\n" :
                  "Tests failed: " + std::to_string(failures) + "\n");
    return failures == 0 ? 0 : 1;
}
