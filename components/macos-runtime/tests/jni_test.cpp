// 小虚拟机里不需要游戏就能验证的部分：引用和帧、字符串、数组、三种调用方式、异常、本地方法、占位、多线程。
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

#include "../src/bionic/varargs.hpp"
#include "../src/jni/environment.hpp"
#include "../src/log.hpp"
#include "../src/symbols.hpp"

namespace {
    using namespace runtime::java;

    int failures = 0;
    int checks   = 0;

    void check(bool condition, const std::string& what) {
        ++checks;
        if (!condition) {
            ++failures;
            std::cerr << "FAILED: " << what << '\n';
        }
    }

    std::mutex               logMutex;
    std::vector<std::string> logged;

    std::size_t countLogged(std::string_view part) {
        const std::lock_guard lock(logMutex);
        std::size_t           count = 0;
        for (const auto& line : logged) count += line.find(part) != std::string::npos;
        return count;
    }

    JNIEnv* attach() {
        JNIEnv* env = nullptr;
        virtualMachine()->AttachCurrentThread(&env, nullptr);
        return env;
    }

    std::string read(JNIEnv* env, jobject string) {
        const auto* bytes = env->GetStringUTFChars(static_cast<jstring>(string), nullptr);
        std::string result(bytes != nullptr ? bytes : "(null)");
        env->ReleaseStringUTFChars(static_cast<jstring>(string), bytes);
        return result;
    }

    // 安卓的编译器给变参函数传参数时的样子：整数占一个通用寄存器，浮点数按 double 进浮点寄存器，
    // 用完之后每个占栈上 8 字节。把整数都放宽到 8 字节，苹果的编译器调用固定参数的函数时也是这样传的。
    template <class T>
    auto widen(T value) {
        if constexpr (std::is_floating_point_v<T>) {
            return static_cast<double>(value);
        } else if constexpr (std::is_integral_v<T>) {
            return static_cast<jlong>(value);
        } else {
            return value; // 指针
        }
    }

    template <class R, class... Fixed, class... A>
    R callAsAndroid(R (*function)(Fixed..., ...), A... arguments) {
        using Call = R (*)(decltype(widen(arguments))...);
        return reinterpret_cast<Call>(runtime::address(function))(widen(arguments)...);
    }

    // 安卓的 va_list，按 AAPCS64 手工摆好：前 Named 个通用寄存器已经被固定参数用掉。
    class HandMadeList {
    public:
        template <class... A>
        explicit HandMadeList(int named, A... arguments) : mGeneralUsed(named) {
            (add(widen(arguments)), ...);
        }
        [[nodiscard]] runtime::AndroidVaList list(int named) const {
            const struct {
                const void* stack;
                const void* generalTop;
                const void* vectorTop;
                int         generalOffset;
                int         vectorOffset;
            } raw{mStack.data(), mGeneral.data() + 8, mVector.data() + 16, (named - 8) * 8, -128};
            return std::bit_cast<runtime::AndroidVaList>(raw);
        }

    private:
        void add(double value) {
            const auto bits = std::bit_cast<std::uint64_t>(value);
            if (mVectorsUsed < 8) {
                mVector[2 * mVectorsUsed++] = bits;
            } else {
                mStack.push_back(bits);
            }
        }
        void add(jlong value) {
            // 只有低 32 位是 int 的内容，高位是什么都有可能。
            const auto bits =
                static_cast<std::uint64_t>(value) ^ (value == static_cast<jint>(value) ? 0xDEADBEEFull << 32 : 0);
            put(bits);
        }
        void add(jobject value) { put(reinterpret_cast<std::uint64_t>(value)); }
        void put(std::uint64_t bits) {
            if (mGeneralUsed < 8) {
                mGeneral[mGeneralUsed++] = bits;
            } else {
                mStack.push_back(bits);
            }
        }

        std::array<std::uint64_t, 8>  mGeneral{};
        std::array<std::uint64_t, 16> mVector{};
        std::vector<std::uint64_t>    mStack;
        int                           mGeneralUsed;
        int                           mVectorsUsed = 0;
    };

    // 表里的 V 函数收的是安卓的 va_list，头文件里写的是本机的类型。
    template <class R, class... A, class... Fixed>
    R callList(R (*function)(A...), const HandMadeList& list, Fixed... fixed) {
        using Call = R (*)(Fixed..., runtime::AndroidVaList);
        return reinterpret_cast<Call>(runtime::address(function))(fixed..., list.list(sizeof...(Fixed)));
    }

