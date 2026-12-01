#include "terminal.hpp"
#include "util.hpp"
#include <algorithm>
#include <array>
#include <unistd.h>
#include <csignal>
#include <cstring>
#include <cstdio>
#include <cstdlib>

namespace {

constexpr uint16_t kAttrBold = 1u << 0;
constexpr uint16_t kAttrDim = 1u << 1;
constexpr uint16_t kAttrUnderline = 1u << 2;
constexpr uint16_t kAttrReverse = 1u << 3;
constexpr uint16_t kColorShift = 4;
constexpr uint16_t kColorMask = 7u << kColorShift;

}  // namespace

std::atomic<bool> Terminal::got_sigint{false};
std::atomic<bool> Terminal::got_sigterm{false};
std::atomic<bool> Terminal::got_sigwinch{false};
std::atomic<int>  Terminal::sigint_count{0};

static void on_signal(int sig) {
    if (sig == SIGINT) {
        Terminal::got_sigint.store(true);
        Terminal::sigint_count.fetch_add(1);
    } else if (sig == SIGTERM) {
        Terminal::got_sigterm.store(true);
    } else if (sig == SIGWINCH) {
        Terminal::got_sigwinch.store(true);
    }
}

Terminal::Terminal() {
    update_size();
}

Terminal::~Terminal() {
    restore();
}

void Terminal::install_signal_handlers() {
    struct sigaction sa{};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;  // do not restart syscalls – we want EINTR

    sigaction(SIGINT,  &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGWINCH, &sa, nullptr);

    signal(SIGTSTP, SIG_IGN);  // never suspend into a bad state
}

bool Terminal::enter_raw() {
    if (!isatty(STDIN_FILENO)) return false;
    if (tcgetattr(STDIN_FILENO, &orig_) != 0) return false;
    has_orig_ = true;

    // Non-canonical, no echo, no signal chars (Ctrl-C is handled in-app).
    struct termios raw = orig_;
    raw.c_lflag &= ~(ICANON | ECHO | ECHOE | ECHOK | ECHONL | ISIG | IEXTEN);
    raw.c_iflag &= ~(IXON | ICRNL | INLCR | IGNCR | BRKINT | INPCK | ISTRIP);
    raw.c_oflag &= ~(OPOST);
    raw.c_cflag |= CS8;
    raw.c_cc[VMIN]  = 0;   // non-blocking read
    raw.c_cc[VTIME] = 1;   // 100ms timeout

    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) return false;
    raw_ = true;
    return true;
}

void Terminal::restore() {
    if (has_orig_) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig_);
        has_orig_ = false;
    }
    if (raw_) {
        // Restore cursor/attrs. Under NO_COLOR nothing styling-related was
        // written, so the attr reset is omitted.
        const char* seq = util::no_color() ? "\033[?25h\033[r"
                                           : "\033[0m\033[?25h\033[r";
        ::write(STDOUT_FILENO, seq, std::strlen(seq));
        raw_ = false;
    }
}

void Terminal::enter_alt_screen() {
    if (!isatty(STDOUT_FILENO)) return;
    write("\033[?1049h");
    alt_ = true;
}

void Terminal::leave_alt_screen() {
    if (!alt_) return;
    write("\033[?1049l");  // restores the pre-alt screen + saved cursor
    alt_ = false;
}

void Terminal::update_size() {
    const int old_rows = rows_;
    const int old_cols = cols_;
    struct winsize ws{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0 && ws.ws_col > 0) {
        rows_ = ws.ws_row;
        cols_ = ws.ws_col;
    } else {
        const char* r = std::getenv("LINES");  // fallback when the ioctl fails
        const char* c = std::getenv("COLUMNS");
        if (r) rows_ = std::atoi(r);
        if (c) cols_ = std::atoi(c);
        if (rows_ < 1) rows_ = 24;
        if (cols_ < 1) cols_ = 80;
    }
    if (rows_ != old_rows || cols_ != old_cols) invalidate_frame();
}

void Terminal::write(const std::string& s) {
    write(s.data(), s.size());
}

void Terminal::write(const char* s, size_t n) {
    if (frame_active_) {
        capture_write(s, n);
        return;
    }
    if (n > 0) invalidate_frame();
    write_raw(s, n);
}

