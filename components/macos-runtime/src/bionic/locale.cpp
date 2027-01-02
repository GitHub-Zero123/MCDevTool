#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <clocale>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <string_view>

#include <xlocale.h>

#include "quad.hpp"
#include "topics.hpp"
#include "translate.hpp"

namespace runtime::bionic {
    namespace {
        constexpr std::size_t Illegal    = -1; // 同时 errno 是 EILSEQ
        constexpr std::size_t Incomplete = -2;

        // 返回字节数，编不了码时返回 0。
        int encode(std::uint32_t character, char* out) {
            const auto tail = [&](int shift) { return static_cast<char>(0x80 | (character >> shift & 0x3f)); };
            if (character < 0x80) {
                out[0] = static_cast<char>(character);
                return 1;
            }
            if (character < 0x800) {
                out[0] = static_cast<char>(0xc0 | character >> 6);
                out[1] = tail(0);
                return 2;
            }
            if (character < 0x10000) {
                if (character >= 0xd800 && character < 0xe000) {
                    return 0;
                }
                out[0] = static_cast<char>(0xe0 | character >> 12);
                out[1] = tail(6);
                out[2] = tail(0);
                return 3;
            }
            if (character < 0x110000) {
                out[0] = static_cast<char>(0xf0 | character >> 18);
                out[1] = tail(12);
                out[2] = tail(6);
                out[3] = tail(0);
                return 4;
            }
            return 0;
        }

        // 第一个字节决定的长度，不合法时为 0。
        std::size_t sequenceLength(unsigned char first) {
            return first < 0x80 ? 1 : first < 0xc2 ? 0 : first < 0xe0 ? 2 : first < 0xf0 ? 3 : first < 0xf5 ? 4 : 0;
        }

        // 安卓的 mbstate_t，8 字节：已经读到的半个字符。
        struct State {
            unsigned char bytes[4];
            unsigned char unused[4];
        };
        static_assert(sizeof(State) == 8);

        // 读一个字符：返回用掉的字节数，0 表示读到的是结束符。
        std::size_t decode(wchar_t* character, const char* text, std::size_t size, State* state) {
            static State shared;
            auto&        pending = (state == nullptr ? shared : *state).bytes;
            if (text == nullptr) {
                return decode(nullptr, "", 1, state);
            }
            std::size_t have = std::find(std::begin(pending), std::end(pending), 0) - pending;
            for (std::size_t used = 0; used < size;) {
                pending[have++]   = static_cast<unsigned char>(text[used++]);
                const auto length = sequenceLength(pending[0]);
                const bool valid  = length != 0 && (have == 1 || (pending[have - 1] & 0xc0) == 0x80);
                if (valid && have < length) {
                    continue;
                }
                std::uint32_t value = length < 2 ? pending[0] : pending[0] & (0x7f >> length);
                for (std::size_t index = 1; index < length; ++index) {
                    value = value << 6 | (pending[index] & 0x3f);
                }
                std::ranges::fill(pending, 0);
                constexpr std::array<std::uint32_t, 5> least{0, 0, 0x80, 0x800, 0x10000}; // 更短的写法不合法
                char                                   again[4];
                if (!valid || value < least[length] || encode(value, again) == 0) {
                    return fail(EILSEQ);
                }
                if (character != nullptr) {
                    *character = static_cast<wchar_t>(value);
                }
                return value == 0 ? 0 : used;
            }
            return Incomplete;
        }

        std::size_t characterLength(const char* text, std::size_t size, State* state) {
            return decode(nullptr, text, size, state);
        }
        int decodeStateless(wchar_t* character, const char* text, std::size_t size) {
            State      state{};
            const auto result = text == nullptr ? 0 : decode(character, text, size, &state);
            return result > size ? -1 : static_cast<int>(result);
        }

        std::size_t encodeCharacter(char* out, wchar_t character, State*) {
            if (out == nullptr) {
                return 1;
            }
            const int size = encode(static_cast<std::uint32_t>(character), out);
            return size == 0 ? fail(EILSEQ) : size;
        }