    std::string describe(
        jint               i,
        jlong              j,
        jfloat             f,
        jdouble            d,
        bool               z,
        jbyte              b,
        jchar              c,
        jshort             s,
        const std::string& text,
        jint               last,
        jdouble            tail
    ) {
        return std::format("{} {} {} {} {} {} {} {} {} {} {}", i, j, f, d, z, b, c, s, text, last, tail);
    }
    const std::string Mixed     = "-7 81985529216486895 1.5 -2.25 true -8 65535 -300 你好😀 99 0.125";
    constexpr auto*   Signature = "(IJFDZBCSLjava/lang/String;ID)Ljava/lang/String;";
    constexpr jlong   Large     = 81985529216486895;

    void defineTestClasses() {
        defineClass("test/Base")
            .add(
                "mixed",
                [](jint        i,
                   jlong       j,
                   jfloat      f,
                   jdouble     d,
                   bool        z,
                   jbyte       b,
                   jchar       c,
                   jshort      s,
                   std::string text,
                   jint        last,
                   jdouble     tail) { return describe(i, j, f, d, z, b, c, s, text, last, tail); }
            )
            .add(
                "sum",
                [](jdouble a,
                   jdouble b,
                   jdouble c,
                   jdouble d,
                   jdouble e,
                   jdouble f,
                   jdouble g,
                   jdouble h,
                   jdouble i,
                   jfloat  j,
                   jint    k) { return a + b + c + d + e + f + g + h + i + j + k; }
            )
            .add("flag", [](jint value) { return value > 0; })
            .add("letter", [](jint value) { return static_cast<jchar>(value); })
            .add("tiny", [](jint value) { return static_cast<jbyte>(value); })
            .add("small", [](jint value) { return static_cast<jshort>(value); })
            .add("number", [](jint value) { return value + 1; })
            .add("large", [](jlong value) { return value - 1; })
            .add("half", [](jfloat value) { return value / 2; })
            .add("who", [] { return "base"; })
            .add("self", [](Object& self) { return self.type().name; })
            .add("echo", [](Ref object) { return object; })
            .add(
                "names",
                [](std::vector<std::string> names) {
                    names.push_back("末尾");
                    return names;
                }
            )
            .add("bytes", [](std::vector<jbyte> bytes) { return static_cast<jint>(bytes.size()); })
            .add("fail", [] { throw std::runtime_error("坏了"); })
            .add("<init>", [](Object&, jint) {})
            .constant("LIMIT", "I", Type<jint>::to(42));
        defineClass("test/Derived", "test/Base").add("who", [] { return "derived"; }).ignore({"nothing(I)Z"});
    }

