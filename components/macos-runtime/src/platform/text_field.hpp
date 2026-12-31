#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace runtime {
    // 引擎正在输入的文本框，相当于安卓的 EditText：引擎只收整段文字和光标，怎样编辑由这里决定。
    // 对外的位置和 Java 的字符串一样按 UTF-16 计数，里面用 UTF-8 的字节下标。
    class TextField {
    public:
        // maximum 是最多多长，不是正数表示不限。已经打开并且文字没有变时光标留在原处，其余时候在末尾。
        void open(std::string_view text, int maximum, bool multiline);
        void close() { mOpen = false; }
        void replace(std::string_view text);
        // 选中一段，光标在 end；两头相同是移动光标。负数或超出末尾都表示末尾。
        void select(int start, int end);

        // 换掉选中的部分。放不下的不要，单行的只要第一个换行之前的内容。
        void insert(std::string_view utf8);
        // 输入法还没定下来的字，先显示在光标处，下一次 compose 或 insert 会换掉它。
        void compose(std::string_view utf8);
        // 编辑和移动光标的键，code 是 Windows 键码。与文本框无关的返回 false。
        bool key(int code, int mods);
        void selectAll();

        [[nodiscard]] bool               isOpen() const { return mOpen; }
        [[nodiscard]] const std::string& text() const { return mText; }
        [[nodiscard]] int                caret() const;
        [[nodiscard]] int                anchor() const; // 选区的另一头，没有选区时和 caret 相同
        [[nodiscard]] std::string        selection() const;
        // 文字或光标每变一次就加一。
        [[nodiscard]] unsigned revision() const { return mRevision; }

    private:
        [[nodiscard]] std::size_t                index(int position) const;
        [[nodiscard]] std::optional<std::size_t> destination(int code, int mods) const;
        void                                     erase();

        std::string mText;
        std::size_t mCaret     = 0;
        std::size_t mAnchor    = 0;
        std::size_t mComposed  = 0; // 光标前面有这么多字节是还没定下来的
        int         mMaximum   = 0;
        bool        mMultiline = false;
        bool        mOpen      = false;
        unsigned    mRevision  = 0;
    };
} // namespace runtime
