#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>

#include <fcntl.h>
#include <unistd.h>

#include "files.hpp"
#include "format.hpp"
#include "topics.hpp"
#include "translate.hpp"
#include "varargs.hpp"

namespace runtime::bionic {
    namespace {
        // 旧的库把标准输入、输出和错误写成数组 __sF 里的地址；新的用 stdin 等三个指针变量。
        constexpr std::size_t FileSize = 152;
        std::byte             standardFiles[3][FileSize];

        // fopen 的模式 → open 的标志位（安卓的）。认不出时返回 -1。
        int openFlags(const char* mode) {
            constexpr int WriteOnly = 1;
            constexpr int ReadWrite = 2;
            constexpr int Create    = 0x40;
            constexpr int Exclusive = 0x80;
            constexpr int Truncate  = 0x200;
            constexpr int Append    = 0x400;
            constexpr int CloseExec = 0x80000;
            int           flags;
            switch (*mode) {
            case 'r':
                flags = 0;
                break;
            case 'w':
                flags = WriteOnly | Create | Truncate;
                break;
            case 'a':
                flags = WriteOnly | Create | Append;
                break;
            default:
                return fail(EINVAL);
            }
            if (std::strchr(mode, '+') != nullptr) {
                flags = (flags & ~WriteOnly) | ReadWrite;
            }
            flags |= std::strchr(mode, 'x') != nullptr ? Exclusive : 0;
            flags |= std::strchr(mode, 'e') != nullptr ? CloseExec : 0;
            return flags;
        }

        FILE* openStream(int descriptor, const char* mode) {
            // e 和 x 在打开时已经处理，系统不一定认得
            const char simple[]{*mode, std::strchr(mode, '+') != nullptr ? '+' : '\0', '\0'};
            return checked(::fdopen(descriptor, simple));
        }

        FILE* openNamed(const char* path, const char* mode) {
            const int flags      = openFlags(mode);
            const int descriptor = flags < 0 ? -1 : openFile(path, flags, 0666);
            if (descriptor < 0) {
                return nullptr;
            }
            FILE* const file = openStream(descriptor, mode);
            if (file == nullptr) {
                ::close(descriptor);
            } else if (*mode == 'a') {
                ::fseeko(file, 0, SEEK_END); // 系统的 fopen 会这样做，fdopen 不会，那样 ftell 是 0
            }
            return file;
        }

        FILE* reopen(const char* path, const char* mode, FILE* file) {
            return checked(::freopen(path == nullptr ? nullptr : hostPath(path).c_str(), mode, hostFile(file)));
        }

        void printError(const char* text) {
            std::fprintf(stderr, "%s: %s\n", text == nullptr ? "" : text, std::strerror(hostError(*androidErrno())));
        }

        int printTo(FILE* file, const char* format, AndroidVaList arguments) {
            PrintArguments print(format, arguments);
            return checked(::vfprintf_l(hostFile(file), unicode(), print.format(), print.list()));
        }
        int print(const char* format, AndroidVaList arguments) { return printTo(stdout, format, arguments); }

        int printToSized(char* out, std::size_t size, const char* format, AndroidVaList arguments) {
            PrintArguments print(format, arguments);
            return checked(::vsnprintf_l(out, size, unicode(), print.format(), print.list()));
        }
        int printToBuffer(char* out, const char* format, AndroidVaList arguments) {
            return printToSized(out, INT_MAX, format, arguments);
        }
        // 编译器知道缓冲区大小时改用这两个，多出来的参数是标志和那个大小。
        int printToSizedChecked(
            char*       out,
            std::size_t size,
            int,
            std::size_t   capacity,
            const char*   format,
            AndroidVaList arguments
        ) {
            if (size > capacity) {
                std::abort();
            }
            return printToSized(out, size, format, arguments);
        }
        int
        printToBufferChecked(char* out, int flags, std::size_t capacity, const char* format, AndroidVaList arguments) {
            static_cast<void>(flags);
            const int length = printToSized(out, capacity, format, arguments);
            if (length >= 0 && static_cast<std::size_t>(length) >= capacity) {
                std::abort();
            }
            return length;
        }

        int printToNew(char** out, const char* format, AndroidVaList arguments) {
            PrintArguments print(format, arguments);
            return checked(::vasprintf_l(out, unicode(), print.format(), print.list()));
        }

