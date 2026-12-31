#pragma once

#include <atomic>
#include <concepts>
#include <cstddef>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include <jni.h>

// 引擎眼里的 Java 对象。这里没有字节码：一个类是一张表，方法是 C++ 函数。
// 引擎问到而表里没有的类、方法、字段当场补一个占位的，用到时在日志里记一次，返回零值。
namespace runtime::java {
    class Class;
    class Object;
    struct Field;
    using Ref = std::shared_ptr<Object>;

    // 参数、返回值、字段的内容：基本类型在 raw 里，对象在 object 里。
    struct Value {
        jvalue raw{.j = 0}; // 写成 {} 只清第一个成员，那是一个字节
        Ref    object;
    };

    class Object : public std::enable_shared_from_this<Object> {
    public:
        explicit Object(Class& type) : mType(type) {}
        virtual ~Object()                = default;
        Object(const Object&)            = delete;
        Object& operator=(const Object&) = delete;

        [[nodiscard]] virtual Class& type() const { return mType; }

        std::recursive_mutex monitor; // synchronized

    private:
        friend struct Field;
        Class&                                  mType;
        std::unordered_map<const Field*, Value> mFields; // 只有写过的字段
    };

    class String : public Object {
    public:
        explicit String(std::u16string text);
        const std::u16string text;
    };

    class Array : public Object {
    public:
        using Object::Object;
        [[nodiscard]] virtual std::size_t size() const = 0;
        [[nodiscard]] virtual void*       data()       = 0;
    };

    template <class T> // jint 这样的基本类型，或者 Ref
    class ArrayOf : public Array {
    public:
        ArrayOf(Class& type, std::vector<T> elements) : Array(type), elements(std::move(elements)) {}
        [[nodiscard]] std::size_t size() const override { return elements.size(); }
        [[nodiscard]] void*       data() override { return elements.data(); }

        std::vector<T> elements;
    };

    class ByteBuffer : public Object {
    public:
        ByteBuffer(void* address, jlong capacity);
        void* const address; // 归创建它的一方所有
        const jlong capacity;
    };

    class Throwable : public Object {
    public:
        Throwable(Class& type, std::string message) : Object(type), message(std::move(message)) {}
        const std::string message;
    };

    using Function = std::function<Value(Object* self, std::span<const Value> arguments)>;

    struct Method {
        Method(Class& owner, std::string_view name, std::string_view signature);

        Class&             owner;
        const std::string  name;
        const std::string  signature;
        std::string        parameters; // 每个参数一个字母：ZBCSIJFD，对象和数组都是 L
        char               result = 'V';
        Function           function;        // 空的就是占位的
        std::atomic<void*> native{nullptr}; // 引擎用 RegisterNatives 登记的，优先于 function
        std::atomic<bool>  reported{false};
    };

    struct Field {
        Field(Class& owner, std::string_view name, std::string_view signature);

        [[nodiscard]] Value read(const Object& object);
        void                write(Object& object, Value value);

        Class&            owner;
        const std::string name;
        const std::string signature;
        Value             value; // 对象里没有写过时的内容，静态字段也在这里
        std::atomic<bool> reported{false};
    };

    template <class F>
    struct Signature;

    class Class : public Object {
    public:
        Class(std::string name, Class* super) : Object(*this), name(std::move(name)), super(super) {}
        [[nodiscard]] Class& type() const override; // java/lang/Class

        const std::string name;  // “java/lang/String”，数组是 “[I”、“[Ljava/lang/String;”
        Class* const      super; // 只有 java/lang/Object 没有

        [[nodiscard]] bool extends(const Class& other) const;
        [[nodiscard]] Ref  create();

        // 先找自己再找父类，都没有时在自己这里补一个占位的。返回的引用一直有效。
        Method& method(std::string_view name, std::string_view signature);
        Field&  field(std::string_view name, std::string_view signature);
        // 这个类的对象调用 method 时真正该运行的那个。
        Method& overriding(Method& method);

        // 写出一个类。签名从函数的类型得出；涉及别的类时推不出来，要另外给。
        // 第一个参数是对象的引用时，它就是 this。
        template <class F>
        Class& add(std::string_view name, F function) {
            return add(name, Signature<F>::text(), std::move(function));
        }
        template <class F>
        Class& add(std::string_view name, std::string_view signature, F function) {
            define(name, signature).function = Signature<F>::adapt(std::move(function));
            return *this;
        }
        // 在这台机器上没有事情可做的方法，写成 “名字(参数)返回值”：返回零值，不记日志。
        Class& ignore(std::initializer_list<std::string_view> methods);
        Class& constant(std::string_view name, std::string_view signature, Value value);
        // 用 new 创建的对象是 T。
        template <std::derived_from<Object> T>
        Class& instances() {
            mCreate = [](Class& type) -> Ref { return std::make_shared<T>(type); };
            return *this;
        }

    private:
        Method& define(std::string_view name, std::string_view signature);
        Method* find(const std::string& key);

        std::unordered_map<std::string, Method> mMethods; // 名字和签名连在一起作键
        std::unordered_map<std::string, Field>  mFields;
        Ref (*mCreate)(Class&) = nullptr;
    };

    // 名字用 “/” 或 “.” 分隔都行。没有见过的类当场补一个空的，所以总有结果。
    Class& findClass(std::string_view name);
    Class& defineClass(std::string_view name, std::string_view super = "java/lang/Object");