    void testReferences(JNIEnv* env) {
        const auto            type   = env->FindClass("test/Base");
        const auto            object = env->AllocObject(type);
        std::weak_ptr<Object> alive  = Environment::resolve(object);

        const auto copy = env->NewLocalRef(object);
        check(copy != object && env->IsSameObject(copy, object), "NewLocalRef 给出另一个指向同一对象的引用");
        const auto global = env->NewGlobalRef(object);
        const auto weak   = env->NewWeakGlobalRef(object);
        check(
            env->GetObjectRefType(object) == JNILocalRefType && env->GetObjectRefType(global) == JNIGlobalRefType
                && env->GetObjectRefType(weak) == JNIWeakGlobalRefType
                && env->GetObjectRefType(nullptr) == JNIInvalidRefType,
            "引用的种类分得清"
        );

        env->PushLocalFrame(8);
        const auto            inner  = env->NewLocalRef(global);
        const auto            other  = env->NewStringUTF("帧里的字符串");
        std::weak_ptr<Object> string = Environment::resolve(other);
        const auto            outer  = env->PopLocalFrame(inner);
        check(env->IsSameObject(outer, object) && string.expired(), "离开一帧放掉其中的引用，只留下交出来的那个");
        check(env->PopLocalFrame(nullptr) == nullptr && env->IsSameObject(copy, object), "多退一次不影响最外面一帧");

        for (const auto reference : {object, copy, outer}) env->DeleteLocalRef(reference);
        check(!alive.expired() && !env->IsSameObject(weak, nullptr), "全局引用留住对象");
        env->DeleteGlobalRef(global);
        check(
            alive.expired() && env->IsSameObject(weak, nullptr) && env->NewLocalRef(weak) == nullptr,
            "弱引用不留住对象，之后等于 null"
        );
        env->DeleteWeakGlobalRef(weak);
        env->DeleteLocalRef(nullptr);
        env->DeleteGlobalRef(nullptr);

        // 长期不退出一帧的线程反复建引用、删引用，不能越积越多。
        env->PushLocalFrame(8);
        const auto first = env->NewStringUTF("a");
        env->DeleteLocalRef(first);
        bool reused = true;
        for (int round = 0; round < 1000; ++round) {
            const auto a = env->NewStringUTF("a");
            const auto b = env->NewStringUTF("b");
            reused       = reused && a == first;
            env->DeleteLocalRef(a);
            env->DeleteLocalRef(b);
        }
        env->PopLocalFrame(nullptr);
        check(reused, "删掉的局部引用的位置会再用");

        check(env->NewGlobalRef(nullptr) == nullptr && env->NewLocalRef(nullptr) == nullptr, "null 的引用还是 null");
        const auto derived = env->FindClass("test/Derived");
        check(
            env->IsAssignableFrom(derived, type) && !env->IsAssignableFrom(type, derived)
                && env->IsSameObject(env->GetSuperclass(derived), type)
                && env->GetSuperclass(env->FindClass("java/lang/Object")) == nullptr,
            "父类关系"
        );
        const auto child = env->AllocObject(derived);
        check(
            env->IsInstanceOf(child, type) && env->IsSameObject(env->GetObjectClass(child), derived)
                && env->IsInstanceOf(nullptr, type) && !env->IsInstanceOf(env->NewStringUTF(""), type),
            "对象的类"
        );
        check(
            env->IsSameObject(env->GetObjectClass(type), env->FindClass("java/lang/Class")),
            "类的类是 java.lang.Class"
        );
        check(
            env->IsSameObject(env->FindClass("java.lang.String"), env->FindClass("java/lang/String")),
            "类名用点分隔也行"
        );
        check(env->MonitorEnter(child) == JNI_OK && env->MonitorEnter(child) == JNI_OK, "同一线程可以再次锁住");
        check(env->MonitorExit(child) == JNI_OK && env->MonitorExit(child) == JNI_OK, "解锁");
    }

    void testStrings(JNIEnv* env) {
        const std::string text   = "a你好😀é";
        const auto        string = env->NewStringUTF(text.c_str());
        check(env->GetStringLength(string) == 6, "长度按 UTF-16 的单元数，表情占两个");
        check(env->GetStringUTFLength(string) == static_cast<jsize>(text.size()), "UTF-8 的长度");
        check(read(env, string) == text, "基本平面之外的字符来回不变，是普通的 4 字节 UTF-8");

        const auto* units = env->GetStringChars(string, nullptr);
        check(units[3] == 0xD83D && units[4] == 0xDE00 && units[6] == 0, "内部是代理对，末尾有 0");
        env->ReleaseStringChars(string, units);
        const auto same = env->NewStringUTF("a你好\xED\xA0\xBD\xED\xB8\x80é");
        check(read(env, same) == text, "两个 3 字节写成的代理对也认");

        const jchar odd[]{'x', 0xD83D, 0, 'y'};
        const auto  strange = env->NewString(odd, 4);
        check(read(env, strange) == "x\xED\xA0\xBD\xC0\x80y", "单独的代理项写成 3 字节，0 写成 C0 80");
        jchar back[2]{};
        env->GetStringRegion(string, 3, 2, back);
        char bytes[8]{};
        env->GetStringUTFRegion(string, 1, 2, bytes);
        check(back[0] == 0xD83D && back[1] == 0xDE00 && std::string(bytes) == "你好", "取一段");
        env->GetStringRegion(string, 5, 2, back);
        check(env->ExceptionCheck() == JNI_TRUE, "取的范围超出时抛异常");
        env->ExceptionClear();
        check(env->NewStringUTF(nullptr) == nullptr && env->GetStringUTFChars(nullptr, nullptr) == nullptr, "null");
        check(
            read(
                env,
                env->NewStringUTF(
                    "\xFF"
                    "a\xE4\xBD"
                )
            ) == "\uFFFDa\uFFFD\uFFFD",
            "不合格式的字节换成替代字符"
        );
        check(read(env, env->NewStringUTF("")).empty(), "空字符串");
    }