void Terminal::write_raw(const char* s, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t w = ::write(STDOUT_FILENO, s + off, n - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            break;
        }
        off += static_cast<size_t>(w);
    }
}

void Terminal::begin_frame() {
    if (frame_active_) return;
    const size_t cells = static_cast<size_t>(std::max(1, rows_)) *
                         static_cast<size_t>(std::max(1, cols_));
    if (back_.size() != cells) back_.resize(cells);
    std::fill(back_.begin(), back_.end(), ScreenCell{});
    frame_active_ = true;
    frame_cursor_row_ = 0;
    frame_cursor_col_ = 0;
    frame_style_ = 0;
    frame_cursor_visible_ = true;
}

void Terminal::end_frame() {
    if (!frame_active_) return;
    frame_active_ = false;
    flush_frame();
}

void Terminal::invalidate_frame() {
    frame_valid_ = false;
    physical_cursor_valid_ = false;
    physical_visibility_valid_ = false;
}

void Terminal::invalidate_screen() {
    invalidate_frame();
}

void Terminal::clear_frame() {
    std::fill(back_.begin(), back_.end(), ScreenCell{});
}

std::string Terminal::sgr_for_style(uint16_t style) {
    std::string params;
    auto add = [&params](int code) {
        if (!params.empty()) params += ';';
        params += std::to_string(code);
    };
    if (style & kAttrBold) add(1);
    if (style & kAttrDim) add(2);
    if (style & kAttrUnderline) add(4);
    if (style & kAttrReverse) add(7);
    uint16_t color = (style & kColorMask) >> kColorShift;
    if (color > 0) add(29 + color);  // 1..7 maps to SGR 30..36
    if (params.empty()) return "\033[0m";
    return "\033[" + params + "m";
}

void Terminal::put_glyph(const std::string& glyph, int width) {
    if (frame_cursor_row_ < 0 || frame_cursor_row_ >= rows_ ||
        frame_cursor_col_ < 0 || frame_cursor_col_ >= cols_)
        return;

    size_t index = static_cast<size_t>(frame_cursor_row_) *
                   static_cast<size_t>(cols_) +
                   static_cast<size_t>(frame_cursor_col_);
    if (width <= 0) {
        int col = frame_cursor_col_ - 1;
        while (col >= 0 &&
               back_[static_cast<size_t>(frame_cursor_row_) *
                         static_cast<size_t>(cols_) +
                     static_cast<size_t>(col)].continuation)
            --col;
        if (col >= 0) {
            ScreenCell& previous =
                back_[static_cast<size_t>(frame_cursor_row_) *
                          static_cast<size_t>(cols_) +
                      static_cast<size_t>(col)];
            previous.glyph += glyph;
        }
        return;
    }

    width = std::min(width, cols_ - frame_cursor_col_);
    back_[index] = {glyph, frame_style_, false};
    for (int i = 1; i < width; ++i)
        back_[index + static_cast<size_t>(i)] = {"", frame_style_, true};
    frame_cursor_col_ = std::min(cols_, frame_cursor_col_ + width);
}

