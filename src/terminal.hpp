#pragma once

#include <termios.h>
#include <sys/ioctl.h>
#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// Raw TTY control for Linux virtual consoles (TERM=linux) and SSH.
// Restores settings on exit / signal.

class Terminal {
public:
    Terminal();
    ~Terminal();

    // Enter raw mode (non-canonical, no echo)
    bool enter_raw();
    // Restore original settings
    void restore();

    // Alternate screen buffer (DECSET/DECRST 1049): lets leave_alt_screen()
    // restore the console content that preceded lumen. Ignored by older
    // kernels, where the UI's exit dump rebuilds the screen instead.
    void enter_alt_screen();
    void leave_alt_screen();

    int rows() const { return rows_; }
    int cols() const { return cols_; }

    void update_size();  // call on SIGWINCH

    // ANSI helpers (VT100-safe)
    void clear_screen();
    void clear_line();
    void move_cursor(int row, int col);  // 1-based
    void hide_cursor();
    void show_cursor();

    // Write to stdout (handles partial writes)
    void write(const std::string& s);
    void write(const char* s, size_t n);

    void reset_attrs();

    // Capture the UI's usual terminal drawing commands into a back buffer,
    // then emit only cells that differ from the last presented frame.
    void begin_frame();
    void end_frame();
    void invalidate_screen();

    // Signal-safe flag: set by signal handlers
    static std::atomic<bool> got_sigint;
    static std::atomic<bool> got_sigterm;
    static std::atomic<bool> got_sigwinch;
    static std::atomic<int>  sigint_count;

    static void install_signal_handlers();

private:
    struct ScreenCell {
        std::string glyph = " ";
        uint16_t style = 0;
        bool continuation = false;

        bool operator==(const ScreenCell& other) const {
            return glyph == other.glyph && style == other.style &&
                   continuation == other.continuation;
        }
        bool operator!=(const ScreenCell& other) const { return !(*this == other); }
    };

    struct termios orig_{};
    bool raw_ = false;
    bool has_orig_ = false;
    bool alt_ = false;
    int rows_ = 24;
    int cols_ = 80;
    std::vector<ScreenCell> front_;
    std::vector<ScreenCell> back_;
    bool frame_active_ = false;
    bool frame_valid_ = false;
    int frame_cursor_row_ = 0;
    int frame_cursor_col_ = 0;
    uint16_t frame_style_ = 0;
    bool frame_cursor_visible_ = true;
    int physical_cursor_row_ = 0;
    int physical_cursor_col_ = 0;
    bool physical_cursor_valid_ = false;
    bool physical_cursor_visible_ = true;
    bool physical_visibility_valid_ = false;

    void write_raw(const char* s, size_t n);
    void capture_write(const char* s, size_t n);
    void process_csi(std::string_view params, char final);
    void put_glyph(const std::string& glyph, int width);
    void clear_frame();
    void flush_frame();
    void invalidate_frame();
    static std::string sgr_for_style(uint16_t style);
};
