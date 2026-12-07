#include "ui.hpp"
#include "markdown.hpp"
#include "popup.hpp"
#include "util.hpp"
#include <algorithm>

namespace {

// SGR sequences for UiStyle. Only bold/dim and basic colours 31-36 (black and
// white are never used), which the Linux console renders; keeps every line
// compatible with TERM=linux.
// Returns an empty string under NO_COLOR, so write_styled emits plain text.
std::string sgr(int style) {
    if (util::no_color()) return "";
    std::string params;
    auto add = [&](const char* p) {
        if (!params.empty()) params += ';';
        params += p;
    };
    if (style & STYLE_BOLD) add("1");
    if (style & STYLE_DIM) add("2");
    if (style & STYLE_UNDERLINE) add("4");
    if (style & STYLE_REVERSE) add("7");
    if (style & STYLE_RED) add("31");
    if (style & STYLE_GREEN) add("32");
    if (style & STYLE_YELLOW) add("33");
    if (style & STYLE_BLUE) add("34");
    if (style & STYLE_MAGENTA) add("35");
    if (style & STYLE_CYAN) add("36");
    if (params.empty()) return "";
    return "\033[" + params + "m";
}

void write_styled(Terminal& t, int style, const std::string& text) {
    if (text.empty()) return;
    std::string seq = sgr(style);
    if (seq.empty()) {
        t.write(text);
        return;
    }
    t.write(seq);
    t.write(text);
    t.reset_attrs();
}

// Cut to terminal columns without splitting a UTF-8 sequence.
std::string utf8_prefix(const std::string& s, size_t n) {
    return util::utf8_prefix_columns(s, n);
}

// Number of terminal columns in a UTF-8 string.
size_t utf8_len(const std::string& s) {
    return util::utf8_display_width(s);
}

// Scrollback cap.
constexpr size_t kMaxLines = 5000;

constexpr uint64_t kMarqueeMs = 500;

struct StatusChar {
    std::string bytes;
    int style;
    size_t width;
};

size_t utf8_seq_len(unsigned char c) {
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

void push_status_chars(std::vector<StatusChar>& out, const std::string& s, int style) {
    size_t i = 0;
    while (i < s.size()) {
        size_t len = utf8_seq_len(static_cast<unsigned char>(s[i]));
        if (i + len > s.size()) len = 1;
        std::string bytes = s.substr(i, len);
        out.push_back({bytes, style, std::max<size_t>(1, util::utf8_display_width(bytes))});
        i += len;
    }
}

std::string input_window(const std::string& s, size_t cursor, size_t columns,
                        size_t& cursor_column) {
    struct Unit { size_t end; size_t width; std::string shown; };
    std::vector<Unit> units;
    for (size_t i = 0; i < s.size();) {
        size_t len = utf8_seq_len(static_cast<unsigned char>(s[i]));
        if (i + len > s.size()) len = 1;
        std::string part = s.substr(i, len);
        // Restored queued prompts can contain line breaks (the same separator
        // used when queued messages are batched). Show them visibly without
        // writing terminal control characters into the single-line editor.
        std::string shown = part == "\n" ? "↵" : part;
        size_t width = part == "\n" ? 1 : util::utf8_display_width(shown);
        units.push_back({i + len, width, std::move(shown)});
        i += len;
    }
    cursor = std::min(cursor, s.size());
    size_t cursor_idx = 0;
    while (cursor_idx < units.size() && units[cursor_idx].end <= cursor) ++cursor_idx;

    // Keep the cursor visible with a little room on its right where possible.
    size_t start_idx = cursor_idx;
    size_t left_width = 0;
    size_t left_budget = columns > 1 ? columns - 1 : 0;
    while (start_idx > 0 && left_width + units[start_idx - 1].width <= left_budget) {
        --start_idx;
        left_width += units[start_idx].width;
    }
    size_t end_idx = start_idx;
    size_t shown_width = 0;
    while (end_idx < units.size() &&
           shown_width + units[end_idx].width <= columns) {
        shown_width += units[end_idx].width;
        ++end_idx;
    }
    if (cursor_idx > end_idx) cursor_idx = end_idx;

    cursor_column = 0;
    for (size_t i = start_idx; i < cursor_idx; ++i) cursor_column += units[i].width;
    std::string out;
    for (size_t i = start_idx; i < end_idx; ++i) out += units[i].shown;
    return out;
}

std::string sanitize_text(const std::string& in) {
    const std::string valid = util::sanitize_utf8(in);
    std::string out;
    out.reserve(valid.size());
    size_t col = 0;
    size_t i = 0;
    while (i < valid.size()) {
        unsigned char c = static_cast<unsigned char>(valid[i]);
        if (c == '\n') {
            out.push_back('\n');
            col = 0;
            ++i;
            continue;
        }
        if (c == '\t') {
            size_t pad = 4 - (col % 4);
            out.append(pad, ' ');
            col += pad;
            ++i;
            continue;
        }
        if (c < 0x20 || c == 0x7F) {
            ++i;
            continue;
        }
        size_t len = utf8_seq_len(c);
        if (i + len > valid.size()) len = 1;
        uint32_t cp = c;
        if (len == 2) cp = ((c & 0x1F) << 6) | (static_cast<unsigned char>(valid[i + 1]) & 0x3F);
        else if (len == 3) cp = ((c & 0x0F) << 12) |
            ((static_cast<unsigned char>(valid[i + 1]) & 0x3F) << 6) |
            (static_cast<unsigned char>(valid[i + 2]) & 0x3F);
        else if (len == 4) cp = ((c & 0x07) << 18) |
            ((static_cast<unsigned char>(valid[i + 1]) & 0x3F) << 12) |
            ((static_cast<unsigned char>(valid[i + 2]) & 0x3F) << 6) |
            (static_cast<unsigned char>(valid[i + 3]) & 0x3F);
        if (cp >= 0x80 && cp <= 0x9F) { i += len; continue; }
        out.append(valid, i, len);
        col += util::utf8_display_width(valid.substr(i, len));
        i += len;
    }
    return out;
}

// Shared popup painting: one display line per item, no control characters.
std::string flatten_text(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == '\n' || c == '\r' || c == '\t') {
            out.push_back(' ');
            ++i;
            continue;
        }
        if (c < 0x20 || c == 0x7F) {
            ++i;
            continue;
        }
        size_t len = utf8_seq_len(c);
        if (i + len > s.size()) len = 1;
        out.append(s, i, len);
        i += len;
    }
    return out;
}

std::string fit_popup_text(const std::string& s, int cols) {
    std::string text = flatten_text(s);
    size_t avail = static_cast<size_t>(std::max(4, cols - 4));
    if (utf8_len(text) > avail)
        text = utf8_prefix(text, avail > 3 ? avail - 3 : 0) + "...";
    return text;
}

void paint_popup_rule(Terminal& term, int row, int cols, const std::string& label) {
    term.move_cursor(row, 1);
    term.clear_line();
    std::string top = "[ " + label + " ]-";
    if (top.size() < static_cast<size_t>(cols))
        top += std::string(static_cast<size_t>(cols) - top.size(), '-');
    write_styled(term, STYLE_DIM, utf8_prefix(top, static_cast<size_t>(cols)));
}