void Terminal::process_csi(std::string_view params, char final) {
    if (!params.empty() && params.front() == '?') {
        if (final == 'h' && params == "?25") frame_cursor_visible_ = true;
        else if (final == 'l' && params == "?25") frame_cursor_visible_ = false;
        return;
    }

    std::array<int, 16> values{};
    size_t count = 0;
    int parsed = 0;
    bool has_digits = false;
    for (char c : params) {
        if (c == ';') {
            if (count < values.size()) values[count++] = has_digits ? parsed : 0;
            parsed = 0;
            has_digits = false;
        } else if (c >= '0' && c <= '9') {
            has_digits = true;
            parsed = std::min(parsed * 10 + (c - '0'), 10000);
        }
    }
    if (!params.empty() && count < values.size())
        values[count++] = has_digits ? parsed : 0;
    auto value = [&values, count](size_t index, int fallback) {
        return index < count && values[index] != 0 ? values[index] : fallback;
    };

    if (final == 'H' || final == 'f') {
        frame_cursor_row_ = std::clamp(value(0, 1) - 1, 0, std::max(0, rows_ - 1));
        frame_cursor_col_ = std::clamp(value(1, 1) - 1, 0, std::max(0, cols_ - 1));
    } else if (final == 'K') {
        if (rows_ < 1 || cols_ < 1 || frame_cursor_row_ < 0 ||
            frame_cursor_row_ >= rows_)
            return;
        int mode = value(0, 0);
        int first = mode == 1 ? 0 : frame_cursor_col_;
        int last = mode == 0 ? cols_ - 1 :
                   mode == 1 ? frame_cursor_col_ : cols_ - 1;
        if (mode == 2) first = 0;
        for (int col = first; col <= last; ++col) {
            back_[static_cast<size_t>(frame_cursor_row_) *
                      static_cast<size_t>(cols_) +
                  static_cast<size_t>(col)] = ScreenCell{};
        }
    } else if (final == 'J') {
        int mode = value(0, 0);
        if (mode == 2) {
            clear_frame();
        } else {
            int begin = frame_cursor_row_ * cols_ + frame_cursor_col_;
            int end = rows_ * cols_;
            if (mode == 1) {
                begin = 0;
                end = frame_cursor_row_ * cols_ + frame_cursor_col_ + 1;
            }
            for (int i = begin; i < end; ++i)
                back_[static_cast<size_t>(i)] = ScreenCell{};
        }
    } else if (final == 'm') {
        if (count == 0) frame_style_ = 0;
        for (size_t i = 0; i < count; ++i) {
            int code = values[i];
            if (code == 0) frame_style_ = 0;
            else if (code == 1) frame_style_ |= kAttrBold;
            else if (code == 2) frame_style_ |= kAttrDim;
            else if (code == 4) frame_style_ |= kAttrUnderline;
            else if (code == 7) frame_style_ |= kAttrReverse;
            else if (code == 22) frame_style_ &= ~(kAttrBold | kAttrDim);
            else if (code == 24) frame_style_ &= ~kAttrUnderline;
            else if (code == 27) frame_style_ &= ~kAttrReverse;
            else if (code == 39) frame_style_ &= ~kColorMask;
            else if (code >= 30 && code <= 36) {
                frame_style_ &= ~kColorMask;
                frame_style_ |= static_cast<uint16_t>(code - 29) << kColorShift;
            }
        }
    }
}

void Terminal::capture_write(const char* s, size_t n) {
    std::string_view text(s, n);
    size_t i = 0;
    while (i < text.size()) {
        if (static_cast<unsigned char>(text[i]) == 0x1B && i + 1 < text.size() &&
            text[i + 1] == '[') {
            size_t end = i + 2;
            while (end < text.size() &&
                   !(static_cast<unsigned char>(text[end]) >= 0x40 &&
                     static_cast<unsigned char>(text[end]) <= 0x7E))
                ++end;
            if (end < text.size()) {
                process_csi(text.substr(i + 2, end - (i + 2)), text[end]);
                i = end + 1;
                continue;
            }
        }

        unsigned char c = static_cast<unsigned char>(text[i]);
        if (c == '\r') {
            frame_cursor_col_ = 0;
            ++i;
            continue;
        }
        if (c == '\n') {
            frame_cursor_row_ = std::min(rows_, frame_cursor_row_ + 1);
            ++i;
            continue;
        }
        if (c == '\b') {
            frame_cursor_col_ = std::max(0, frame_cursor_col_ - 1);
            ++i;
            continue;
        }
        if (c == '\t') {
            int spaces = 8 - (frame_cursor_col_ % 8);
            for (int k = 0; k < spaces; ++k) put_glyph(" ", 1);
            ++i;
            continue;
        }
        if (c < 0x20 || c == 0x7F) {
            ++i;
            continue;
        }

        size_t length = 1;
        if ((c & 0xE0) == 0xC0) length = 2;
        else if ((c & 0xF0) == 0xE0) length = 3;
        else if ((c & 0xF8) == 0xF0) length = 4;
        if (i + length > text.size()) length = 1;
        std::string glyph(text.substr(i, length));
        int width = length == 1 && c < 0x80
                        ? 1
                        : static_cast<int>(util::utf8_display_width(glyph));
        put_glyph(glyph, width);
        i += length;
    }
}

