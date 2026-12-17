// Mid-query edits, including a surrogate pair typed or pasted into Spotlight.
#include "ui/text_selection.h"

#include <gtest/gtest.h>

TEST(TextSelectionTest, ReplaceAndDeleteInMiddle)
{
    std::wstring text = L"ab\U0001F50Ecd";
    atrium::TextSelection selection{2, 2};
    selection.Step(text, true, true);
    EXPECT_EQ(selection.End(), 4u);
    selection.Replace(text, L"中", 200);
    EXPECT_EQ(text, L"ab中cd");
    EXPECT_EQ(selection.caret, 3u);
    selection.Step(text, false, true);
    selection.Replace(text, {}, 200);
    EXPECT_EQ(text, L"abcd");
    selection.Replace(text, L"X\U0001F50E", 6);
    EXPECT_EQ(text, L"abXcd");
}

TEST(TextSelectionTest, ArrowCollapsesSelection)
{
    const std::wstring text = L"\U0001F50Eabc";
    atrium::TextSelection selection{5, 0};
    selection.Step(text, true, false);
    EXPECT_EQ(selection.Start(), 5u);
    selection.MoveTo(2);
    selection.Step(text, false, false);
    EXPECT_EQ(selection.caret, 0u);
}