        int printWide(wchar_t* out, std::size_t size, const wchar_t* format, AndroidVaList arguments) {
            // 只用来数参数，非 ASCII 的字符不影响
            std::string outline(std::wcslen(format), '\0');
            std::transform(format, format + outline.size(), outline.begin(), [](wchar_t character) {
                return character < 0x80 ? static_cast<char>(character) : '?';
            });
            PrintArguments print(outline.c_str(), arguments);
            return checked(::vswprintf_l(out, size, unicode(), format, print.list()));
        }

        int scanText(const char* text, const char* format, AndroidVaList arguments) {
            ScanArguments scan(format, arguments);
            return checked(::vsscanf_l(text, unicode(), format, scan.list()));
        }
        int scanFile(FILE* file, const char* format, AndroidVaList arguments) {
            ScanArguments scan(format, arguments);
            return checked(::vfscanf_l(hostFile(file), unicode(), format, scan.list()));
        }

        wint_t putWide(wchar_t character, FILE* file) { return ::fputwc_l(character, file, unicode()); }
        wint_t getWide(FILE* file) { return ::fgetwc_l(file, unicode()); }
        wint_t ungetWide(wint_t character, FILE* file) { return ::ungetwc_l(character, file, unicode()); }
    } // namespace

    FILE* hostFile(FILE* file) {
        const auto offset = reinterpret_cast<std::uintptr_t>(file) - reinterpret_cast<std::uintptr_t>(standardFiles);
        if (offset >= sizeof(standardFiles)) {
            return file;
        }
        return offset < FileSize ? stdin : offset < 2 * FileSize ? stdout : stderr;
    }

    Symbols stdioSymbols() {
        // mcdk 逐行读引擎的输出，接到管道上时默认却要攒满一大块才送出。缓冲区要装得下一整行，免得和日志混在一起
        std::setvbuf(stdout, nullptr, _IOLBF, 1 << 16);
        return {
            {"__sF", standardFiles},
            {"__vsnprintf_chk", address(printToSizedChecked)},
            {"__vsprintf_chk", address(printToBufferChecked)},
            {"clearerr", adapted<::clearerr>()},
            {"fclose", adapted<::fclose>()},
            {"fdopen", address(openStream)},
            {"feof", adapted<::feof>()},
            {"ferror", adapted<::ferror>()},
            {"fflush", adapted<::fflush>()},
            {"fgets", adapted<::fgets>()},
            {"fileno", adapted<::fileno>()},
            {"fopen", address(openNamed)},
            {"fprintf", address(variadicEntry<printTo, 2>)},
            {"fputc", adapted<::fputc>()},
            {"fputs", adapted<::fputs>()},
            {"fputwc", adapted<putWide>()},
            {"fread", adapted<::fread>()},
            {"freopen", address(reopen)},
            {"fscanf", address(variadicEntry<scanFile, 2>)},
            {"fseek", adapted<::fseek>()},
            {"fseeko", adapted<::fseeko>()},
            {"ftell", adapted<::ftell>()},
            {"ftello", adapted<::ftello>()},
            {"fwrite", adapted<::fwrite>()},
            {"getc", adapted<::fgetc>()},
            {"getwc", adapted<getWide>()},
            {"perror", address(printError)},
            {"printf", address(variadicEntry<print, 1>)},
            {"putc", adapted<::fputc>()},
            {"putchar", adapted<::putchar>()},
            {"puts", adapted<::puts>()},
            {"rewind", adapted<::rewind>()},
            {"setbuf", adapted<::setbuf>()},
            {"setvbuf", adapted<::setvbuf>()},
            {"snprintf", address(variadicEntry<printToSized, 3>)},
            {"sprintf", address(variadicEntry<printToBuffer, 2>)},
            {"sscanf", address(variadicEntry<scanText, 2>)},
            {"stderr", &stderr},
            {"stdin", &stdin},
            {"stdout", &stdout},
            {"swprintf", address(variadicEntry<printWide, 3>)},
            {"tmpfile", adapted<::tmpfile>()},
            {"ungetc", adapted<::ungetc>()},
            {"ungetwc", adapted<ungetWide>()},
            {"vasprintf", address(printToNew)},
            {"vfprintf", address(printTo)},
            {"vsnprintf", address(printToSized)},
            {"vsprintf", address(printToBuffer)},
            {"vsscanf", address(scanText)},
        };
    }
} // namespace runtime::bionic