    void testArrays(JNIEnv* env) {
        const auto numbers = env->NewIntArray(5);
        const jint source[]{1, 2, 3};
        env->SetIntArrayRegion(numbers, 1, 3, source);
        jboolean copied   = JNI_TRUE;
        auto*    elements = env->GetIntArrayElements(numbers, &copied);
        elements[4]       = 9;
        env->ReleaseIntArrayElements(numbers, elements, 0);
        jint target[5]{};
        env->GetIntArrayRegion(numbers, 0, 5, target);
        check(
            env->GetArrayLength(numbers) == 5 && target[0] == 0 && target[1] == 1 && target[3] == 3 && target[4] == 9
                && !copied,
            "整数数组"
        );
        env->GetIntArrayRegion(numbers, 3, 3, target);
        check(env->ExceptionCheck() == JNI_TRUE, "下标越界抛异常");
        env->ExceptionClear();
        check(env->NewIntArray(-1) == nullptr && env->ExceptionCheck(), "长度是负数抛异常");
        env->ExceptionClear();

        const auto doubles = env->NewDoubleArray(2);
        auto*      raw     = static_cast<jdouble*>(env->GetPrimitiveArrayCritical(doubles, nullptr));
        raw[1]             = 2.5;
        env->ReleasePrimitiveArrayCritical(doubles, raw, 0);
        jdouble number = 0;
        env->GetDoubleArrayRegion(doubles, 1, 1, &number);
        const auto flags = env->NewBooleanArray(3);
        const auto set   = static_cast<jboolean>(JNI_TRUE);
        env->SetBooleanArrayRegion(flags, 2, 1, &set);
        check(number == 2.5 && env->GetBooleanArrayElements(flags, nullptr)[2] == JNI_TRUE, "其余类型的数组");

        const auto strings = env->NewObjectArray(2, env->FindClass("java/lang/String"), env->NewStringUTF("空"));
        env->SetObjectArrayElement(strings, 1, env->NewStringUTF("二"));
        const auto base   = env->FindClass("test/Base");
        const auto object = env->AllocObject(base);
        const auto names  = env->GetMethodID(base, "names", "([Ljava/lang/String;)[Ljava/lang/String;");
        jvalue     argument{};
        argument.l        = strings;
        const auto result = static_cast<jobjectArray>(env->functions->CallObjectMethodA(env, object, names, &argument));
        check(
            env->GetArrayLength(result) == 3 && read(env, env->GetObjectArrayElement(result, 0)) == "空"
                && read(env, env->GetObjectArrayElement(result, 1)) == "二"
                && read(env, env->GetObjectArrayElement(result, 2)) == "末尾",
            "字符串数组传进传出"
        );
        const auto data = env->NewByteArray(7);
        argument.l      = data;
        check(
            env->functions->CallIntMethodA(env, object, env->GetMethodID(base, "bytes", "([B)I"), &argument) == 7,
            "字节数组作参数"
        );
        check(env->IsInstanceOf(data, env->FindClass("[B")) && env->GetArrayLength(nullptr) == 0, "数组的类");

        int        memory = 5;
        const auto buffer = env->NewDirectByteBuffer(&memory, sizeof(memory));
        check(
            env->GetDirectBufferAddress(buffer) == &memory && env->GetDirectBufferCapacity(buffer) == sizeof(memory)
                && env->GetDirectBufferCapacity(object) == -1,
            "直接缓冲区"
        );
    }