void Terminal::flush_frame() {
    const size_t expected = static_cast<size_t>(std::max(1, rows_)) *
                            static_cast<size_t>(std::max(1, cols_));
    if (back_.size() != expected) back_.resize(expected);
    if (!frame_valid_) {
        const char* clear = "\033[H\033[2J";
        write_raw(clear, std::strlen(clear));
        write_raw("\033[0m", 4);
        front_.assign(expected, ScreenCell{});
        frame_valid_ = true;
        physical_cursor_row_ = 0;
        physical_cursor_col_ = 0;
        physical_cursor_valid_ = true;
        physical_visibility_valid_ = false;
    }
    if (front_.size() != expected) front_.assign(expected, ScreenCell{});

    bool wrote_cells = false;
    for (int row = 0; row < rows_; ++row) {
        const size_t row_start = static_cast<size_t>(row) *
                                 static_cast<size_t>(cols_);
        int col = 0;
        while (col < cols_) {
            size_t index = row_start + static_cast<size_t>(col);
            if (front_[index] == back_[index]) {
                ++col;
                continue;
            }

            int first = col;
            int last = col;
            while (last < cols_ &&
                   front_[row_start + static_cast<size_t>(last)] !=
                       back_[row_start + static_cast<size_t>(last)])
                ++last;
            // A changed continuation cell must be emitted along with its
            // leading wide character, never from the middle of a glyph.
            while (first > 0 &&
                   (front_[row_start + static_cast<size_t>(first)].continuation ||
                    back_[row_start + static_cast<size_t>(first)].continuation))
                --first;

            char cursor[32];
            int count = std::snprintf(cursor, sizeof(cursor), "\033[%d;%dH",
                                      row + 1, first + 1);
            if (count > 0) write_raw(cursor, static_cast<size_t>(count));
            write_raw("\033[0m", 4);

            uint16_t active_style = 0;
            for (int c = first; c < last; ++c) {
                const ScreenCell& cell = back_[row_start + static_cast<size_t>(c)];
                if (cell.continuation) continue;
                if (cell.style != active_style) {
                    // SGR setters are additive. Reset first so moving from
                    // dim text to cyan code, for example, does not leave both
                    // attributes active on the next span.
                    write_raw("\033[0m", 4);
                    if (cell.style != 0) {
                        std::string sgr = sgr_for_style(cell.style);
                        write_raw(sgr.data(), sgr.size());
                    }
                    active_style = cell.style;
                }
                const std::string& glyph = cell.glyph.empty() ? std::string(" ") : cell.glyph;
                write_raw(glyph.data(), glyph.size());
            }
            write_raw("\033[0m", 4);
            physical_cursor_valid_ = false;
            wrote_cells = true;
            col = last;
        }
    }

    int target_row = std::clamp(frame_cursor_row_, 0, std::max(0, rows_ - 1));
    int target_col = std::clamp(frame_cursor_col_, 0, std::max(0, cols_ - 1));
    if (wrote_cells || !physical_cursor_valid_ ||
        physical_cursor_row_ != target_row || physical_cursor_col_ != target_col) {
        char cursor[32];
        int count = std::snprintf(cursor, sizeof(cursor), "\033[%d;%dH",
                                  target_row + 1, target_col + 1);
        if (count > 0) write_raw(cursor, static_cast<size_t>(count));
        physical_cursor_row_ = target_row;
        physical_cursor_col_ = target_col;
        physical_cursor_valid_ = true;
    }
    if (!physical_visibility_valid_ ||
        physical_cursor_visible_ != frame_cursor_visible_) {
        const char* visibility = frame_cursor_visible_ ? "\033[?25h" : "\033[?25l";
        write_raw(visibility, std::strlen(visibility));
        physical_cursor_visible_ = frame_cursor_visible_;
        physical_visibility_valid_ = true;
    }

    front_.swap(back_);
    frame_valid_ = true;
}

void Terminal::clear_screen() {
    write("\033[H\033[2J");
}

void Terminal::clear_line() {
    write("\033[2K");
}

void Terminal::move_cursor(int row, int col) {
    char buf[32];
    int n = std::snprintf(buf, sizeof(buf), "\033[%d;%dH", row, col);
    if (n > 0) write(buf, static_cast<size_t>(n));
}

void Terminal::hide_cursor() {
    write("\033[?25l");
}

void Terminal::show_cursor() {
    write("\033[?25h");
}

void Terminal::reset_attrs() {
    write("\033[0m");
}