int map_md_style(int st, bool dim = false) {
    int r = STYLE_NORMAL;
    if (st & md::BOLD) r |= STYLE_BOLD;
    if (st & md::ITALIC) r |= STYLE_YELLOW;
    if (st & md::STRIKE) r |= STYLE_DIM;
    // Highlighted inline code carries both CODE and CODE_BLOCK; keep its
    // syntax colour instead of giving it the plain inline-code background.
    if ((st & md::CODE) && !(st & md::CODE_BLOCK)) r |= STYLE_REVERSE;
    if (st & md::HEADING) r |= STYLE_BOLD | STYLE_CYAN;
    if (st & md::LINK) r |= STYLE_UNDERLINE | STYLE_BLUE;
    if (st & md::QUOTE) r |= STYLE_DIM;
    if (st & md::MARKER) r |= STYLE_DIM;

    // Code syntax colours. Only seven usable console foregrounds, so
    // categories are spread across distinct ones, bold marks keywords, and
    // base text stays uncoloured.
    if (st & md::CODE_BLOCK) r |= STYLE_NORMAL;   // base code text: default fg
    if (st & md::SYN_KEYWORD) r |= STYLE_BOLD | STYLE_BLUE;
    if (st & md::SYN_CONSTANT) r |= STYLE_MAGENTA;
    if (st & md::SYN_TYPE) r |= STYLE_YELLOW;
    if (st & md::SYN_BUILTIN) r |= STYLE_GREEN;
    if (st & md::SYN_FUNCTION) r |= STYLE_BOLD | STYLE_CYAN;
    if (st & md::SYN_VARIABLE) r |= STYLE_NORMAL;
    if (st & md::SYN_STRING) r |= STYLE_RED;
    if (st & md::SYN_NUMBER) r |= STYLE_MAGENTA | STYLE_BOLD;
    if (st & md::SYN_COMMENT) r |= STYLE_DIM;
    if (st & md::SYN_OPERATOR) r |= STYLE_NORMAL;  // punctuation: uncoloured
    if (st & md::SYN_PREPROC) r |= STYLE_BOLD | STYLE_GREEN;
    if (st & md::SYN_ATTRIBUTE) r |= STYLE_YELLOW | STYLE_BOLD;

    // Thinking: same highlight, made to read recessed. SGR 2 cannot combine
    // with a colour on the Linux console (faint overrides the foreground,
    // greying everything), so coloured tokens lose bold (bright -> normal),
    // inline code is plain cyan instead of reverse, and the rest is dimmed.
    if (dim) {
        r &= ~STYLE_REVERSE;
        if (st & md::HEADING) {
            r = STYLE_DIM;  // no cyan tint: cyan is reserved for inline code
        } else if (st & md::CODE) {
            // Plain and language-tagged inline code both read as cyan; the
            // latter also carries syntax flags, which would leak yellow etc.
            r = STYLE_CYAN;
        } else {
            const int colored = STYLE_RED | STYLE_GREEN | STYLE_YELLOW |
                                STYLE_BLUE | STYLE_MAGENTA | STYLE_CYAN;
            if (r & colored)
                r &= ~(STYLE_BOLD | STYLE_DIM);
            else
                r |= STYLE_DIM;
        }
    }
    return r;
}

}  // namespace

UI::UI(Terminal& term) : term_(term) {}

void UI::set_status(const std::string& model, const std::string& session, const std::string& cwd) {
    auto clean = [](const std::string& s) {
        std::string v = sanitize_text(s);
        std::replace(v.begin(), v.end(), '\n', ' ');
        return v;
    };
    status_model_ = clean(model);
    status_session_ = clean(session);
    status_cwd_ = clean(cwd);
    marquee_offset_ = 0;
}

int UI::viewport_rows() const {
    return std::max(1, term_.rows() - 3);  // status + separator + input
}

void UI::push_lines(std::vector<DisplayLine> lines) {
    for (auto& l : lines) lines_.push_back(std::move(l));
    while (lines_.size() > kMaxLines) {
        lines_.pop_front();
        if (stream_base_ > 0) --stream_base_;  // indices shift with the pop
    }
}

void UI::wrap_and_push(const std::string& text, int style) {
    auto source = std::make_shared<ReflowSource>();
    source->kind = ReflowSource::Kind::Plain;
    source->text = text;
    source->style = style;
    push_source(std::move(source));
}