    void testCalls(JNIEnv* env) {
        const auto& table  = *env->functions;
        const auto  base   = env->FindClass("test/Base");
        const auto  object = env->AllocObject(base);
        const auto  text   = env->NewStringUTF("你好😀");
        const auto  mixed  = env->GetMethodID(base, "mixed", Signature);
        const auto  id     = [&](const char* name, const char* signature) {
            return env->GetMethodID(base, name, signature);
        };

        std::array<jvalue, 11> values{};
        values[0].i  = -7;
        values[1].j  = Large;
        values[2].f  = 1.5F;
        values[3].d  = -2.25;
        values[4].z  = JNI_TRUE;
        values[5].b  = -8;
        values[6].c  = 65535;
        values[7].s  = -300;
        values[8].l  = text;
        values[9].i  = 99;
        values[10].d = 0.125;
        check(read(env, table.CallObjectMethodA(env, object, mixed, values.data())) == Mixed, "jvalue 数组：各种类型");

        const HandMadeList list(3, -7, Large, 1.5F, -2.25, 1, -8, 65535, -300, text, 99, 0.125);
        check(read(env, callList(table.CallObjectMethodV, list, env, object, mixed)) == Mixed, "va_list：各种类型");
        const auto         sum = id("sum", "(DDDDDDDDDFI)D");
        const HandMadeList numbers(3, 1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 0.5F, 10);
        check(
            callList(table.CallDoubleMethodV, numbers, env, object, sum) == 55.5,
            "va_list：浮点寄存器用完之后取自栈"
        );
        const HandMadeList six(3, 6);
        check(callList(table.CallIntMethodV, six, env, object, id("number", "(I)I")) == 7, "va_list：int 不受高位影响");
        check(callList(table.CallBooleanMethodV, six, env, object, id("flag", "(I)Z")) == JNI_TRUE, "返回 boolean");
        check(
            callList(table.CallCharMethodV, HandMadeList(3, 0x4F60), env, object, id("letter", "(I)C")) == 0x4F60,
            "返回 char"
        );
        check(callList(table.CallByteMethodV, HandMadeList(3, -5), env, object, id("tiny", "(I)B")) == -5, "返回 byte");
        check(
            callList(table.CallShortMethodV, HandMadeList(3, -500), env, object, id("small", "(I)S")) == -500,
            "返回 short"
        );
        check(
            callList(table.CallLongMethodV, HandMadeList(3, Large), env, object, id("large", "(J)J")) == Large - 1,
            "返回 long"
        );
        check(
            callList(table.CallFloatMethodV, HandMadeList(3, 3.0F), env, object, id("half", "(F)F")) == 1.5F,
            "返回 float"
        );
        const auto echo = id("echo", "(Ljava/lang/Object;)Ljava/lang/Object;");
        check(
            env->IsSameObject(callList(table.CallObjectMethodV, HandMadeList(3, text), env, object, echo), text),
            "返回对象"
        );

        // 子类的对象、父类的方法编号：普通调用用子类的，Nonvirtual 用父类的。
        const auto child = env->AllocObject(env->FindClass("test/Derived"));
        const auto who   = id("who", "()Ljava/lang/String;");
        check(read(env, table.CallObjectMethodA(env, child, who, nullptr)) == "derived", "普通调用用子类的方法");
        check(
            read(env, table.CallNonvirtualObjectMethodA(env, child, base, who, nullptr)) == "base",
            "Nonvirtual 用父类的"
        );
        check(
            read(env, callList(table.CallNonvirtualObjectMethodV, HandMadeList(4), env, child, base, who)) == "base",
            "Nonvirtual V"
        );
        check(read(env, table.CallStaticObjectMethodA(env, base, who, nullptr)) == "base", "静态调用");
        check(read(env, callList(table.CallStaticObjectMethodV, list, env, base, mixed)) == Mixed, "静态调用 V");
        const auto self = env->GetMethodID(env->FindClass("test/Derived"), "self", "()Ljava/lang/String;");
        check(read(env, table.CallObjectMethodA(env, child, self, nullptr)) == "test/Derived", "方法拿得到 this");
        const auto constructor = id("<init>", "(I)V");
        jvalue     argument{};
        check(env->IsInstanceOf(table.NewObjectA(env, base, constructor, &argument), base), "NewObjectA");
        check(env->IsInstanceOf(callList(table.NewObjectV, six, env, base, constructor), base), "NewObjectV");

#ifdef __aarch64__
        const auto variadic = [&](auto function, jobject target, jmethodID method, auto... arguments) {
            return callAsAndroid(function, env, target, method, arguments...);
        };
        check(
            read(
                env,
                variadic(
                    table.CallObjectMethod,
                    object,
                    mixed,
                    -7,
                    Large,
                    1.5F,
                    -2.25,
                    1,
                    -8,
                    65535,
                    -300,
                    text,
                    99,
                    0.125
                )
            ) == Mixed,
            "变参：各种类型"
        );
        check(
            variadic(table.CallDoubleMethod, object, sum, 1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 0.5F, 10)
                == 55.5,
            "变参：浮点寄存器用完之后取自栈，返回 double"
        );
        check(variadic(table.CallFloatMethod, object, id("half", "(F)F"), 3.0F) == 1.5F, "变参：返回 float");
        check(variadic(table.CallBooleanMethod, object, id("flag", "(I)Z"), -1) == JNI_FALSE, "变参：返回 boolean");
        check(variadic(table.CallByteMethod, object, id("tiny", "(I)B"), -5) == -5, "变参：返回 byte");
        check(variadic(table.CallCharMethod, object, id("letter", "(I)C"), 0x4F60) == 0x4F60, "变参：返回 char");
        check(variadic(table.CallShortMethod, object, id("small", "(I)S"), -500) == -500, "变参：返回 short");
        check(variadic(table.CallIntMethod, object, id("number", "(I)I"), 6) == 7, "变参：返回 int");
        check(variadic(table.CallLongMethod, object, id("large", "(J)J"), Large) == Large - 1, "变参：返回 long");
        variadic(table.CallVoidMethod, object, constructor, 1);
        check(
            read(
                env,
                callAsAndroid(
                    table.CallNonvirtualObjectMethod,
                    env,
                    child,
                    base,
                    mixed,
                    -7,
                    Large,
                    1.5F,
                    -2.25,
                    1,
                    -8,
                    65535,
                    -300,
                    text,
                    99,
                    0.125
                )
            ) == Mixed,
            "变参：Nonvirtual 多一个固定参数"
        );
        check(
            read(
                env,
                callAsAndroid(
                    table.CallStaticObjectMethod,
                    env,
                    base,
                    mixed,
                    -7,
                    Large,
                    1.5F,
                    -2.25,
                    1,
                    -8,
                    65535,
                    -300,
                    text,
                    99,
                    0.125
                )
            ) == Mixed,
            "变参：静态调用"
        );
        check(env->IsInstanceOf(callAsAndroid(table.NewObject, env, base, constructor, 5), base), "变参：NewObject");
#else
        std::cout << "不是 arm64，没有检查变参的入口\n";
#endif

        const auto limit = env->GetStaticFieldID(base, "LIMIT", "I");
        check(env->GetStaticIntField(base, limit) == 42, "静态字段");
        const auto name = env->GetFieldID(base, "name", "Ljava/lang/String;");
        const auto size = env->GetFieldID(base, "size", "D");
        env->SetObjectField(object, name, text);
        env->SetDoubleField(object, size, 1.25);
        check(
            read(env, env->GetObjectField(object, name)) == "你好😀" && env->GetDoubleField(object, size) == 1.25
                && read(env, env->GetObjectField(child, name)).empty(),
            "字段各归各的对象，没有写过的是零值"
        );
        const auto reflected = env->ToReflectedMethod(base, mixed, JNI_FALSE);
        check(env->FromReflectedMethod(reflected) == mixed, "反射对象换回方法编号");
    }

