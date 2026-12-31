#include "object.hpp"

#include <algorithm>
#include <cstdint>

#include "../log.hpp"

namespace runtime::java {
    namespace {
        constexpr std::string_view StringType = "Ljava/lang/String;";

        // 保护类、方法、字段的表和对象里的字段。只在查找时拿着，运行方法时不拿。
        std::recursive_mutex& tables() {
            static std::recursive_mutex mutex;
            return mutex;
        }

        std::unordered_map<std::string, std::shared_ptr<Class>>& classes() {
            static std::unordered_map<std::string, std::shared_ptr<Class>> all;
            return all;
        }

        std::string join(std::string_view name, std::string_view signature) {
            return std::string(name).append(signature);
        }

        bool isHigh(char32_t unit) { return unit >= 0xD800 && unit < 0xDC00; }
        bool isLow(char32_t unit) { return unit >= 0xDC00 && unit < 0xE000; }
    } // namespace

    String::String(std::u16string text) : Object(findClass("java/lang/String")), text(std::move(text)) {}

    ByteBuffer::ByteBuffer(void* address, jlong capacity)
    : Object(findClass("java/nio/ByteBuffer")),
      address(address),
      capacity(capacity) {}

    Method::Method(Class& owner, std::string_view name, std::string_view signature)
    : owner(owner),
      name(name),
      signature(signature) {
        const auto letter = [&](std::size_t& at) {
            const bool array = signature[at] == '[';
            while (at < signature.size() && signature[at] == '[') ++at;
            const char first = at < signature.size() ? signature[at] : 'V';
            if (first == 'L') at = std::min(signature.find(';', at), signature.size());
            return array ? 'L' : first;
        };
        std::size_t at = 1;
        for (; at < signature.size() && signature[at] != ')'; ++at) parameters += letter(at);
        if (++at < signature.size()) result = letter(at);
    }

    Field::Field(Class& owner, std::string_view name, std::string_view signature)
    : owner(owner),
      name(name),
      signature(signature),
      value{.object = signature == StringType ? string("") : nullptr} {}

    Value Field::read(const Object& object) {
        {
            const std::lock_guard lock(tables());
            if (const auto found = object.mFields.find(this); found != object.mFields.end()) {
                return found->second;
            }
        }
        if (!reported.exchange(true)) {
            logWarn("JNI", "没有这个字段：{}.{} {}", owner.name, name, signature);
        }
        return value;
    }

    void Field::write(Object& object, Value written) {
        const std::lock_guard lock(tables());
        object.mFields[this] = std::move(written);
    }

    Class& Class::type() const { return findClass("java/lang/Class"); }

    bool Class::extends(const Class& other) const {
        const auto* type = this;
        while (type != nullptr && type != &other) type = type->super;
        return type != nullptr;
    }

    Ref Class::create() { return mCreate != nullptr ? mCreate(*this) : std::make_shared<Object>(*this); }

    Method* Class::find(const std::string& key) {
        for (auto* type = this; type != nullptr; type = type->super) {
            if (const auto found = type->mMethods.find(key); found != type->mMethods.end()) {
                return &found->second;
            }
        }
        return nullptr;
    }

    Method& Class::define(std::string_view name, std::string_view signature) {
        const std::lock_guard lock(tables());
        return mMethods.try_emplace(join(name, signature), *this, name, signature).first->second;
    }

    Method& Class::method(std::string_view name, std::string_view signature) {
        const std::lock_guard lock(tables());
        auto* const           found = find(join(name, signature));
        return found != nullptr ? *found : define(name, signature);
    }

    Method& Class::overriding(Method& method) {
        if (this == &method.owner) {
            return method;
        }
        const std::lock_guard lock(tables());
        auto* const           found = find(join(method.name, method.signature));
        return found != nullptr ? *found : method;
    }

    Field& Class::field(std::string_view name, std::string_view signature) {
        const std::lock_guard lock(tables());
        const auto            key = join(name, signature);
        for (auto* type = this; type != nullptr; type = type->super) {
            if (const auto found = type->mFields.find(key); found != type->mFields.end()) {
                return found->second;
            }
        }
        return mFields.try_emplace(key, *this, name, signature).first->second;
    }

    Class& Class::ignore(std::initializer_list<std::string_view> methods) {
        for (const auto method : methods) {
            const auto split  = method.find('(');
            auto&      silent = define(method.substr(0, split), method.substr(split));
            silent.reported   = true;
        }
        return *this;
    }

    Class& Class::constant(std::string_view name, std::string_view signature, Value value) {
        auto& constant    = field(name, signature);
        constant.value    = std::move(value);
        constant.reported = true;
        return *this;
    }

    Class& defineClass(std::string_view name, std::string_view super) {
        const std::lock_guard lock(tables());
        Class* const          parent = name == "java/lang/Object" ? nullptr : &findClass(super);
        const auto            type   = std::make_shared<Class>(std::string(name), parent);
        return *classes().try_emplace(type->name, type).first->second;
    }

    Class& findClass(std::string_view name) {
        std::string path(name);
        std::ranges::replace(path, '.', '/');
        const std::lock_guard lock(tables());
        const auto            found = classes().find(path);
        return found != classes().end() ? *found->second : defineClass(path);
    }

    std::string encode(std::u16string_view text) {
        std::string bytes;
        bytes.reserve(text.size());
        for (std::size_t at = 0; at < text.size(); ++at) {
            char32_t code = text[at];
            if (isHigh(code) && at + 1 < text.size() && isLow(text[at + 1])) {
                code = 0x10000 + ((code - 0xD800) << 10) + (text[++at] - 0xDC00);
            }
            if (code != 0 && code < 0x80) {
                bytes += static_cast<char>(code);
                continue;
            }
            const int extra = code < 0x800 ? 1 : code < 0x10000 ? 2 : 3;
            bytes += static_cast<char>((extra == 1 ? 0xC0 : extra == 2 ? 0xE0 : 0xF0) | (code >> (6 * extra)));
            for (int rest = extra - 1; rest >= 0; --rest) {
                bytes += static_cast<char>(0x80 | ((code >> (6 * rest)) & 0x3F));
            }
        }
        return bytes;
    }

    std::u16string decode(std::string_view bytes) {
        std::u16string text;
        text.reserve(bytes.size());
        for (std::size_t at = 0; at < bytes.size();) {
            const auto        first = static_cast<unsigned char>(bytes[at++]);
            const std::size_t extra = first < 0xC0 ? 0 : first < 0xE0 ? 1 : first < 0xF0 ? 2 : 3;
            char32_t          code  = extra == 0 ? first : first & (0x3F >> extra);
            if ((first >= 0x80 && first < 0xC0) || first >= 0xF8 || at + extra > bytes.size()) {
                text += u'\uFFFD';
                continue;
            }
            for (std::size_t rest = 0; rest < extra; ++rest) {
                code = (code << 6) | (static_cast<unsigned char>(bytes[at++]) & 0x3F);
            }
            if (code >= 0x10000) {
                text += static_cast<char16_t>(0xD800 + ((code - 0x10000) >> 10));
                text += static_cast<char16_t>(0xDC00 + (code & 0x3FF));
            } else {
                text += static_cast<char16_t>(code);
            }
        }
        return text;
    }

    Ref string(std::string_view text) { return std::make_shared<String>(decode(text)); }

    std::string text(const Ref& string) {
        const auto* found = dynamic_cast<const String*>(string.get());
        return found != nullptr ? encode(found->text) : std::string{};
    }
} // namespace runtime::java
