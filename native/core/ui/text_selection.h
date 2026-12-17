// Movement and replacement in a single-line UTF-16 field. Positions are code unit offsets.
#pragma once

#include <windows.h>

#include <algorithm>
#include <string>
#include <string_view>

namespace atrium {

struct TextSelection {
    size_t anchor = 0, caret = 0;

    size_t Start() const { return std::min(anchor, caret); }
    size_t End() const { return std::max(anchor, caret); }

    void MoveTo(size_t pos, bool extend = false)
    {
        caret = pos;
        if (!extend)
            anchor = caret;
    }

    void Step(std::wstring_view text, bool right, bool extend)
    {
        if (!extend && caret != anchor) {
            MoveTo(right ? End() : Start());
            return;
        }
        size_t pos = caret;
        if (right && pos < text.size()) {
            ++pos;
            if (pos < text.size() && IS_LOW_SURROGATE(text[pos]))
                ++pos;
        } else if (!right && pos > 0) {
            --pos;
            if (pos && IS_LOW_SURROGATE(text[pos]))
                --pos;
        }
        MoveTo(pos, extend);
    }

    void Replace(std::wstring& text, std::wstring_view value, size_t limit)
    {
        const size_t pos = Start(), length = End() - pos;
        size_t count = std::min(value.size(), limit - (text.size() - length));
        if (count && IS_HIGH_SURROGATE(value[count - 1]))
            --count;
        text.replace(pos, length, value.substr(0, count));
        MoveTo(pos + count);
    }
};

} // namespace atrium