    void testExceptions(JNIEnv* env) {
        const auto type = env->FindClass("java/io/IOException");
        env->ThrowNew(type, "没有网络");
        const auto exception = env->ExceptionOccurred();
        check(env->ExceptionCheck() == JNI_TRUE && env->IsInstanceOf(exception, type), "ThrowNew 之后有异常");
        env->ExceptionClear();
        check(env->ExceptionCheck() == JNI_FALSE && env->ExceptionOccurred() == nullptr, "ExceptionClear");
        env->Throw(exception);
        env->ExceptionDescribe();
        check(
            countLogged("java/io/IOException: 没有网络") == 1 && !env->ExceptionCheck(),
            "ExceptionDescribe 写日志并清掉"
        );

        const auto base = env->FindClass("test/Base");
        env->functions->CallVoidMethodA(env, env->AllocObject(base), env->GetMethodID(base, "fail", "()V"), nullptr);
        check(env->ExceptionCheck() == JNI_TRUE && countLogged("坏了") == 1, "C++ 的异常变成 Java 的，不会传到引擎里");
        env->ExceptionClear();
    }

    // 引擎从栈上取的参数各占 8 字节。苹果的编译器把 int 紧挨着放，所以放不进寄存器的 i 和 j 在这里写成 jlong。
    jstring JNICALL nativeText(
        JNIEnv* env,
        jobject self,
        jint    a,
        jlong   b,
        jobject c,
        jfloat  d,
        jdouble e,
        jint    f,
        jint    g,
        jint    h,
        jlong   i,
        jlong   j
    ) {
        const auto same = env->IsInstanceOf(self, env->FindClass("test/Base"));
        return env->NewStringUTF(
            std::format(
                "{} {} {} {} {} {} {} {} {} {} {}",
                static_cast<bool>(same),
                a,
                b,
                read(env, c),
                d,
                e,
                f,
                g,
                h,
                static_cast<jint>(i),
                static_cast<jint>(j)
            )
                .c_str()
        );
    }
    jfloat JNICALL nativeFloat(JNIEnv*, jobject, jfloat value) { return value * 2; }
    jint JNICALL   nativeInt(JNIEnv*, jobject, jint a, jint b) { return a - b; }

