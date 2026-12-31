#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace runtime::bionic {
    // 安卓路径 → 这台机器上的路径：应用自己的 /data/data/<包名>/ 就是数据目录，其余原样。
    std::string hostPath(const char* path);
    // open，参数是安卓的标志位；失败时返回 -1，安卓的 errno 已经设好。
    int openFile(const char* path, int flags, unsigned mode);
    // /proc 和 /sys 里引擎会读的几个文件，内容现生成；没有这个文件时为空。见 virtual_files.cpp。
    std::optional<std::string> virtualFile(std::string_view path);
} // namespace runtime::bionic
