#include "translate.hpp"

#include <algorithm>
#include <array>
#include <ranges>
#include <string>

#include <dlfcn.h>

#include "../log.hpp"

namespace runtime::bionic {
    namespace {
        // 1 到 34 两边相同，除了 EDEADLK 和 EAGAIN 对调。
        constexpr Flag Errors[]{
            {11, EAGAIN},
            {35, EDEADLK},
            {36, ENAMETOOLONG},
            {37, ENOLCK},
            {38, ENOSYS},
            {39, ENOTEMPTY},
            {40, ELOOP},
            {42, ENOMSG},
            {43, EIDRM},
            {60, ENOSTR},
            {61, ENODATA},
            {62, ETIME},
            {63, ENOSR},
            {66, EREMOTE},
            {67, ENOLINK},
            {71, EPROTO},
            {72, EMULTIHOP},
            {74, EBADMSG},
            {75, EOVERFLOW},
            {84, EILSEQ},
            {87, EUSERS},
            {88, ENOTSOCK},
            {89, EDESTADDRREQ},
            {90, EMSGSIZE},
            {91, EPROTOTYPE},
            {92, ENOPROTOOPT},
            {93, EPROTONOSUPPORT},
            {94, ESOCKTNOSUPPORT},
            {95, EOPNOTSUPP},
            {95, ENOTSUP},
            {96, EPFNOSUPPORT},
            {97, EAFNOSUPPORT},
            {98, EADDRINUSE},
            {99, EADDRNOTAVAIL},
            {100, ENETDOWN},
            {101, ENETUNREACH},
            {102, ENETRESET},
            {103, ECONNABORTED},
            {104, ECONNRESET},
            {105, ENOBUFS},
            {106, EISCONN},
            {107, ENOTCONN},
            {108, ESHUTDOWN},
            {109, ETOOMANYREFS},
            {110, ETIMEDOUT},
            {111, ECONNREFUSED},
            {112, EHOSTDOWN},
            {113, EHOSTUNREACH},
            {114, EALREADY},
            {115, EINPROGRESS},
            {116, ESTALE},
            {122, EDQUOT},
            {125, ECANCELED},
            {130, EOWNERDEAD},
            {131, ENOTRECOVERABLE},
        };
        constexpr int Shared = 34;

        // 下标是苹果的错误码。没有对应的归为 EINVAL。
        constexpr auto AndroidErrors = [] {
            std::array<std::uint8_t, ELAST + 1> table{};
            for (std::size_t error = 0; error < table.size(); ++error) {
                table[error] = error <= Shared ? error : EINVAL;
            }
            for (const auto& [android, host] : Errors) {
                table[host] = android;
            }
            return table;
        }();
    } // namespace

    int translateError(int error) {
        return error >= 0 && error < static_cast<int>(AndroidErrors.size()) ? AndroidErrors[error] : EINVAL;
    }

    int hostError(int error) {
        const auto* const found = std::ranges::find(Errors, error, &Flag::android);
        return found != std::end(Errors) ? found->host : error <= Shared ? error : -1;
    }

    int* androidErrno() {
        thread_local int value = 0;
        return &value;
    }

    void direct(Symbols& table, std::string_view names) {
        for (const auto part : std::views::split(names, ' ')) {
            const std::string name(part.begin(), part.end());
            void* const       function = dlsym(RTLD_DEFAULT, name.c_str());
            if (function == nullptr) {
                fatal("Runtime", "系统里没有函数 " + name);
            }
            table.emplace(name, function);
        }
    }
} // namespace runtime::bionic