    // 字符串和安卓的虚拟机一样转换：成对的代理项写成 4 字节的 UTF-8（引擎把结果当普通的 UTF-8 用），
    // 单独的写成 3 字节，0 写成 C0 80，C 字符串不会在中间断掉。读的时候两种写法都认。
    std::string    encode(std::u16string_view text);
    std::u16string decode(std::string_view bytes);

    Ref         string(std::string_view text);
    std::string text(const Ref& string); // 不是字符串时为空

    // C++ 类型和 Java 类型的对应。
    template <class T>
    struct Type;

    template <class T, char Letter, auto Member>
    struct Primitive {
        static std::string signature() { return {Letter}; }
        static T           from(const Value& value) { return static_cast<T>(value.raw.*Member); }
        static Value       to(T value) {
            Value result;
            result.raw.*Member = value;
            return result;
        }
    };
    // clang-format off
    template <> struct Type<bool>     : Primitive<bool, 'Z', &jvalue::z> {};
    template <> struct Type<jboolean> : Primitive<jboolean, 'Z', &jvalue::z> {};
    template <> struct Type<jbyte>    : Primitive<jbyte, 'B', &jvalue::b> {};
    template <> struct Type<jchar>    : Primitive<jchar, 'C', &jvalue::c> {};
    template <> struct Type<jshort>   : Primitive<jshort, 'S', &jvalue::s> {};
    template <> struct Type<jint>     : Primitive<jint, 'I', &jvalue::i> {};
    template <> struct Type<jlong>    : Primitive<jlong, 'J', &jvalue::j> {};
    template <> struct Type<jfloat>   : Primitive<jfloat, 'F', &jvalue::f> {};
    template <> struct Type<jdouble>  : Primitive<jdouble, 'D', &jvalue::d> {};
    // clang-format on

    template <>
    struct Type<Ref> {
        static std::string signature() { return "Ljava/lang/Object;"; }
        static Ref         from(const Value& value) { return value.object; }
        static Value       to(Ref value) { return {.object = std::move(value)}; }
    };
    template <>
    struct Type<std::string> {
        static std::string signature() { return "Ljava/lang/String;"; }
        static std::string from(const Value& value) { return text(value.object); }
        static Value       to(std::string_view value) { return {.object = string(value)}; }
    };
    template <>
    struct Type<const char*> : Type<std::string> {};

    template <class T>
    struct Type<std::vector<T>> {
        // 字符串数组的元素是对象，其余数组直接放基本类型。
        static constexpr bool Objects = std::same_as<T, std::string>;
        using Element                 = std::conditional_t<Objects, Ref, T>;

        static std::string    signature() { return "[" + Type<T>::signature(); }
        static std::vector<T> from(const Value& value) {
            const auto array = std::dynamic_pointer_cast<ArrayOf<Element>>(value.object);
            if constexpr (Objects) {
                std::vector<T> result;
                for (const auto& element : array ? array->elements : std::vector<Ref>{})
                    result.push_back(text(element));
                return result;
            } else {
                return array ? array->elements : std::vector<T>{};
            }
        }
        static Value to(std::vector<T> value) {
            auto& type = findClass(signature());
            if constexpr (Objects) {
                std::vector<Ref> elements;
                for (const auto& element : value) elements.push_back(string(element));
                return {.object = std::make_shared<ArrayOf<Ref>>(type, std::move(elements))};
            } else {
                return {.object = std::make_shared<ArrayOf<T>>(type, std::move(value))};
            }
        }
    };

    // 把 C++ 函数包成 Java 方法：由参数和返回值的类型得出签名，调用时逐个转换。
    template <class R, class... A>
    struct Adapter {
        static std::string text() {
            std::string result = "(" + (std::string{} + ... + Type<std::remove_cvref_t<A>>::signature()) + ")";
            if constexpr (std::is_void_v<R>) {
                return result + "V";
            } else {
                return result + Type<R>::signature();
            }
        }
        template <class F>
        static Function adapt(F function) {
            return [function = std::move(function)](Object*, std::span<const Value> arguments) {
                return call(function, arguments, std::index_sequence_for<A...>{});
            };
        }

        template <std::size_t... I>
        static Value
        call(const auto& function, [[maybe_unused]] std::span<const Value> arguments, std::index_sequence<I...>) {
            if constexpr (std::is_void_v<R>) {
                function(Type<std::remove_cvref_t<A>>::from(arguments[I])...);
                return {};
            } else {
                return Type<R>::to(function(Type<std::remove_cvref_t<A>>::from(arguments[I])...));
            }
        }
    };

    template <class R, class Self, class... A>
    struct MemberAdapter : Adapter<R, A...> {
        template <class F>
        static Function adapt(F function) {
            return [function = std::move(function)](Object* self, std::span<const Value> arguments) {
                const auto bound = [&](A... values) -> R {
                    return function(static_cast<Self&>(*self), std::move(values)...);
                };
                return Adapter<R, A...>::call(bound, arguments, std::index_sequence_for<A...>{});
            };
        }
    };

    template <class F> // lambda
    struct Signature : Signature<decltype(&F::operator())> {};
    template <class R, class... A>
    struct Signature<R (*)(A...)> : Adapter<R, A...> {};
    template <class F, class R, class... A>
    struct Signature<R (F::*)(A...) const> : Adapter<R, A...> {};
    template <class F, class R, std::derived_from<Object> Self, class... A>
    struct Signature<R (F::*)(Self&, A...) const> : MemberAdapter<R, Self, A...> {};

    // 每次返回一个新对象的方法。
    inline auto creator(std::string_view name) {
        return [name] { return findClass(name).create(); };
    }
} // namespace runtime::java