        // 一整段，最多读 size 个字节、写 capacity 个字符；out 为空时只计数。
        std::size_t
        decodeString(wchar_t* out, const char** text, std::size_t size, std::size_t capacity, State* state) {
            const char* cursor = *text;
            std::size_t count  = 0;
            while (out == nullptr || count < capacity) {
                wchar_t    character;
                const auto left = size - static_cast<std::size_t>(cursor - *text);
                if (left == 0) {
                    break;
                }
                const auto used = decode(&character, cursor, left, state);
                if (used == Illegal) {
                    if (out != nullptr) {
                        *text = cursor;
                    }
                    return Illegal;
                }
                if (used == Incomplete) {
                    cursor += left;
                    break;
                }
                if (out != nullptr) {
                    out[count] = character;
                }
                if (used == 0) {
                    cursor = nullptr; // 读到了结尾
                    break;
                }
                cursor += used;
                ++count;
            }
            if (out != nullptr) {
                *text = cursor;
            }
            return count;
        }
        std::size_t decodeWholeString(wchar_t* out, const char** text, std::size_t capacity, State* state) {
            return decodeString(out, text, SSIZE_MAX, capacity, state);
        }

        std::size_t encodeString(char* out, const wchar_t** text, std::size_t size, std::size_t capacity, State*) {
            const wchar_t* cursor = *text;
            std::size_t    count  = 0;
            for (; size > 0; --size, ++cursor) {
                char      bytes[4];
                const int length = encode(static_cast<std::uint32_t>(*cursor), bytes);
                if (length == 0) {
                    if (out != nullptr) {
                        *text = cursor;
                    }
                    return fail(EILSEQ);
                }
                if (out != nullptr) {
                    if (count + length > capacity) {
                        break;
                    }
                    std::memcpy(out + count, bytes, length);
                }
                if (*cursor == L'\0') {
                    cursor = nullptr;
                    break;
                }
                count += length;
            }
            if (out != nullptr) {
                *text = cursor;
            }
            return count;
        }
        std::size_t encodeWholeString(char* out, const wchar_t** text, std::size_t capacity, State* state) {
            return encodeString(out, text, SIZE_MAX, capacity, state);
        }

        wint_t widen(int byte) { return byte >= 0 && byte < 0x80 ? byte : WEOF; }
        int    narrowByte(wint_t character) { return character >= 0 && character < 0x80 ? character : EOF; }

        // 安卓只有“C”和“C.UTF-8”两种，区别只是一个字符最多几个字节。locale_t 就是指向这个数的指针。
        const std::size_t Plain   = 1;
        const std::size_t Unicode = 4;

        const std::size_t* const Global = reinterpret_cast<const std::size_t*>(-1); // LC_GLOBAL_LOCALE

        std::atomic<const std::size_t*> processLocale{&Unicode};
        thread_local const std::size_t* threadLocale = Global;

        const std::size_t* localeNamed(std::string_view name) {
            if (name == "C" || name == "POSIX") {
                return &Plain;
            }
            return name.empty() || name == "C.UTF-8" || name == "en_US.UTF-8" ? &Unicode : nullptr;
        }

        const std::size_t* newLocale(int, const char* name, const std::size_t*) {
            const auto* const locale = localeNamed(name);
            if (locale == nullptr) {
                fail(ENOENT);
            }
            return locale;
        }

        const std::size_t* useLocale(const std::size_t* locale) {
            const auto* const previous = threadLocale;
            if (locale != nullptr) {
                threadLocale = locale;
            }
            return previous;
        }

        void freeLocale(const std::size_t*) {}

        const char* setLocale(int category, const char* name) {
            constexpr int All = 6;
            if (category < 0 || category > All) {
                fail(EINVAL);
                return nullptr;
            }
            if (name != nullptr) {
                const auto* const locale = localeNamed(name);
                if (locale == nullptr) {
                    fail(ENOENT);
                    return nullptr;
                }
                processLocale = locale;
            }
            return processLocale == &Unicode ? "C.UTF-8" : "C";
        }

        std::size_t longestCharacter() { return *(threadLocale == Global ? processLocale.load() : threadLocale); }

        const lconv* conventions() {
            static const lconv value = [] {
                lconv result = *::localeconv_l(nullptr);
                // 没有规定的数值是 CHAR_MAX，安卓的 char 没有符号，所以是 255
                std::memset(
                    &result.int_frac_digits,
                    0xff,
                    offsetof(lconv, int_n_sign_posn) + 1 - offsetof(lconv, int_frac_digits)
                );
                return result;
            }();
            return &value;
        }

