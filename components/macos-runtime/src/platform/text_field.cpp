#include "text_field.hpp"

#include <algorithm>
#include <cctype>
#include <limits>
#include <numeric>
#include <utility>

#include "keys.hpp"

namespace runtime {
    namespace {
        enum Code { Backspace = 8, Enter = 13, End = 35, Home, Left, Up, Right, Down, Delete = 46 };

        // UTF-8 里一个字的第一个字节。
        bool leads(char byte) { return (static_cast<unsigned char>(byte) & 0xC0) != 0x80; }

        int utf16Units(char byte) { return !leads(byte) ? 0 : static_cast<unsigned char>(byte) >= 0xF0 ? 2 : 1; }

        int utf16Units(std::string_view text) {
            return std::accumulate(text.begin(), text.end(), 0, [](int sum, char byte) {
                return sum + utf16Units(byte);
            });
        }

        // 中文等连在一起的字算一个词。
        bool inWord(char byte) {
            return static_cast<unsigned char>(byte) >= 0x80 || byte == '_'
                || std::isalnum(static_cast<unsigned char>(byte)) != 0;
        }
    } // namespace

    void TextField::open(std::string_view text, int maximum, bool multiline) {
        const bool same = mOpen && mText == text;
        mOpen           = true;
        mMaximum        = maximum;
        mMultiline      = multiline;
        if (!same) replace(text);
    }

    void TextField::replace(std::string_view text) {
        mText.clear();
        mComposed = mCaret = mAnchor = 0;
        insert(text);
    }

    void TextField::select(int start, int end) {
        const auto anchor = index(start);
        const auto caret  = index(end);
        if (anchor == mAnchor && caret == mCaret) return; // 引擎重复一遍现状时，还在拼的字不受影响
        mAnchor   = anchor;
        mCaret    = caret;
        mComposed = 0;
        ++mRevision;
    }

    // Java 的一个位置是第几个字节。
    std::size_t TextField::index(int position) const {
        std::size_t at = 0;
        for (int units = 0; at < mText.size() && (position < 0 || units < position); ++at) {
            units += utf16Units(mText[at]);
        }
        while (at < mText.size() && !leads(mText[at])) ++at;
        return at;
    }

    void TextField::compose(std::string_view utf8) {
        insert({});
        const auto start = mCaret;
        insert(utf8);
        mComposed = mCaret - start;
    }

    void TextField::insert(std::string_view utf8) {
        constexpr std::string_view wideSpace = "\u3000"; // 引擎的字体里没有，安卓版也换成普通空格
        if (mComposed != 0) mAnchor = mCaret - std::exchange(mComposed, 0);
        erase();
        int         room = mMaximum > 0 ? mMaximum - utf16Units(mText) : std::numeric_limits<int>::max();
        std::string added;
        for (std::size_t index = 0; index < utf8.size(); ++index) {
            if (utf8[index] == '\r') continue;
            if ((utf8[index] == '\n' && !mMultiline) || (room -= utf16Units(utf8[index])) < 0) break;
            const bool wide  = utf8.substr(index).starts_with(wideSpace);
            added           += wide ? ' ' : utf8[index];
            if (wide) index += wideSpace.size() - 1;
        }
        mText.insert(mCaret, added);
        mCaret = mAnchor = mCaret + added.size();
        ++mRevision;
    }

    bool TextField::key(int code, int mods) {
        if (code == Backspace || code == Delete) {
            if (mAnchor == mCaret) mAnchor = *destination(code == Backspace ? Left : Right, mods);
            erase();
            return true;
        }
        if (code == Enter && mMultiline) {
            insert("\n");
            return true;
        }
        const auto to = destination(code, mods);
        if (!to) return false;
        const auto [first, last] = std::minmax({mCaret, mAnchor});
        const bool plainArrow    = (code == Left || code == Right) && mods == 0;
        // 有选区时单按左右键是取消选区，光标停在那一头。
        mCaret = plainArrow && first != last ? (code == Left ? first : last) : *to;
        if ((mods & Shift) == 0) mAnchor = mCaret;
        ++mRevision;
        return true;
    }

    void TextField::selectAll() {
        mAnchor = 0;
        mCaret  = mText.size();
        ++mRevision;
    }

    int TextField::caret() const { return utf16Units(std::string_view(mText).substr(0, mCaret)); }
    int TextField::anchor() const { return utf16Units(std::string_view(mText).substr(0, mAnchor)); }

    std::string TextField::selection() const {
        const auto [first, last] = std::minmax({mCaret, mAnchor});
        return mText.substr(first, last - first);
    }

    // 移动光标的键会把它带到哪里；不是这样的键时为空。
    std::optional<std::size_t> TextField::destination(int code, int mods) const {
        const bool byWord  = (mods & (Option | Ctrl)) != 0;
        const bool byLine  = (mods & Command) != 0;
        auto       at      = mCaret;
        const auto before  = [&](bool (*wanted)(char)) { return at > 0 && wanted(mText[at - 1]); };
        const auto after   = [&](bool (*wanted)(char)) { return at < mText.size() && wanted(mText[at]); };
        const auto other   = [](char byte) { return !inWord(byte); };
        const auto line    = [&](std::size_t from) { return from == 0 ? 0 : mText.rfind('\n', from - 1) + 1; };
        const auto lineEnd = [&](std::size_t from) { return std::min(mText.find('\n', from), mText.size()); };

        if ((code == Left && byLine) || code == Home) return line(at);
        if ((code == Right && byLine) || code == End) return lineEnd(at);
        if (code == Left && byWord) {
            while (before(other)) --at;
            while (before(inWord)) --at;
            return at;
        }
        if (code == Right && byWord) {
            while (after(other)) ++at;
            while (after(inWord)) ++at;
            return at;
        }
        const auto continues = [](char byte) { return !leads(byte); };
        if (code == Left) {
            while (before(continues)) --at;
            return at == 0 ? 0 : at - 1;
        }
        if (code == Right) {
            if (at < mText.size()) ++at;
            while (after(continues)) ++at;
            return at;
        }
        if ((code == Up || code == Down) && mMultiline) {
            const auto start  = line(at);
            const auto column = std::ranges::count_if(mText.begin() + start, mText.begin() + at, leads);
            if (code == Up && start == 0) return 0;
            if (code == Down && lineEnd(at) == mText.size()) return mText.size();
            auto       to   = code == Up ? line(start - 1) : lineEnd(at) + 1;
            const auto stop = lineEnd(to);
            for (auto left = column; left > 0 && to < stop; --left) {
                do ++to;
                while (to < stop && !leads(mText[to]));
            }
            return to;
        }
        return std::nullopt;
    }

    void TextField::erase() {
        const auto [first, last] = std::minmax({mCaret, mAnchor});
        if (first == last) return;
        mText.erase(first, last - first);
        mCaret = mAnchor = first;
        ++mRevision;
    }
} // namespace runtime
