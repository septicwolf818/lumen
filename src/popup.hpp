#pragma once

// Pure geometry for bottom-anchored popup panels, shared by the ask prompt
// and tab-completion hints. No terminal I/O, so it can be unit tested.

#include <algorithm>
#include <cstddef>

namespace popup {

struct Layout {
    int top = 2;       // first panel row (1-based)
    size_t start = 0;  // first visible item
    size_t vis = 0;    // number of visible items
};

// Panel = top rule + `vis` item rows + hint row. It sits above the separator
// and input rows and keeps the status row and at least one conversation row.
inline Layout layout(int screen_rows, size_t count, size_t selected) {
    int rows = std::max(8, screen_rows);
    int max_items = rows - 5;  // status + separator + input + one convo + top/hint rows
    if (max_items < 1) max_items = 1;
    Layout L;
    L.vis = std::min(count, static_cast<size_t>(max_items));
    if (count > L.vis) {
        size_t half = L.vis / 2;
        L.start = selected > half ? selected - half : 0;
        if (L.start + L.vis > count) L.start = count - L.vis;
    }
    L.top = rows - 3 - static_cast<int>(L.vis);
    if (L.top < 2) L.top = 2;
    return L;
}

}  // namespace popup