        // 安卓的 isalnum 和 ispunct 在头文件里就展开了，自己查这张表。下标是字符加 1，每个类别占一位。
        const char* characterTypes = [] {
            static std::array<char, 257> types{};
            for (int byte = 0; byte < 0x80; ++byte) {
                types[byte + 1] = std::isupper(byte) ? 1
                                : std::islower(byte) ? 2
                                : std::isdigit(byte) ? 4
                                : std::ispunct(byte) ? 0x10
                                                     : 0;
            }
            return types.data();
        }();

        // 宽字符的分类和大小写按 Unicode，与安卓一致；区域参数两边不通用，都不看。
        template <int (*Function)(wint_t, locale_t)>
        int classify(wint_t character, const void*) {
            return Function(character, unicode());
        }
        template <wint_t (*Function)(wint_t, locale_t)>
        wint_t convert(wint_t character, const void*) {
            return Function(character, unicode());
        }

        // 其余带 _l 的函数在安卓上也一概按“C”区域。
        QuadBits parseQuad(const char* text, char** end) {
            errno             = 0;
            const auto result = toQuad(::strtod(text, end));
            if (errno != 0) {
                fail(errno);
            }
            return result;
        }
        QuadBits parseWideQuad(const wchar_t* text, wchar_t** end) {
            errno             = 0;
            const auto result = toQuad(::wcstod(text, end));
            if (errno != 0) {
                fail(errno);
            }
            return result;
        }
    } // namespace

    locale_t unicode() {
        static const locale_t locale = ::newlocale(LC_CTYPE_MASK, "UTF-8", nullptr);
        return locale;
    }

    Symbols localeSymbols() {
        Symbols table{
            {"__ctype_get_mb_cur_max", address(longestCharacter)},
            {"_ctype_", &characterTypes},
            {"btowc", address(widen)},
            {"freelocale", address(freeLocale)},
            {"iswalpha_l", address(classify<::iswalpha_l>)},
            {"iswblank_l", address(classify<::iswblank_l>)},
            {"iswcntrl_l", address(classify<::iswcntrl_l>)},
            {"iswdigit_l", address(classify<::iswdigit_l>)},
            {"iswlower_l", address(classify<::iswlower_l>)},
            {"iswprint_l", address(classify<::iswprint_l>)},
            {"iswpunct_l", address(classify<::iswpunct_l>)},
            {"iswspace_l", address(classify<::iswspace_l>)},
            {"iswupper_l", address(classify<::iswupper_l>)},
            {"iswxdigit_l", address(classify<::iswxdigit_l>)},
            {"localeconv", address(conventions)},
            {"mbrlen", address(characterLength)},
            {"mbrtowc", address(decode)},
            {"mbsnrtowcs", address(decodeString)},
            {"mbsrtowcs", address(decodeWholeString)},
            {"mbtowc", address(decodeStateless)},
            {"newlocale", address(newLocale)},
            {"setlocale", address(setLocale)},
            {"strcoll_l", address(::strcmp)},
            {"strftime_l", address(::strftime)},
            {"strtod", adapted<::strtod>()},
            {"strtof", adapted<::strtof>()},
            {"strtol", adapted<::strtol>()},
            {"strtold", address(parseQuad)},
            {"strtold_l", address(parseQuad)},
            {"strtoll", adapted<::strtoll>()},
            {"strtoll_l", adapted<::strtoll>()},
            {"strtoul", adapted<::strtoul>()},
            {"strtoull", adapted<::strtoull>()},
            {"strtoull_l", adapted<::strtoull>()},
            {"strxfrm_l", address(::strlcpy)},
            {"towlower_l", address(convert<::towlower_l>)},
            {"towupper_l", address(convert<::towupper_l>)},
            {"uselocale", address(useLocale)},
            {"wcrtomb", address(encodeCharacter)},
            {"wcscoll_l", address(::wcscmp)},
            {"wcsnrtombs", address(encodeString)},
            {"wcsrtombs", address(encodeWholeString)},
            {"wcstod", adapted<::wcstod>()},
            {"wcstof", adapted<::wcstof>()},
            {"wcstol", adapted<::wcstol>()},
            {"wcstold", address(parseWideQuad)},
            {"wcstoll", adapted<::wcstoll>()},
            {"wcstoul", adapted<::wcstoul>()},
            {"wcstoull", adapted<::wcstoull>()},
            {"wcsxfrm_l", address(::wcslcpy)},
            {"wctob", address(narrowByte)},
        };
        direct(table, "atof atoi atol atoll isalnum isspace tolower wcslen wmemchr wmemcmp wmemcpy wmemmove");
        return table;
    }
} // namespace runtime::bionic
