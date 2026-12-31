#pragma once

namespace runtime {
    class Host;
}

// 引擎和它的库用到的 Java 类。每个方法做什么取自游戏安装包里的 dex，在这台机器上没有意义的写进 ignore。
namespace runtime::java {
    inline constexpr int  AndroidVersion = 32;
    inline constexpr auto DeviceName     = "macOS";
    inline constexpr auto PackageName    = "com.netease.mctest";

    void defineMainActivity(Host& host); // 游戏自己的活动，host 要一直有效
    void defineSystemClasses();          // android.*、java.*、org.fmod，以及设备信息
    void defineSecurityClasses();        // java.security：界面库用它验证自己的授权
    void defineHttpClasses();            // com.xbox.httpclient
} // namespace runtime::java