    void testNatives(JNIEnv* env) {
        const auto            base = env->FindClass("test/Base");
        const JNINativeMethod methods[]{
            {"nativeText", "(IJLjava/lang/String;FDIIIII)Ljava/lang/String;", reinterpret_cast<void*>(nativeText)},
            {"nativeFloat", "(F)F", reinterpret_cast<void*>(nativeFloat)},
            {"nativeInt", "(II)I", reinterpret_cast<void*>(nativeInt)},
        };
        check(env->RegisterNatives(base, methods, 3) == JNI_OK, "RegisterNatives");
        const auto object = env->AllocObject(env->FindClass("test/Derived"));
        jvalue     pair[2]{};
        pair[0].i          = 5;
        pair[1].i          = 7;
        const auto integer = env->GetMethodID(base, "nativeInt", "(II)I");
        check(env->functions->CallIntMethodA(env, object, integer, pair) == -2, "登记的本地方法可以从 Java 一侧调用");
#ifdef __aarch64__
        std::array<jvalue, 10> values{};
        values[0].i = 1;
        values[1].j = Large;
        values[2].l = env->NewStringUTF("串");
        values[3].f = 0.5F;
        values[4].d = -1.5;
        for (int index = 5; index < 10; ++index) values[index].i = -index;
        const auto mixed = env->GetMethodID(base, methods[0].name, methods[0].signature);
        check(
            read(env, env->functions->CallObjectMethodA(env, object, mixed, values.data()))
                == "true 1 81985529216486895 串 0.5 -1.5 -5 -6 -7 -8 -9",
            "本地方法的参数在寄存器和栈里都对"
        );
        jvalue value{};
        value.f = 1.25F;
        check(
            env->functions->CallFloatMethodA(env, object, env->GetMethodID(base, "nativeFloat", "(F)F"), &value)
                == 2.5F,
            "本地方法返回 float"
        );
#endif
    }

    // 在栈上留下别的数。这样得到的零值才不是碰巧。
    [[gnu::noinline]] void litterStack() {
        volatile jfloat numbers[1024];
        for (auto& number : numbers) number = 999;
    }

    void testPlaceholders(JNIEnv* env) {
        const auto type    = env->FindClass("test/Unknown");
        const auto object  = env->AllocObject(type);
        const auto number  = env->GetMethodID(type, "number", "(ILjava/lang/String;)J");
        const auto text    = env->GetMethodID(type, "text", "()Ljava/lang/String;");
        const auto other   = env->GetMethodID(type, "other", "()Landroid/view/View;");
        const auto height  = env->GetMethodID(type, "height", "()F");
        const auto ratio   = env->GetMethodID(type, "ratio", "()D");
        const auto count   = env->GetMethodID(type, "count", "()I");
        const auto missing = env->GetFieldID(type, "missing", "I");
        check(type != nullptr && number != nullptr && missing != nullptr, "没有见过的类、方法、字段都有结果");
        jvalue values[2]{};
        for (int round = 0; round < 3; ++round) {
            litterStack();
            check(env->functions->CallLongMethodA(env, object, number, values) == 0, "占位的方法返回 0");
            litterStack();
            check(env->functions->CallIntMethodA(env, object, count, nullptr) == 0, "占位的方法返回 0：int");
            litterStack();
            check(env->functions->CallFloatMethodA(env, object, height, nullptr) == 0, "占位的方法返回 0：float");
            litterStack();
            check(env->functions->CallDoubleMethodA(env, object, ratio, nullptr) == 0, "占位的方法返回 0：double");
            check(
                read(env, env->functions->CallObjectMethodA(env, object, text, nullptr)).empty(),
                "返回类型是 String 时给空字符串"
            );
            check(env->functions->CallObjectMethodA(env, object, other, nullptr) == nullptr, "其他对象给 null");
            check(env->GetIntField(object, missing) == 0, "占位的字段是 0");
        }
        check(countLogged("test/Unknown.number(ILjava/lang/String;)J") == 1, "占位的方法只记一次日志");
        check(countLogged("test/Unknown.missing I") == 1, "占位的字段只记一次日志");
        check(env->GetMethodID(type, "number", "(ILjava/lang/String;)J") == number, "再问还是同一个编号");

        const auto derived = env->FindClass("test/Derived");
        jvalue     one{};
        env->functions
            ->CallBooleanMethodA(env, env->AllocObject(derived), env->GetMethodID(derived, "nothing", "(I)Z"), &one);
        check(countLogged("nothing") == 0, "明确写了没事可做的方法不记日志");

        const auto lost = env->GetStaticMethodID(nullptr, "getInstance", "()Ltest/Unknown;");
        check(
            env->functions->CallStaticObjectMethodA(env, nullptr, lost, nullptr) == nullptr,
            "类和对象是 null 时也不崩溃"
        );
        const auto who = env->GetMethodID(env->FindClass("test/Base"), "self", "()Ljava/lang/String;");
        check(
            read(env, env->functions->CallObjectMethodA(env, nullptr, who, nullptr)).empty(),
            "在 null 上调用写好的方法"
        );
    }

