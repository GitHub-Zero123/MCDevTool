#pragma once

namespace runtime {
    constexpr int RightSide = 256; // 左右成对的键，右边那个的 code 加上它

    // 控制通道的 mods，也用来表示按着哪些修饰键。
    enum Modifier { Shift = 1, Ctrl = 2, Command = 4, Option = 8 };

    // 引擎认识的一个键。
    struct Key {
        int  code;        // Windows 键码，控制通道和引擎的脚本接口用它
        int  android;     // AKEYCODE_*
        int  mac;         // Mac 键盘上的位置，没有这个键时为 -1
        char plain   = 0; // 美式键盘上打出的字符，不打字的键为 0
        char shifted = 0;
    };

    const Key* keyForCode(int code);
    const Key* keyForMac(int position);
} // namespace runtime
