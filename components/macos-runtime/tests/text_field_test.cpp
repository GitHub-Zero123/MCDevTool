// 文本框的编辑：每个键恰好起一次作用，光标和选区停在对的地方，位置按 UTF-16 计数。
#include <iostream>
#include <string>
#include <string_view>

#include "../src/platform/keys.hpp"
#include "../src/platform/text_field.hpp"

namespace {
    using runtime::TextField;
    using enum runtime::Modifier;

    enum Code { Backspace = 8, Tab = 9, Enter = 13, Escape = 27, End = 35, Home, Left, Up, Right, Down, Delete = 46 };

    int failures = 0;
    int checks   = 0;

    void check(bool condition, const std::string& what) {
        ++checks;
        if (!condition) {
            ++failures;
            std::cerr << "FAILED: " << what << '\n';
        }
    }

    // “|” 标出光标，“[ ]” 标出选中的部分。
    std::string shown(const TextField& field) {
        auto       text     = field.text();
        const auto selected = field.selection();
        // 从 UTF-16 的位置换回字节。
        std::size_t at = 0;
        for (int units = 0; units < field.caret(); ++at) {
            const auto byte = static_cast<unsigned char>(text[at]);
            if ((byte & 0xC0) != 0x80) units += byte >= 0xF0 ? 2 : 1;
        }
        while (at < text.size() && (static_cast<unsigned char>(text[at]) & 0xC0) == 0x80) ++at;
        if (selected.empty()) return text.insert(at, "|");
        const bool after = at >= selected.size() && text.substr(at - selected.size(), selected.size()) == selected;
        return after ? text.insert(at, "|]").insert(at - selected.size(), "[")
                     : text.insert(at + selected.size(), "]").insert(at, "[|");
    }

    TextField open(std::string_view text, bool multiline = false, int maximum = 0) {
        TextField field;
        field.open(text, maximum, multiline);
        return field;
    }

    void expect(const TextField& field, std::string_view wanted, const std::string& what) {
        check(shown(field) == wanted, what + "：得到 " + shown(field));
    }

    void typing() {
        auto field = open("ab");
        expect(field, "ab|", "打开时光标在末尾");
        field.insert("c");
        field.key(Left, 0);
        field.insert("你好");
        expect(field, "ab你好|c", "在光标处插入");
        check(field.caret() == 4, "汉字算一个");
        field.insert("😀");
        check(field.caret() == 6, "表情算两个，和 Java 一样");
        field.key(Left, 0);
        expect(field, "ab你好|😀c", "方向键一次越过整个表情");
        field.key(Delete, 0);
        field.key(Backspace, 0);
        expect(field, "ab你|c", "删除键删后面的，退格键删前面的，各一个字");

        field = open("x");
        field.insert("第一行\r\n第二行");
        expect(field, "x第一行|", "单行的只要第一个换行之前的");
        field.insert("　");
        expect(field, "x第一行 |", "全角空格换成普通空格");
        field = open("", true);
        field.insert("一\r\n二");
        expect(field, "一\n二|", "多行的保留换行，去掉回车符");
        field.key(Enter, 0);
        expect(field, "一\n二\n|", "多行的回车是换行");
        check(!open("a").key(Enter, 0), "单行的回车不归文本框管");
    }

    void moving() {
        auto field = open("one two_2, 三四 end");
        field.key(Left, Option);
        expect(field, "one two_2, 三四 |end", "Option 加左：到词首");
        field.key(Left, Option);
        expect(field, "one two_2, |三四 end", "连着的汉字是一个词");
        field.key(Left, Ctrl);
        expect(field, "one |two_2, 三四 end", "Ctrl 和 Option 一样");
        field.key(Right, Option);
        expect(field, "one two_2|, 三四 end", "Option 加右：到词尾");
        field.key(Home, 0);
        expect(field, "|one two_2, 三四 end", "Home");
        field.key(Left, 0);
        expect(field, "|one two_2, 三四 end", "已经在最前面");
        field.key(Right, Command);
        expect(field, "one two_2, 三四 end|", "Command 加右：到末尾");
        field.key(Backspace, Option);
        expect(field, "one two_2, 三四 |", "Option 加退格：删一个词");
        field.key(Backspace, Command);
        expect(field, "|", "Command 加退格：删到行首");
        field.key(Backspace, 0);
        field.key(Delete, 0);
        expect(field, "|", "空的再删也没事");
        for (const int code : std::initializer_list<int>{Up, Down, Tab, Escape, 'A'}) {
            check(!field.key(code, 0), "不归文本框管的键 " + std::to_string(code));
        }

        field = open("abc\n你好世界\nx", true);
        field.key(Up, 0);
        expect(field, "abc\n你|好世界\nx", "上一行的同一列");
        field.key(End, 0);
        expect(field, "abc\n你好世界|\nx", "End 只到这一行的末尾");
        field.key(Up, 0);
        expect(field, "abc|\n你好世界\nx", "上一行较短时停在它的末尾");
        field.key(Up, 0);
        expect(field, "|abc\n你好世界\nx", "第一行再往上到最前面");
        field.key(Down, 0);
        field.key(Down, 0);
        field.key(Down, 0);
        expect(field, "abc\n你好世界\nx|", "最后一行再往下到最后面");
    }