std::vector<DisplayLine> UI::render_source(const ReflowSource& source, int width) const {
    width = std::max(10, width);
    if (source.kind == ReflowSource::Kind::Markdown) {
        if (source.text.empty() && !source.empty_line_if_empty) return {};
        if (source.text.empty()) return {DisplayLine{}};
        return render_markdown(source.text, width, source.dim);
    }
    if (source.use_styled_spans) {
        if (source.styled_spans.empty() && !source.empty_line_if_empty) return {};
        return wrap_spans(source.styled_spans, width);
    }

    std::vector<DisplayLine> rendered;
    size_t start = 0;
    while (start <= source.text.size()) {
        size_t nl = source.text.find('\n', start);
        std::string line = nl == std::string::npos
                               ? source.text.substr(start)
                               : source.text.substr(start, nl - start);
        auto wrapped = wrap_spans({{line, source.style}}, width);
        for (auto& display_line : wrapped)
            rendered.push_back(std::move(display_line));
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    return rendered;
}

void UI::push_source(std::shared_ptr<ReflowSource> source) {
    auto rendered = render_source(*source, term_.cols());
    for (auto& display_line : rendered) display_line.source = source;
    push_lines(std::move(rendered));
}

void UI::reflow_lines() {
    std::deque<DisplayLine> reflowed;
    const int width = std::max(10, term_.cols());
    for (size_t i = 0; i < lines_.size();) {
        const auto& source = lines_[i].source;
        if (!source) {
            reflowed.push_back(lines_[i]);
            ++i;
            continue;
        }

        size_t end = i + 1;
        while (end < lines_.size() && lines_[end].source == source) ++end;
        auto rendered = render_source(*source, width);
        for (auto& display_line : rendered) {
            display_line.source = source;
            reflowed.push_back(std::move(display_line));
        }
        i = end;
    }

    while (reflowed.size() > kMaxLines) reflowed.pop_front();
    lines_.swap(reflowed);
    if (streaming_ && stream_source_) {
        stream_base_ = lines_.size();
        for (size_t i = 0; i < lines_.size(); ++i) {
            if (lines_[i].source == stream_source_) {
                stream_base_ = i;
                break;
            }
        }
    }
    const size_t max_scroll = lines_.size() > static_cast<size_t>(viewport_rows())
                                  ? lines_.size() - static_cast<size_t>(viewport_rows())
                                  : 0;
    scroll_offset_ = std::min(scroll_offset_, max_scroll);
}

std::vector<DisplayLine> UI::wrap_spans(const std::vector<Span>& spans, int width) const {
    std::vector<DisplayLine> out;
    if (width < 1) width = 1;

    struct Token {
        std::string text;
        int style;
        bool nl = false;
    };
    std::vector<Token> tokens;
    size_t tcol = 0;
    for (const auto& sp : spans) {
        size_t i = 0;
        while (i < sp.text.size()) {
            unsigned char c = static_cast<unsigned char>(sp.text[i]);
            if (c == '\n') {
                tokens.push_back({"", sp.style, true});
                tcol = 0;
                ++i;
                continue;
            }
            if (c == '\t') {
                size_t pad = 4 - (tcol % 4);  // expand to the next tab stop
                tokens.push_back({std::string(pad, ' '), sp.style, false});
                tcol += pad;
                ++i;
                continue;
            }
            if (c == ' ') {
                size_t j = i;
                while (j < sp.text.size() && sp.text[j] == ' ') ++j;
                tokens.push_back({std::string(j - i, ' '), sp.style, false});
                tcol += j - i;
                i = j;
                continue;
            }
            if (c < 0x20 || c == 0x7F) {  // controls never reach the terminal
                ++i;
                continue;
            }
            size_t len = utf8_seq_len(c);
            if (i + len > sp.text.size()) len = 1;
            tokens.push_back({sp.text.substr(i, len), sp.style, false});
            tcol += util::utf8_display_width(sp.text.substr(i, len));
            i += len;
        }
    }

    DisplayLine cur;
    int col = 0;
    int pending = 0;
    auto append = [&](const std::string& t, int style) {
        if (t.empty()) return;
        if (!cur.spans.empty() && cur.spans.back().style == style)
            cur.spans.back().text += t;
        else
            cur.spans.push_back({t, style});
    };
    auto newline = [&]() {
        out.push_back(std::move(cur));
        cur = DisplayLine{};
        col = 0;
        pending = 0;
    };
    auto emit_pending = [&]() {
        if (pending > 0 && col > 0) {
            append(std::string(static_cast<size_t>(pending), ' '), STYLE_NORMAL);
            col += pending;
        }
        pending = 0;
    };

    for (auto& t : tokens) {
        if (t.nl) {
            newline();
            continue;
        }
        if (t.text.find_first_not_of(' ') == std::string::npos) {
            pending += static_cast<int>(utf8_len(t.text));
            continue;
        }
        int len = static_cast<int>(utf8_len(t.text));
        if (col > 0 && col + pending + len > width) {
            newline();
            pending = 0;
        }
        emit_pending();
        if (col + len <= width) {
            append(t.text, t.style);
            col += len;
            continue;
        }
        size_t k = 0;
        while (k < t.text.size()) {
            size_t l = utf8_seq_len(static_cast<unsigned char>(t.text[k]));
            if (k + l > t.text.size()) l = 1;
            int cw = static_cast<int>(util::utf8_display_width(t.text.substr(k, l)));
            if (col + cw > width) newline();
            append(t.text.substr(k, l), t.style);
            col += cw;
            k += l;
        }
    }
    out.push_back(std::move(cur));
    return out;
}

std::vector<DisplayLine> UI::render_markdown(const std::string& text, int width, bool dim) const {
    auto lines = md::render(sanitize_text(text), std::max(10, width));
    std::vector<DisplayLine> out;
    out.reserve(lines.size());
    for (auto& l : lines) {
        DisplayLine dl;
        for (auto& sp : l) dl.spans.push_back({sp.text, map_md_style(sp.style, dim)});
        out.push_back(std::move(dl));
    }
    return out;
}

void UI::append(const std::string& text, int style) {
    size_t start = 0;
    while (start <= text.size()) {
        size_t nl = text.find('\n', start);
        std::string line = (nl == std::string::npos)
            ? text.substr(start)
            : text.substr(start, nl - start);
        wrap_and_push(line, style);
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
}

void UI::append_markdown(const std::string& text) {
    auto source = std::make_shared<ReflowSource>();
    source->kind = ReflowSource::Kind::Markdown;
    source->text = text;
    push_source(std::move(source));
}

void UI::append_thinking(const std::string& text) {
    if (markdown_) {
        auto source = std::make_shared<ReflowSource>();
        source->kind = ReflowSource::Kind::Markdown;
        source->text = text;
        source->dim = true;
        push_source(std::move(source));
    } else {
        append(text, STYLE_DIM);
    }
}

void UI::begin_stream(int style) {
    streaming_ = true;
    stream_style_ = style;
    stream_acc_.clear();
    stream_source_ = std::make_shared<ReflowSource>();
    stream_source_->kind = markdown_ ? ReflowSource::Kind::Markdown
                                     : ReflowSource::Kind::Plain;
    stream_source_->style = style;
    stream_source_->dim = style == STYLE_DIM;
    stream_source_->empty_line_if_empty = true;
    lines_.push_back(DisplayLine{{}, stream_source_});
    // stream_token() pops back to this line before re-wrapping.
    stream_base_ = lines_.size() - 1;
    while (lines_.size() > kMaxLines) {
        lines_.pop_front();
        if (stream_base_ > 0) --stream_base_;
    }
    stream_last_render_ms_ = util::steady_ms();
}

void UI::stream_token(const std::string& tok) {
    if (!streaming_) {
        begin_stream();
    }
    stream_acc_ += tok;
    // Tokens can arrive much faster than the terminal can display them. Limit
    // full-history parsing/wrapping to the UI refresh cadence; end_stream()
    // always performs the final exact render.
    uint64_t now = util::steady_ms();
    if (now - stream_last_render_ms_ < 80) return;
    stream_last_render_ms_ = now;
    // Render Markdown live: the parser is safe on partial input (an unclosed
    // fence renders as code, half-typed emphasis stays literal), so the layout
    // never jumps. Thinking blocks use the same renderer with dim.
    stream_source_->text = stream_acc_;
    std::vector<DisplayLine> wrapped = render_source(*stream_source_, term_.cols());
    while (lines_.size() > stream_base_) lines_.pop_back();
    for (auto& dl : wrapped) {
        dl.source = stream_source_;
        lines_.push_back(std::move(dl));
    }
    if (lines_.empty()) lines_.push_back(DisplayLine{});
    while (lines_.size() > kMaxLines) {
        lines_.pop_front();
        if (stream_base_ > 0) --stream_base_;
    }
}

void UI::end_stream() {
    if (streaming_ || !stream_acc_.empty()) {
        // Final render includes tokens skipped by throttling and closes any
        // still-open Markdown fence cleanly.
        if (!stream_source_) {
            stream_source_ = std::make_shared<ReflowSource>();
            stream_source_->kind = markdown_ ? ReflowSource::Kind::Markdown
                                              : ReflowSource::Kind::Plain;
            stream_source_->style = stream_style_;
            stream_source_->dim = stream_style_ == STYLE_DIM;
            stream_source_->empty_line_if_empty = true;
        }
        stream_source_->text = stream_acc_;
        std::vector<DisplayLine> rendered = render_source(*stream_source_, term_.cols());
        while (lines_.size() > stream_base_) lines_.pop_back();
        for (auto& dl : rendered) {
            dl.source = stream_source_;
            lines_.push_back(std::move(dl));
        }
        while (lines_.size() > kMaxLines) {
            lines_.pop_front();
            if (stream_base_ > 0) --stream_base_;
        }
    }
    streaming_ = false;
    stream_acc_.clear();
    stream_source_.reset();
}

void UI::begin_live_output() {
    if (live_output_active_) end_live_output();
    live_output_active_ = true;
    live_output_pending_cr_ = false;
    live_output_escape_state_ = 0;
    live_output_escape_.clear();
    live_output_style_ = STYLE_NORMAL;
    new_live_output_line();
}

void UI::new_live_output_line() {
    live_output_line_ = std::make_shared<ReflowSource>();
    live_output_line_->kind = ReflowSource::Kind::Plain;
    live_output_line_->use_styled_spans = true;
    live_output_line_->empty_line_if_empty = true;
    live_output_line_rendered_ = false;
    live_output_line_dirty_ = false;
}

void UI::render_live_output_line() {
    if (!live_output_active_ || !live_output_line_ || !live_output_line_dirty_) return;
    if (live_output_line_rendered_) {
        while (!lines_.empty() && lines_.back().source == live_output_line_)
            lines_.pop_back();
    }
    auto rendered = render_source(*live_output_line_, term_.cols());
    for (auto& line : rendered) line.source = live_output_line_;
    push_lines(std::move(rendered));
    live_output_line_rendered_ = true;
    live_output_line_dirty_ = false;
}

void UI::clear_live_output_line() {
    if (!live_output_line_) return;
    if (live_output_line_rendered_) {
        while (!lines_.empty() && lines_.back().source == live_output_line_)
            lines_.pop_back();
    }
    live_output_line_->styled_spans.clear();
    live_output_line_rendered_ = false;
    live_output_line_dirty_ = true;
}

void UI::apply_live_output_sgr(const std::string& params) {
    std::vector<int> codes;
    size_t start = 0;
    while (start <= params.size()) {
        size_t end = params.find(';', start);
        std::string part = params.substr(start, end == std::string::npos
                                                   ? std::string::npos
                                                   : end - start);
        int value = 0;
        bool valid = true;
        for (char c : part) {
            if (c < '0' || c > '9') { valid = false; break; }
            value = value * 10 + (c - '0');
        }
        codes.push_back(valid ? value : -1);
        if (end == std::string::npos) break;
        start = end + 1;
    }
    if (codes.empty()) codes.push_back(0);

    constexpr int foreground = STYLE_RED | STYLE_GREEN | STYLE_YELLOW |
                               STYLE_BLUE | STYLE_MAGENTA | STYLE_CYAN;
    auto set_color = [this](int code) {
        live_output_style_ &= ~(STYLE_RED | STYLE_GREEN | STYLE_YELLOW |
                                STYLE_BLUE | STYLE_MAGENTA | STYLE_CYAN);
        if (code >= 90 && code <= 97) {
            live_output_style_ |= STYLE_BOLD;
            code -= 60;
        }
        switch (code) {
            case 31: live_output_style_ |= STYLE_RED; break;
            case 32: live_output_style_ |= STYLE_GREEN; break;
            case 33: live_output_style_ |= STYLE_YELLOW; break;
            case 34: live_output_style_ |= STYLE_BLUE; break;
            case 35: live_output_style_ |= STYLE_MAGENTA; break;
            case 36: live_output_style_ |= STYLE_CYAN; break;
            default: break;  // black/white map to the terminal default
        }
    };

    for (size_t i = 0; i < codes.size(); ++i) {
        const int code = codes[i];
        switch (code) {
            case 0: live_output_style_ = STYLE_NORMAL; break;
            case 1: live_output_style_ |= STYLE_BOLD; break;
            case 2: live_output_style_ |= STYLE_DIM; break;
            case 4: live_output_style_ |= STYLE_UNDERLINE; break;
            case 7: live_output_style_ |= STYLE_REVERSE; break;
            case 22: live_output_style_ &= ~(STYLE_BOLD | STYLE_DIM); break;
            case 24: live_output_style_ &= ~STYLE_UNDERLINE; break;
            case 27: live_output_style_ &= ~STYLE_REVERSE; break;
            case 39: live_output_style_ &= ~foreground; break;
            case 30: case 31: case 32: case 33:
            case 34: case 35: case 36: case 37:
            case 90: case 91: case 92: case 93:
            case 94: case 95: case 96: case 97:
                set_color(code);
                break;
            case 38: case 48:  // consume unsupported indexed/RGB color tuples
                if (i + 1 < codes.size()) {
                    if (codes[i + 1] == 5) i = std::min(i + 2, codes.size() - 1);
                    else if (codes[i + 1] == 2) i = std::min(i + 4, codes.size() - 1);
                }
                break;
            default: break;  // unsupported SGR attributes are safely ignored
        }
    }
}

void UI::live_output(const std::string& chunk) {
    if (!live_output_active_) begin_live_output();
    auto append_byte = [this](char c) {
        if (live_output_line_->styled_spans.empty() ||
            live_output_line_->styled_spans.back().style != live_output_style_) {
            live_output_line_->styled_spans.push_back({std::string(1, c),
                                                       live_output_style_});
        } else {
            live_output_line_->styled_spans.back().text.push_back(c);
        }
        live_output_line_dirty_ = true;
    };
    auto finish_line = [this]() {
        live_output_line_dirty_ = true;
        render_live_output_line();
        new_live_output_line();
    };

    for (unsigned char byte : chunk) {
        const char c = static_cast<char>(byte);
        if (live_output_escape_state_ == 1) {  // ESC prefix
            if (c == '[') {
                live_output_escape_state_ = 2;
                live_output_escape_.clear();
            } else if (c == ']' || c == 'P' || c == 'X' || c == '^' || c == '_') {
                live_output_escape_state_ = 3;  // OSC/DCS-style string; discard it
            } else if (c == '(' || c == ')' || c == '*' || c == '+' ||
                       c == '-' || c == '.' || c == '/' || c == '#') {
                live_output_escape_state_ = 5;  // two-byte designation sequence
            } else {
                live_output_escape_state_ = 0;  // consume other two-byte escapes
            }
            continue;
        }
        if (live_output_escape_state_ == 5) {
            live_output_escape_state_ = 0;
            continue;
        }
        if (live_output_escape_state_ == 2) {  // CSI
            if (byte >= 0x40 && byte <= 0x7e) {
                if (c == 'm') {
                    apply_live_output_sgr(live_output_escape_);
                } else if (c == 'K') {
                    int mode = 0;
                    if (!live_output_escape_.empty()) {
                        try { mode = std::stoi(live_output_escape_); }
                        catch (...) { mode = 0; }
                    }
                    if (mode == 2 || (mode == 0 && live_output_pending_cr_)) {
                        clear_live_output_line();
                        live_output_pending_cr_ = false;
                    }
                }
                live_output_escape_.clear();
                live_output_escape_state_ = 0;
            } else if (live_output_escape_.size() < 128) {
                live_output_escape_ += c;
            } else {
                live_output_escape_.clear();
                live_output_escape_state_ = 0;
            }
            continue;
        }
        if (live_output_escape_state_ == 3) {  // OSC/DCS payload
            if (byte == 0x07) live_output_escape_state_ = 0;
            else if (byte == 0x1b) live_output_escape_state_ = 4;
            continue;
        }
        if (live_output_escape_state_ == 4) {  // ESC inside OSC/DCS
            live_output_escape_state_ = c == '\\' ? 0 : 3;
            continue;
        }

        if (live_output_pending_cr_ && c == '\n') {
            live_output_pending_cr_ = false;
            finish_line();  // CRLF is one line ending; preserve the line
            continue;
        }
        if (c == '\r') {
            live_output_pending_cr_ = true;
            continue;
        }
        if (c == '\n') {
            live_output_pending_cr_ = false;
            finish_line();
            continue;
        }
        if (byte == 0x1b) {
            live_output_escape_state_ = 1;
            continue;
        }
        if (live_output_pending_cr_ &&
            ((byte >= 0x20 && byte != 0x7f) || c == '\t')) {
            clear_live_output_line();  // redraw progress text from column zero
            live_output_pending_cr_ = false;
        }
        if (byte >= 0x20 && byte != 0x7f) append_byte(c);
        else if (c == '\t') append_byte(c);  // wrap_spans expands tabs safely
    }
    render_live_output_line();
}

void UI::end_live_output() {
    if (!live_output_active_) return;
    render_live_output_line();
    live_output_active_ = false;
    live_output_pending_cr_ = false;
    live_output_escape_state_ = 0;
    live_output_escape_.clear();
    live_output_line_.reset();
    live_output_line_rendered_ = false;
    live_output_line_dirty_ = false;
    live_output_style_ = STYLE_NORMAL;
}

void UI::clear_conversation() {
    lines_.clear();
    stream_source_.reset();
    scroll_offset_ = 0;
    streaming_ = false;
    stream_acc_.clear();
    stream_base_ = 0;
}

void UI::scroll_up(int n) {
    int max_off = static_cast<int>(lines_.size()) - viewport_rows();
    if (max_off < 0) max_off = 0;
    scroll_offset_ = std::min(static_cast<size_t>(max_off), scroll_offset_ + static_cast<size_t>(n));
}

void UI::scroll_down(int n) {
    if (scroll_offset_ <= static_cast<size_t>(n)) scroll_offset_ = 0;
    else scroll_offset_ -= static_cast<size_t>(n);
}

void UI::scroll_page_up() { scroll_up(viewport_rows()); }
void UI::scroll_page_down() { scroll_down(viewport_rows()); }

void UI::set_input(const std::string& s) {
    input_ = s;
    cursor_ = s.size();
}

void UI::set_input(const std::string& s, size_t cursor) {
    input_ = s;
    cursor_ = std::min(cursor, s.size());
    while (cursor_ > 0 && cursor_ < input_.size() &&
           (static_cast<unsigned char>(input_[cursor_]) & 0xC0) == 0x80)
        --cursor_;
}

void UI::input_insert(uint32_t cp) {
    std::string u = utf8_from_cp(cp);
    if (u.empty()) return;
    input_.insert(cursor_, u);
    cursor_ += u.size();
}

void UI::input_backspace() {
    if (cursor_ == 0) return;
    // delete one UTF-8 char before cursor
    size_t i = cursor_;
    do { --i; } while (i > 0 && (static_cast<unsigned char>(input_[i]) & 0xC0) == 0x80);
    input_.erase(i, cursor_ - i);
    cursor_ = i;
}

void UI::input_delete() {
    if (cursor_ >= input_.size()) return;
    size_t i = cursor_;
    size_t len = 1;
    unsigned char c = static_cast<unsigned char>(input_[i]);
    if ((c & 0xE0) == 0xC0) len = 2;
    else if ((c & 0xF0) == 0xE0) len = 3;
    else if ((c & 0xF8) == 0xF0) len = 4;
    if (i + len > input_.size()) len = input_.size() - i;
    input_.erase(i, len);
}

void UI::input_left() {
    if (cursor_ == 0) return;
    do { --cursor_; } while (cursor_ > 0 && (static_cast<unsigned char>(input_[cursor_]) & 0xC0) == 0x80);
}

void UI::input_right() {
    if (cursor_ >= input_.size()) return;
    unsigned char c = static_cast<unsigned char>(input_[cursor_]);
    size_t len = 1;
    if ((c & 0xE0) == 0xC0) len = 2;
    else if ((c & 0xF0) == 0xE0) len = 3;
    else if ((c & 0xF8) == 0xF0) len = 4;
    cursor_ = std::min(input_.size(), cursor_ + len);
}

void UI::input_home() { cursor_ = 0; }
void UI::input_end() { cursor_ = input_.size(); }

void UI::input_history_up() {
    if (history_.empty()) return;
    if (history_idx_ < 0) {
        history_stash_ = input_;
        history_idx_ = static_cast<int>(history_.size()) - 1;
    } else if (history_idx_ > 0) {
        --history_idx_;
    }
    input_ = history_[static_cast<size_t>(history_idx_)];
    cursor_ = input_.size();
}

void UI::input_history_down() {
    if (history_idx_ < 0) return;
    if (history_idx_ + 1 >= static_cast<int>(history_.size())) {
        history_idx_ = -1;
        input_ = history_stash_;
    } else {
        ++history_idx_;
        input_ = history_[static_cast<size_t>(history_idx_)];
    }
    cursor_ = input_.size();
}

void UI::push_history(const std::string& s) {
    if (s.empty()) return;
    if (!history_.empty() && history_.back() == s) return;
    history_.push_back(s);
    if (history_.size() > 100) history_.erase(history_.begin());
    history_idx_ = -1;
}

std::string UI::utf8_from_cp(uint32_t cp) {
    std::string r;
    if (cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp <= 0x9F)) return r;
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
    if (cp < 0x80) {
        r += static_cast<char>(cp);
    } else if (cp < 0x800) {
        r += static_cast<char>(0xC0 | (cp >> 6));
        r += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        r += static_cast<char>(0xE0 | (cp >> 12));
        r += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        r += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        r += static_cast<char>(0xF0 | (cp >> 18));
        r += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        r += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        r += static_cast<char>(0x80 | (cp & 0x3F));
    }
    return r;
}

std::vector<std::pair<std::string, int>> UI::status_parts() const {
    std::vector<std::pair<std::string, int>> parts;
    auto kv = [&parts](const std::string& label, const std::string& value) {
        if (!parts.empty()) parts.push_back({"  ", STYLE_NORMAL});
        parts.push_back({label, STYLE_BOLD | STYLE_CYAN});
        parts.push_back({value, STYLE_NORMAL});
    };
    kv("model:", status_model_.empty() ? "(none)" : status_model_);
    kv("session:", status_session_.empty() ? "(none)" : status_session_);
    if (!status_ctx_.empty()) kv("ctx:", status_ctx_);
    if (!status_cwd_.empty()) kv("cwd:", status_cwd_);
    return parts;
}

void UI::draw_status() {
    term_.move_cursor(1, 1);
    term_.clear_line();

    auto parts = status_parts();
    const int cols = std::max(1, term_.cols());

    size_t total = 0;
    for (const auto& p : parts) total += utf8_len(p.first);

    if (total <= static_cast<size_t>(cols)) {
        marquee_offset_ = 0;
        int avail = cols;
        for (auto& p : parts) {
            if (avail <= 0) break;
            std::string t = utf8_prefix(p.first, static_cast<size_t>(avail));
            write_styled(term_, p.second, t);
            avail -= static_cast<int>(utf8_len(t));
        }
        return;
    }

    std::vector<StatusChar> chars;
    for (const auto& p : parts) push_status_chars(chars, p.first, p.second);
    push_status_chars(chars, "   ", STYLE_DIM);

    const size_t period = chars.size();
    if (period == 0) return;
    marquee_offset_ %= period;

    size_t shown = 0;
    size_t idx = marquee_offset_;
    while (shown < static_cast<size_t>(cols)) {
        const int style = chars[idx].style;
        std::string run;
        while (shown < static_cast<size_t>(cols) && chars[idx].style == style) {
            if (chars[idx].width > static_cast<size_t>(cols) - shown) {
                if (run.empty()) {
                    run = " ";
                    ++shown;
                    idx = (idx + 1) % period;
                }
                break;
            }
            run += chars[idx].bytes;
            shown += chars[idx].width;
            idx = (idx + 1) % period;
        }
        write_styled(term_, style, run);
    }
}

void UI::tick_marquee() {
    size_t total = 0;
    for (const auto& p : status_parts()) total += utf8_len(p.first);

    if (total <= static_cast<size_t>(std::max(1, term_.cols()))) {
        if (marquee_offset_ != 0) {
            marquee_offset_ = 0;
            redraw();
        }
        return;
    }

    uint64_t now = util::steady_ms();
    if (now - marquee_last_ms_ < kMarqueeMs) return;
    marquee_last_ms_ = now;
    marquee_offset_ += 1;
    redraw();
}

// First conversation line and row count of the window currently shown.
// Shared by the live drawing and the exit dump so both show the same screen.
void UI::viewport_window(int& start, int& rows) const {
    rows = viewport_rows();
    int total = static_cast<int>(lines_.size());
    start = total - rows - static_cast<int>(scroll_offset_);
    if (start < 0) start = 0;
}

void UI::draw_viewport() {
    int start, rows;
    viewport_window(start, rows);
    int total = static_cast<int>(lines_.size());

    for (int i = 0; i < rows; ++i) {
        term_.move_cursor(2 + i, 1);
        term_.clear_line();
        int idx = start + i;
        if (idx >= 0 && idx < total) {
            const auto& dl = lines_[static_cast<size_t>(idx)];
            int avail = term_.cols();  // char-cut; only trims after a shrink
            for (const auto& sp : dl.spans) {
                if (avail <= 0) break;
                std::string t = utf8_prefix(sp.text, static_cast<size_t>(avail));
                write_styled(term_, sp.style, t);
                avail -= static_cast<int>(utf8_len(t));
            }
        }
    }

    // Completion hints use the same bottom-anchored panel as the ask tool:
    // transient, truncated to fit, and replaced wholesale on each completion.
    if (!hints_.empty()) {
        int cols = std::max(10, term_.cols());
        auto L = popup::layout(term_.rows(), hints_.size(), hint_selected_);
        paint_popup_rule(term_, L.top, cols, "complete");
        for (size_t i = 0; i < L.vis; ++i) {
            int row = L.top + 1 + static_cast<int>(i);
            term_.move_cursor(row, 1);
            term_.clear_line();
            size_t idx = L.start + i;
            std::string text = fit_popup_text(hints_[idx], cols);
            write_styled(term_, static_cast<int>(idx == hint_selected_
                                                    ? (STYLE_REVERSE | STYLE_BOLD)
                                                    : STYLE_DIM),
                         (idx == hint_selected_ ? "> " : "  ") + text);
        }
        int hint_row = L.top + 1 + static_cast<int>(L.vis);
        term_.move_cursor(hint_row, 1);
        term_.clear_line();
        std::string hint = "Tab: cycle  Esc: clear";
        if (hints_.size() > L.vis)
            hint += "  (" + std::to_string(hint_selected_ + 1) + "/" +
                    std::to_string(hints_.size()) + ")";
        write_styled(term_, STYLE_DIM,
                     utf8_prefix(hint, static_cast<size_t>(cols)));
    }

    term_.move_cursor(term_.rows() - 1, 1);  // separator / scroll / spinner
    term_.clear_line();
    std::string ind;
    if (working_depth_ > 0) {
        static const char kFrames[] = "|/-\\";
        ind = std::string(1, kFrames[spinner_frame_]);
    }
    if (!hints_.empty()) {
        if (!ind.empty()) ind += "  ";
        ind += "[Tab: complete]";
    }
    if (scroll_offset_ > 0) {
        if (!ind.empty()) ind += "  ";
        ind += "[scroll: " + std::to_string(scroll_offset_) + " lines above bottom]";
    }
    if (queue_count_ > 0) {
        if (!ind.empty()) ind += "  ";
        ind += "[queued: " + std::to_string(queue_count_) + "]";
    }
    if (ind.empty()) ind = "---";
    ind = utf8_prefix(ind, static_cast<size_t>(term_.cols()));
    write_styled(term_, STYLE_DIM, ind);
}

void UI::draw_input() {
    term_.move_cursor(term_.rows(), 1);
    term_.clear_line();
    std::string prefix = "> ";
    write_styled(term_, STYLE_BOLD | STYLE_GREEN, prefix);
    size_t avail = static_cast<size_t>(std::max(1, term_.cols() - static_cast<int>(prefix.size())));
    size_t vis_cursor = 0;
    std::string shown = input_window(input_, cursor_, avail, vis_cursor);
    term_.write(shown);
    term_.move_cursor(term_.rows(), static_cast<int>(prefix.size() + vis_cursor) + 1);
}

void UI::redraw() {
    const int old_rows = term_.rows();
    const int old_cols = term_.cols();
    term_.update_size();
    if (old_rows != term_.rows() || old_cols != term_.cols())
        reflow_lines();

    term_.begin_frame();
    term_.hide_cursor();
    draw_status();
    draw_viewport();
    draw_input();
    term_.show_cursor();
    term_.end_frame();
}

// Reprint the on-screen conversation sequentially so it survives exit: a
// no-op inside the alt screen, and a clean last frame on terminals that
// ignored it. Uses only plain Linux console sequences (home, erase, SGR).
void UI::dump_screen() {
    int start, rows;
    viewport_window(start, rows);
    int total = static_cast<int>(lines_.size());
    int width = std::max(10, term_.cols());
    term_.clear_screen();
    term_.move_cursor(1, 1);
    for (int i = 0; i < rows; ++i) {
        int idx = start + i;
        if (idx >= total) break;
        const auto& dl = lines_[static_cast<size_t>(idx)];
        // Re-wrap: the window may have shrunk since the line was appended.
        for (auto& wl : wrap_spans(dl.spans, width)) {
            for (const auto& sp : wl.spans) write_styled(term_, sp.style, sp.text);
            term_.write("\r\n");
        }
    }
}

void UI::farewell() {
    term_.write("\r\n");  // start on a fresh row, past the old shell prompt
    write_styled(term_, STYLE_BOLD | STYLE_GREEN, "lumen: Bye!");
    term_.write(" Session was ");
    write_styled(term_, STYLE_BOLD,
                 status_session_.empty() ? "(none)" : status_session_);
    term_.write("\r\n");
}

void UI::on_resize() {
    term_.update_size();
    reflow_lines();
    term_.invalidate_screen();
    redraw();
}

bool UI::confirm(InputReader& in, const std::string& prompt) {
    // Raw mode has OPOST off, so \n will not return to column 1 and a
    // multi-line prompt would staircase. Print all but the last line to the
    // scrollback and keep the question on the input row.
    auto lines = util::split_lines(prompt);
    std::string question = lines.empty() ? prompt : lines.back();
    if (!lines.empty()) lines.pop_back();
    for (const auto& l : lines) append(l, 1);
    if (!lines.empty()) redraw();
    term_.move_cursor(term_.rows(), 1);
    term_.clear_line();
    write_styled(term_, STYLE_BOLD | STYLE_YELLOW, question);  // must stand out
    term_.show_cursor();
    for (;;) {
        if (Terminal::got_sigterm.load()) return false;
        auto ev = in.read(200);
        if (!ev) continue;
        if (ev->key == Key::Char) {
            char c = static_cast<char>(ev->codepoint);
            if (c == 'y' || c == 'Y') return true;
            if (c == 'n' || c == 'N') return false;
        }
        if (ev->key == Key::Enter) return false;  // default is N
        if (ev->key == Key::CtrlC || ev->key == Key::Escape) return false;
        if (ev->key == Key::CtrlQ) return false;  // never swallow Ctrl-Q
    }
}

std::optional<std::string> UI::ask_question(InputReader& in,
                                            const std::string& question,
                                            const std::vector<std::string>& options) {
    const std::string kCustomLabel = "Type your own answer...";
    std::vector<std::string> opts = options;
    if (opts.empty() || opts.back() != kCustomLabel) opts.push_back(kCustomLabel);
    const size_t custom_idx = opts.size() - 1;

    // Preserve any half-typed main input across the popup.
    std::string saved_input = input_;
    size_t saved_cursor = cursor_;
    input_.clear();
    cursor_ = 0;

    size_t sel = 0;
    bool editing = false;
    std::string custom;
    size_t custom_cursor = 0;  // byte index into custom

    // Panel geometry. Pure computation, no I/O, so it can run per keypress.
    // The question is the panel header, painted above the options.
    struct AskLayout {
        int top = 0;       // first popup row (1-based); panel covers top..rows
        int total = 0;
        std::vector<std::string> qlines;  // wrapped question header
        size_t vis = 0;    // visible options
        size_t start = 0;  // first visible option index
        int input_row = -1;
        int hint_row = -1;
    };

    auto compute_layout = [&]() {
        AskLayout L;
        int cols = std::max(10, term_.cols());
        int rows = std::max(8, term_.rows());

        // Wrap the question to the popup width; it heads the panel.
        std::string qsan = sanitize_text(question);
        if (qsan.empty()) qsan = "(no question)";
        for (const auto& raw : util::split_lines(qsan)) {
            std::string rest = raw;
            if (rest.empty()) {
                L.qlines.push_back("");
                continue;
            }
            while (utf8_len(rest) > static_cast<size_t>(cols)) {
                L.qlines.push_back(utf8_prefix(rest, static_cast<size_t>(cols)));
                rest = rest.substr(L.qlines.back().size());
            }
            L.qlines.push_back(rest);
        }
        if (L.qlines.empty()) L.qlines.push_back(qsan);

        // Panel rows: top rule + question + blank + options + blank + hint +
        // bottom rule. While editing, the custom option row doubles as the
        // input field: the typed answer replaces its label in place, so the
        // panel never shows both. The panel never grows past max_popup rows
        // so the conversation stays visible above it.
        int max_popup = rows - 2;  // keep status + at least one convo row
        if (max_popup < 6) max_popup = 6;
        int chrome = 5;  // top rule + blank + blank + hint + bottom rule
        size_t max_q = static_cast<size_t>(std::max(1, max_popup - chrome - 1));
        if (max_q > 4) max_q = 4;  // a popup is not the place for essays
        if (L.qlines.size() > max_q) {
            L.qlines.resize(max_q);
            L.qlines.back() =
                utf8_prefix(L.qlines.back(), static_cast<size_t>(std::max(0, cols - 3))) + "...";
        }
        int vis_count = max_popup - chrome - static_cast<int>(L.qlines.size());
        if (vis_count < 1) vis_count = 1;
        L.vis = std::min(opts.size(), static_cast<size_t>(vis_count));
        if (opts.size() > L.vis) {
            size_t half = L.vis / 2;
            L.start = sel > half ? sel - half : 0;
            if (L.start + L.vis > opts.size()) L.start = opts.size() - L.vis;
        }
        int q = static_cast<int>(L.qlines.size());
        L.total = 1 + q + 1 + static_cast<int>(L.vis) + 1 + 1 + 1;
        L.top = rows - L.total + 1;
        if (L.top < 2) L.top = 2;  // never cover the status row
        if (editing && custom_idx >= L.start && custom_idx < L.start + L.vis)
            L.input_row = L.top + 1 + q + 1 + static_cast<int>(custom_idx - L.start);
        else
            L.input_row = -1;
        L.hint_row = L.top + 1 + q + 1 + static_cast<int>(L.vis) + 1;
        return L;
    };

    auto paint_option_row = [&](const AskLayout& L, size_t idx) {
        int cols = std::max(10, term_.cols());
        int rows = std::max(8, term_.rows());
        int r = L.top + 1 + static_cast<int>(L.qlines.size()) + 1 +
                static_cast<int>(idx - L.start);
        if (r < 1 || r > rows) return;
        term_.move_cursor(r, 1);
        term_.clear_line();
        bool is_sel = (idx == sel);
        std::string prefix = is_sel ? "> " : "  ";
        std::string text = fit_popup_text(opts[idx], cols);
        write_styled(term_, is_sel ? (STYLE_REVERSE | STYLE_BOLD) : STYLE_NORMAL,
                     prefix + text);
    };

    // Paints the custom option row as the input field: "> " plus the typed
    // answer (or a dim placeholder while empty), with the cursor parked
    // where typing continues. Parks the cursor there.
    auto paint_input_row = [&](const AskLayout& L) {
        int cols = std::max(10, term_.cols());
        int rows = std::max(8, term_.rows());
        if (L.input_row < 1 || L.input_row > rows) return;
        const std::string prefix = "> ";
        term_.move_cursor(L.input_row, 1);
        term_.clear_line();
        term_.write(prefix);
        int avail = cols - static_cast<int>(prefix.size());
        if (avail < 4) avail = 4;
        size_t col = 0;
        if (custom.empty()) {
            write_styled(term_, STYLE_DIM,
                         utf8_prefix("Type your answer...", static_cast<size_t>(avail)));
        } else {
            std::string shown = input_window(custom, custom_cursor,
                                             static_cast<size_t>(avail), col);
            term_.write(shown);
        }
        term_.move_cursor(L.input_row,
                          static_cast<int>(prefix.size() + col) + 1);
        term_.show_cursor();
    };

    auto paint_hint_row = [&](const AskLayout& L) {
        int cols = std::max(10, term_.cols());
        int rows = std::max(8, term_.rows());
        if (L.hint_row < 1 || L.hint_row > rows) return;
        term_.move_cursor(L.hint_row, 1);
        term_.clear_line();
        std::string hint;
        if (editing) {
            hint = "Enter to confirm, Esc to go back";
        } else {
            hint = "Up/Down to select, Enter to confirm";
            if (opts.size() > L.vis)
                hint += " (" + std::to_string(sel + 1) + "/" + std::to_string(opts.size()) + ")";
        }
        write_styled(term_, STYLE_DIM, utf8_prefix(hint, static_cast<size_t>(cols)));
    };

    // Full panel paint. Only used when the geometry changes (open, edit
    // toggle, resize, option-window scroll); steady-state updates repaint
    // single rows so the screen never flashes.
    auto paint_popup = [&](const AskLayout& L) {
        int cols = std::max(10, term_.cols());
        int rows = std::max(8, term_.rows());
        term_.hide_cursor();
        int r = L.top;
        paint_popup_rule(term_, r, cols, "ask");
        ++r;
        for (const auto& ql : L.qlines) {
            if (r > rows) break;
            term_.move_cursor(r, 1);
            term_.clear_line();
            write_styled(term_, STYLE_BOLD | STYLE_YELLOW, ql);
            ++r;
        }
        if (r <= rows) {  // blank separator, explicitly cleared
            term_.move_cursor(r, 1);
            term_.clear_line();
            ++r;
        }
        for (size_t k = 0; k < L.vis && r <= rows; ++k) {
            size_t idx = L.start + k;
            // While editing, the custom row is the input field (painted
            // below), never the stale option label.
            if (editing && idx == custom_idx) paint_input_row(L);
            else paint_option_row(L, idx);
            ++r;
        }
        if (r <= rows) {  // blank separator, explicitly cleared
            term_.move_cursor(r, 1);
            term_.clear_line();
            ++r;
        }
        paint_hint_row(L);
        ++r;
        if (r > rows) r = rows;
        term_.move_cursor(r, 1);
        term_.clear_line();
        write_styled(term_, STYLE_DIM, std::string(static_cast<size_t>(cols), '-'));
        // paint_input_row parks the cursor mid-panel; put it back there now
        // that the rows below it are drawn.
        if (editing) paint_input_row(L);
        else term_.hide_cursor();
    };

    auto restore = [&]() {
        input_ = saved_input;
        cursor_ = std::min(saved_cursor, input_.size());
        redraw();
    };

    auto custom_insert = [&](uint32_t cp) {
        std::string u = utf8_from_cp(cp);
        custom.insert(custom_cursor, u);
        custom_cursor += u.size();
    };
    auto custom_backspace = [&]() {
        if (custom_cursor == 0) return;
        size_t i = custom_cursor;
        do { --i; } while (i > 0 && (static_cast<unsigned char>(custom[i]) & 0xC0) == 0x80);
        custom.erase(i, custom_cursor - i);
        custom_cursor = i;
    };
    auto custom_delete = [&]() {
        if (custom_cursor >= custom.size()) return;
        unsigned char c = static_cast<unsigned char>(custom[custom_cursor]);
        size_t len = 1;
        if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        if (custom_cursor + len > custom.size()) len = custom.size() - custom_cursor;
        custom.erase(custom_cursor, len);
    };
    auto custom_left = [&]() {
        if (custom_cursor == 0) return;
        do { --custom_cursor; } while (custom_cursor > 0 &&
            (static_cast<unsigned char>(custom[custom_cursor]) & 0xC0) == 0x80);
    };
    auto custom_right = [&]() {
        if (custom_cursor >= custom.size()) return;
        unsigned char c = static_cast<unsigned char>(custom[custom_cursor]);
        size_t len = 1;
        if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        custom_cursor = std::min(custom.size(), custom_cursor + len);
    };

    // Snap to the bottom first so the panel opens over the latest
    // conversation. One full redraw here; after that only the rows that
    // change are touched. Full repaints happen
    // solely on geometry changes (edit toggle, resize), which keeps the
    // panel flicker-free and stops consecutive popups of different heights
    // from flashing over each other.
    scroll_offset_ = 0;
    redraw();
    AskLayout L = compute_layout();
    paint_popup(L);
    for (;;) {
        if (Terminal::got_sigterm.load()) {
            restore();
            return std::nullopt;
        }
        if (Terminal::got_sigwinch.exchange(false)) {
            term_.update_size();
            redraw();
            L = compute_layout();
            paint_popup(L);
        }
        auto ev = in.read(100);
        if (!ev) continue;
        if (Terminal::got_sigterm.load()) {
            restore();
            return std::nullopt;
        }
        if (editing) {
            switch (ev->key) {
                case Key::Enter: {
                    std::string ans = util::trim(custom);
                    if (ans.empty()) {
                        term_.write("\a");
                        break;
                    }
                    restore();
                    return ans;
                }
                case Key::Escape:
                    // The panel shrinks, exposing a row above it: repaint the
                    // base first so no stale panel row is left behind.
                    editing = false;
                    redraw();
                    L = compute_layout();
                    paint_popup(L);
                    break;
                case Key::CtrlC:
                case Key::CtrlQ:
                    restore();
                    return std::nullopt;
                case Key::Char:
                    if (ev->codepoint >= 32) custom_insert(ev->codepoint);
                    L = compute_layout();
                    paint_input_row(L);
                    break;
                case Key::Backspace: custom_backspace(); paint_input_row(L); break;
                case Key::Delete: custom_delete(); paint_input_row(L); break;
                case Key::Left: custom_left(); paint_input_row(L); break;
                case Key::Right: custom_right(); paint_input_row(L); break;
                case Key::Home: custom_cursor = 0; paint_input_row(L); break;
                case Key::End: custom_cursor = custom.size(); paint_input_row(L); break;
                case Key::Up:
                case Key::Down:
                    break;  // selection is keyboard-driven outside the editor
                default:
                    break;
            }
            continue;
        }
        switch (ev->key) {
            case Key::Up:
            case Key::Down: {
                size_t old = sel;
                if (ev->key == Key::Up) sel = (sel + opts.size() - 1) % opts.size();
                else sel = (sel + 1) % opts.size();
                AskLayout nL = compute_layout();
                if (nL.start == L.start && opts.size() <= L.vis) {
                    // Same window, no (i/N) counter visible: only the two
                    // changed rows need paint.
                    paint_option_row(L, old);
                    paint_option_row(L, sel);
                } else {
                    // Window scrolled (or counter visible): same rows, new
                    // content + counter.
                    paint_popup(nL);
                }
                L = nL;
                break;
            }
            case Key::Enter:
                if (sel == custom_idx) {
                    // Whole-panel repaint: the custom row becomes the input
                    // field and the hint text changes with it.
                    editing = true;
                    custom.clear();
                    custom_cursor = 0;
                    L = compute_layout();
                    paint_popup(L);
                } else {
                    std::string ans = opts[sel];
                    restore();
                    return ans;
                }
                break;
            case Key::Escape:
            case Key::CtrlC:
            case Key::CtrlQ:
                restore();
                return std::nullopt;
            default:
                break;  // typing does nothing in the list; Enter the custom row to type
        }
    }
}

void UI::message(const std::string& msg, int style) {
    append(msg, style);
}

void UI::set_working(bool w) {
    bool was = working_depth_ > 0;
    working_depth_ += w ? 1 : -1;
    if (working_depth_ < 0) working_depth_ = 0;
    if (was != (working_depth_ > 0)) redraw();  // spinner appears / clears
}

void UI::tick_spinner(bool should_redraw) {
    if (working_depth_ <= 0) return;
    uint64_t now = util::steady_ms();
    if (now - spinner_last_ms_ < 300) return;
    spinner_last_ms_ = now;
    spinner_frame_ = (spinner_frame_ + 1) % 4;
    if (should_redraw) redraw();
}