    // 引擎这样离开虚拟机。它比我们的析构函数先登记，所以在我们的之后运行。
    struct Leaver {
        ~Leaver() { virtualMachine()->DetachCurrentThread(); }
    };

    void testThreads() {
        JNIEnv*    env    = attach();
        const auto base   = static_cast<jclass>(env->NewGlobalRef(env->FindClass("test/Base")));
        const auto shared = env->NewGlobalRef(env->AllocObject(base));

        std::atomic<int>         wrong{0};
        std::atomic<jmethodID>   agreed{nullptr};
        std::vector<std::thread> threads;
        for (int thread = 0; thread < 16; ++thread) {
            threads.emplace_back([&, thread] {
                if (thread % 3 == 0) {
                    thread_local Leaver leaver;
                }
                void* before = nullptr;
                wrong       += virtualMachine()->GetEnv(&before, JNI_VERSION_1_6) != JNI_EDETACHED || before != nullptr;
                JNIEnv* own  = attach();
                wrong       += virtualMachine()->GetEnv(&before, JNI_VERSION_1_6) != JNI_OK || before != own;
                for (int round = 0; round < 2000; ++round) {
                    own->PushLocalFrame(16);
                    const auto name = "method" + std::to_string(round % 50);
                    const auto id   = own->GetMethodID(own->FindClass("test/Racing"), name.c_str(), "()V");
                    if (round == 0) {
                        jmethodID expected = nullptr;
                        if (!agreed.compare_exchange_strong(expected, id)) wrong += expected != id;
                    }
                    const auto text = own->NewStringUTF(std::to_string(thread * 10000 + round).c_str());
                    jvalue     value{};
                    value.l           = text;
                    const auto echo   = own->GetMethodID(base, "echo", "(Ljava/lang/Object;)Ljava/lang/Object;");
                    const auto again  = own->NewGlobalRef(own->functions->CallObjectMethodA(own, shared, echo, &value));
                    wrong            += read(own, again) != std::to_string(thread * 10000 + round);
                    const auto field  = own->GetFieldID(base, "busy", "I");
                    own->SetIntField(shared, field, round);
                    wrong += own->GetIntField(shared, field) < 0;
                    if (round % 100 == thread) own->ThrowNew(base, "");
                    wrong += (own->ExceptionCheck() == JNI_TRUE) != (round % 100 == thread);
                    own->ExceptionClear();
                    own->DeleteGlobalRef(again);
                    own->PopLocalFrame(nullptr);
                }
                if (thread % 2 == 0) virtualMachine()->DetachCurrentThread();
            });
        }
        for (auto& thread : threads) thread.join();
        check(wrong == 0, "16 个线程同时使用：" + std::to_string(wrong) + " 处不对");
        std::weak_ptr<Object> alive = Environment::resolve(shared);
        env->DeleteGlobalRef(shared);
        env->DeleteGlobalRef(base);
        check(alive.use_count() <= 1, "线程结束后没有留下引用");
    }
} // namespace

namespace runtime {
    void log(LogLevel, std::string_view tag, std::string_view text) {
        const std::lock_guard lock(logMutex);
        logged.push_back(std::string(tag) + " " + std::string(text));
    }
    void fatal(std::string_view tag, std::string_view text) {
        std::cerr << tag << ' ' << text << '\n';
        std::exit(1);
    }
} // namespace runtime

int main() {
    defineTestClasses();
    JNIEnv* env = attach();
    testReferences(env);
    testStrings(env);
    testArrays(env);
    testCalls(env);
    testExceptions(env);
    testNatives(env);
    testPlaceholders(env);
    testThreads();
    std::cout << checks - failures << " / " << checks << " 项通过\n";
    return failures == 0 ? 0 : 1;
}