    void selecting() {
        auto field = open("abcdef");
        field.key(Left, Shift);
        field.key(Left, Shift);
        expect(field, "abcd[|ef]", "Shift 加方向键选中");
        check(field.selection() == "ef", "选中的内容");
        field.key(Left, 0);
        expect(field, "abcd|ef", "再按左取消选区，停在左端");
        field.key(Right, Shift);
        field.key(Right, 0);
        expect(field, "abcde|f", "按右停在右端");
        field.key(Home, Shift);
        field.insert("X");
        expect(field, "X|f", "打字换掉选中的");
        field.selectAll();
        expect(field, "[Xf|]", "全选");
        field.key(Backspace, 0);
        expect(field, "|", "退格删掉选中的，不多删");
        field = open("one two");
        field.key(Left, Option | Shift);
        expect(field, "one [|two]", "按词选");
        field.insert({});
        expect(field, "one |", "换成空的就是剪掉");
    }

    // 输入法还没定下来的字。
    void composing() {
        auto field = open("甲");
        field.compose("n");
        field.compose("ni");
        expect(field, "甲ni|", "拼写显示在光标处，每次换掉上一次的");
        field.insert("你");
        expect(field, "甲你|", "定下来的字换掉拼写");
        field.compose("hao");
        field.compose("");
        expect(field, "甲你|", "取消拼写");
        field.compose("x");
        field.replace("新的");
        field.insert("字");
        expect(field, "新的字|", "引擎换了内容之后，拼写不会再删掉别的");
    }

    // 长度限制按 UTF-16 计，由文本框负责，引擎不再检查。
    void limiting() {
        auto field = open("ab", false, 5);
        field.insert("你好世界");
        expect(field, "ab你好世|", "放不下的不要");
        field.insert("x");
        expect(field, "ab你好世|", "满了就打不进去");
        field.key(Backspace, 0);
        field.insert("😀");
        expect(field, "ab你好|", "不把一个表情切成两半");
        field.key(Home, Shift);
        field.insert("12345678");
        expect(field, "12345|", "先算上删掉的那部分");
        field.replace("1234567");
        expect(field, "12345|", "引擎给的也一样");
        field = open("123456789", false, 3);
        expect(field, "123|", "打开时也一样");
        field.key(Backspace, 0);
        field.compose("nihao");
        expect(field, "12n|", "拼写也要放得下");
        field.insert("你");
        expect(field, "12你|", "定下来之后重新算");
        field = open(std::string(3000, 'x'), true, -1);
        check(field.text().size() == 3000, "负数表示不限");
        field.key(Left, 0);
        field.open(std::string(3000, 'x'), 0, true);
        check(field.caret() == 2999, "再打开一次，文字没有变时光标不动");
    }

    // 引擎经 Host 提出的，和告诉引擎的。
    void engine() {
        auto field = open("a你😀b");
        for (const auto& [position, wanted] : {
                 std::pair{0, "|a你😀b"},
                 std::pair{1, "a|你😀b"},
                 std::pair{2, "a你|😀b"},
                 std::pair{4, "a你😀|b"},
                 std::pair{5, "a你😀b|"},
                 std::pair{99, "a你😀b|"},
                 std::pair{-1, "a你😀b|"},
             }) {
            field.select(position, position);
            expect(field, wanted, "光标移到 " + std::to_string(position));
        }
        const auto before = field.revision();
        check(!field.key(Escape, 0) && field.revision() == before, "没有变化时版本不变");
        field.key(Left, 0);
        check(field.revision() != before, "移动光标也算变化");
        field.replace("x");
        expect(field, "x|", "引擎换掉内容，光标在末尾");

        // 用鼠标选中一段。
        const auto selected = [](int start, int end) {
            auto chosen = open("a你😀b");
            chosen.select(start, end);
            return chosen;
        };
        field = selected(1, 4);
        expect(field, "a[你😀|]b", "引擎选中一段");
        check(field.anchor() == 1 && field.caret() == 4, "两头都按 UTF-16 计");
        field.insert("x");
        expect(field, "ax|b", "打字、粘贴换掉它");
        field = selected(1, 4);
        field.compose("ni");
        field.insert("你");
        expect(field, "a你|b", "输入法的字也一样");
        for (const int code : {Backspace, Delete}) {
            field = selected(1, 4);
            field.key(code, 0);
            expect(field, "a|b", "退格和删除键去掉它");
        }
        field = selected(1, 4);
        field.key(Left, 0);
        expect(field, "a|你😀b", "按左停在左端");
        field = selected(1, 4);
        field.key(Right, 0);
        expect(field, "a你😀|b", "按右停在右端");
        expect(selected(4, 1), "a[|你😀]b", "也可以往回选");
        expect(selected(0, -1), "[a你😀b|]", "负数是末尾");

        field = open("甲");
        field.compose("ni");
        const auto composed = field.revision();
        field.select(3, 3);
        check(field.revision() == composed, "引擎重复一遍现状不算变化");
        field.compose("nih");
        expect(field, "甲nih|", "还在拼的字也不受影响");
        field.close();
        check(!field.isOpen(), "关上");
    }
} // namespace

int main() {
    typing();
    moving();
    selecting();
    composing();
    limiting();
    engine();
    std::cout << checks - failures << " / " << checks << " 通过\n";
    return failures == 0 ? 0 : 1;
}
