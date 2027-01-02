#include "environment.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <type_traits>
#include <utility>

#include "../bionic/varargs.hpp"
#include "../log.hpp"
#include "../symbols.hpp"

namespace runtime::java {
    namespace {
        // 引擎把 DetachCurrentThread 登记成线程结束时运行的函数，它可能排在我们的析构函数之后，
        // 所以这个指针自己没有析构函数。
        thread_local Environment* tEnvironment = nullptr;

        void detach() { delete std::exchange(tEnvironment, nullptr); }

        Environment& self(JNIEnv* env) { return *static_cast<Environment*>(env); }

        template <class T = Object>
        std::shared_ptr<T> get(jobject reference) {
            return std::dynamic_pointer_cast<T>(Environment::resolve(reference));
        }

        // 引擎有几个类由它的 Java 代码登记，没有登记时它拿着空指针来问方法。
        Class& classOf(jclass reference) {
            const auto type = get<Class>(reference);
            return type ? *type : findClass("null");
        }

        // java.lang.reflect.Method 和 Field。
        struct Reflection : Object {
            Reflection(std::string_view type, void* id) : Object(findClass(type)), id(id) {}
            void* const id;
        };

        template <class T>
        T local(JNIEnv* env, Ref object) {
            return static_cast<T>(self(env).local(std::move(object)));
        }

        jobject global(const Ref& object, jobjectRefType kind) {
            if (!object) {
                return nullptr;
            }
            const bool weak = kind == JNIWeakGlobalRefType;
            return reinterpret_cast<jobject>(new Reference{weak ? nullptr : object, object, kind});
        }

        void drop(jobject reference, jobjectRefType kind) {
            const auto* found = reinterpret_cast<Reference*>(reference);
            if (found != nullptr && found->kind == kind) delete found;
        }

        // jvalue 的成员都从头开始放，所以按 C++ 的类型直接搬。
        template <class T>
        T unpack(JNIEnv* env, Value value) {
            if constexpr (std::is_same_v<T, jobject>) {
                return self(env).local(std::move(value.object));
            } else if constexpr (!std::is_void_v<T>) {
                T result;
                std::memcpy(&result, &value.raw, sizeof(T));
                return result;
            }
        }
        template <class T>
        Value pack(T content) {
            Value value;
            std::memcpy(&value.raw, &content, sizeof(T));
            if constexpr (std::is_same_v<T, jobject>) value.object = Environment::resolve(content);
            return value;
        }

        // 引擎经过 JNI 调用自己登记的本地方法。整数和指针从 x2 起放进寄存器，浮点数从 d0 起，放不下的整数各占
        // 栈上一格。按最多的情况全部传过去，被调用的函数只取它要的。
        template <class T, std::size_t>
        using Repeat = T;
        template <class R, std::size_t... G, std::size_t... V, std::size_t... S>
        R spread(
            void*               function,
            JNIEnv*             env,
            jobject             object,
            const std::int64_t* general,
            const jdouble*      vector,
            std::index_sequence<G...>,
            std::index_sequence<V...>,
            std::index_sequence<S...>
        ) {
            using Call =
                R (*)(JNIEnv*, jobject, Repeat<std::int64_t, G>..., Repeat<jdouble, V>..., Repeat<std::int64_t, S>...);
            const auto* stack = general + sizeof...(G);
            return reinterpret_cast<Call>(function)(env, object, general[G]..., vector[V]..., stack[S]...);
        }
        template <class R>
        Value callRegistered(const Method& method, const Ref& object, std::span<const Value> arguments) {
            std::array<std::int64_t, 16> general{}; // 前 6 个进寄存器
            std::array<jdouble, 8>       vector{};
            std::size_t                  generals = 0;
            std::size_t                  vectors  = 0;
            const LocalFrame             frame;
            auto&                        env = frame.environment;
            for (std::size_t index = 0; index < arguments.size(); ++index) {
                auto       raw    = arguments[index].raw;
                const char letter = method.parameters[index];
                if (letter == 'L') raw.l = env.local(arguments[index].object);
                if (letter == 'F' || letter == 'D') {
                    vector.at(vectors++) = raw.d;
                } else {
                    general.at(generals++) = raw.j;
                }
            }
            return pack(
                spread<R>(
                    method.native,
                    &env,
                    env.local(object),
                    general.data(),
                    vector.data(),
                    std::make_index_sequence<6>{},
                    std::make_index_sequence<8>{},
                    std::make_index_sequence<10>{}
                )
            );
        }

        Value invoke(Method& method, const Ref& object, std::span<const Value> arguments) {
            if (method.native != nullptr) {
                switch (method.result) {
                case 'F':
                    return callRegistered<jfloat>(method, object, arguments);
                case 'D':
                    return callRegistered<jdouble>(method, object, arguments);
                case 'L':
                    return callRegistered<jobject>(method, object, arguments);
                default:
                    return callRegistered<jlong>(method, object, arguments);
                }
            }
            if (method.function && object) {
                try {
                    return method.function(object.get(), arguments);
                } catch (const std::exception& error) {
                    logError("JNI", "{}.{}：{}", method.owner.name, method.name, error.what());
                    Environment::current().raise("java/lang/RuntimeException", error.what());
                    return {};
                }
            }
            if (!method.reported.exchange(true)) {
                const auto target = object ? "" : "（对象是 null）";
                logWarn("JNI", "没有这个方法：{}.{}{}{}", method.owner.name, method.name, method.signature, target);
            }
            return {.object = method.signature.ends_with(")Ljava/lang/String;") ? string("") : nullptr};
        }

        // 变参里的 float 提升成了 double；其余每个参数占一个通用寄存器或者栈上一格，小的在低位。
        jvalue next(AndroidVaList& list, char letter) {
            jvalue value{};
            switch (letter) {
            case 'F':
                value.f = list.next<jfloat>();
                break;
            case 'D':
                value.d = list.next<jdouble>();
                break;
            default:
                value.j = list.next<jlong>();
                break;
            }
            return value;
        }

        template <class T, class Next>
        T call(JNIEnv* env, jobject target, jmethodID id, bool isVirtual, Next next) {
            auto*              method = reinterpret_cast<Method*>(id);
            const auto         object = Environment::resolve(target);
            std::vector<Value> arguments;
            for (const char letter : method->parameters) {
                const auto raw = next(letter);
                arguments.push_back({raw, letter == 'L' ? Environment::resolve(raw.l) : nullptr});
            }
            if (isVirtual && object) method = &object->type().overriding(*method);
            return unpack<T>(env, invoke(*method, object, arguments));
        }

        // 静态方法和 CallNonvirtual* 不看对象的类，静态方法的对象就是类本身。
        template <class T, bool Virtual>
        T callV(JNIEnv* env, jobject target, jmethodID method, AndroidVaList list) {
            return call<T>(env, target, method, Virtual, [&](char letter) { return next(list, letter); });
        }
        template <class T, bool Virtual>
        T callA(JNIEnv* env, jobject target, jmethodID method, const jvalue* arguments) {
            return call<T>(env, target, method, Virtual, [&](char) { return *arguments++; });
        }
        template <class T>
        T callNonvirtualV(JNIEnv* env, jobject target, jclass, jmethodID method, AndroidVaList list) {
            return callV<T, false>(env, target, method, list);
        }
        template <class T>
        T callNonvirtualA(JNIEnv* env, jobject target, jclass, jmethodID method, const jvalue* arguments) {
            return callA<T, false>(env, target, method, arguments);
        }

        jobject newObjectV(JNIEnv* env, jclass type, jmethodID constructor, AndroidVaList list) {
            const auto object = self(env).local(classOf(type).create());
            callV<void, false>(env, object, constructor, list);
            return self(env).exception ? nullptr : object;
        }
        jobject newObjectA(JNIEnv* env, jclass type, jmethodID constructor, const jvalue* arguments) {
            const auto object = self(env).local(classOf(type).create());
            callA<void, false>(env, object, constructor, arguments);
            return self(env).exception ? nullptr : object;
        }

        // 变参的入口用汇编按安卓的约定取参数，只在 arm64 上有。别的机器只用来运行测试。
        template <auto Function, int Fixed>
        void* variadic() {
#ifdef __aarch64__
            return address(&variadicEntry<Function, Fixed>);
#else
            return nullptr;
#endif
        }

        template <class T>
        T getField(JNIEnv* env, jobject target, jfieldID field) {
            const auto object = Environment::resolve(target);
            return unpack<T>(env, object ? reinterpret_cast<Field*>(field)->read(*object) : Value{});
        }
        template <class T>
        void setField(JNIEnv*, jobject target, jfieldID field, T content) {
            const auto object = Environment::resolve(target);
            if (object) reinterpret_cast<Field*>(field)->write(*object, pack(content));
        }

        bool inside(JNIEnv* env, std::size_t size, jsize start, jsize length) {
            const bool good = start >= 0 && length >= 0 && static_cast<std::size_t>(start) + length <= size;
            if (!good) self(env).raise("java/lang/ArrayIndexOutOfBoundsException", std::to_string(start));
            return good;
        }

        template <class T>
        jobject newArray(JNIEnv* env, jsize length) {
            if (length < 0) {
                self(env).raise("java/lang/NegativeArraySizeException", std::to_string(length));
                return nullptr;
            }
            return self(env).local(Type<std::vector<T>>::to(std::vector<T>(length)).object);
        }
        void* arrayElements(JNIEnv*, jobject reference, jboolean* copied) {
            const auto array = get<Array>(reference);
            if (copied != nullptr) *copied = JNI_FALSE;
            return array ? array->data() : nullptr;
        }
        void releaseElements(JNIEnv*, jobject, void*, jint) {} // 给出去的就是数组本身
        template <class T>
        void getRegion(JNIEnv* env, jobject reference, jsize start, jsize length, T* target) {
            const auto array = get<Array>(reference);
            if (array && inside(env, array->size(), start, length)) {
                std::copy_n(static_cast<const T*>(array->data()) + start, length, target);
            }
        }
        template <class T>
        void setRegion(JNIEnv* env, jobject reference, jsize start, jsize length, const T* source) {
            const auto array = get<Array>(reference);
            if (array && inside(env, array->size(), start, length)) {
                std::copy_n(source, length, static_cast<T*>(array->data()) + start);
            }
        }

        // 表里同一族的函数按类型挨着排：先对象，再各个基本类型，最后（只有调用）void。
        template <class... T>
        void fillCalls(JNINativeInterface& table) {
            auto**     slot = reinterpret_cast<void**>(&table.CallObjectMethod);
            const auto fill = [&slot](auto... entries) { ((*slot++ = entries), ...); };
            (fill(variadic<callV<T, true>, 3>(), address(callV<T, true>), address(callA<T, true>)), ...);
            slot = reinterpret_cast<void**>(&table.CallNonvirtualObjectMethod);
            (fill(variadic<callNonvirtualV<T>, 4>(), address(callNonvirtualV<T>), address(callNonvirtualA<T>)), ...);
            slot = reinterpret_cast<void**>(&table.CallStaticObjectMethod);
            (fill(variadic<callV<T, false>, 3>(), address(callV<T, false>), address(callA<T, false>)), ...);
        }
        template <class... T>
        void fillFields(void** slot) {
            ((*slot++ = address(getField<T>)), ...);
            ((*slot++ = address(setField<T>)), ...);
        }
        template <class... T>
        void fillArrays(void** slot) {
            ((*slot++ = address(newArray<T>)), ...);
            slot = std::fill_n(slot, sizeof...(T), address(arrayElements));
            slot = std::fill_n(slot, sizeof...(T), address(releaseElements));
            ((*slot++ = address(getRegion<T>)), ...);
            ((*slot++ = address(setRegion<T>)), ...);
        }

        JNINativeInterface makeTable() {
            JNINativeInterface table{};
            fillCalls<jobject, jboolean, jbyte, jchar, jshort, jint, jlong, jfloat, jdouble, void>(table);
            for (auto* first : {address(&table.GetObjectField), address(&table.GetStaticObjectField)}) {
                fillFields<jobject, jboolean, jbyte, jchar, jshort, jint, jlong, jfloat, jdouble>(
                    static_cast<void**>(first)
                );
            }
            fillArrays<jboolean, jbyte, jchar, jshort, jint, jlong, jfloat, jdouble>(
                reinterpret_cast<void**>(&table.NewBooleanArray)
            );

            table.GetVersion = [](JNIEnv*) -> jint { return JNI_VERSION_1_6; };
            table.GetJavaVM  = [](JNIEnv*, JavaVM** vm) -> jint {
                *vm = virtualMachine();
                return JNI_OK;
            };
            table.FatalError = [](JNIEnv*, const char* message) { fatal("JNI", message); };

            // 类和反射
            table.DefineClass = [](JNIEnv*, const char*, jobject, const jbyte*, jsize) -> jclass { return nullptr; };
            table.FindClass   = [](JNIEnv* env, const char* name) {
                return local<jclass>(env, findClass(name).shared_from_this());
            };
            table.GetObjectClass = [](JNIEnv* env, jobject reference) -> jclass {
                const auto object = Environment::resolve(reference);
                return object ? local<jclass>(env, object->type().shared_from_this()) : nullptr;
            };
            table.GetSuperclass = [](JNIEnv* env, jclass type) -> jclass {
                auto* super = classOf(type).super;
                return super != nullptr ? local<jclass>(env, super->shared_from_this()) : nullptr;
            };
            table.IsAssignableFrom = [](JNIEnv*, jclass type, jclass super) -> jboolean {
                return classOf(type).extends(classOf(super));
            };
            table.IsInstanceOf = [](JNIEnv*, jobject reference, jclass type) -> jboolean {
                const auto object = Environment::resolve(reference);
                return !object || object->type().extends(classOf(type)); // null 可以是任何类
            };
            table.GetMethodID = [](JNIEnv*, jclass type, const char* name, const char* signature) {
                return reinterpret_cast<jmethodID>(&classOf(type).method(name, signature));
            };
            table.GetStaticMethodID = table.GetMethodID;
            table.GetFieldID        = [](JNIEnv*, jclass type, const char* name, const char* signature) {
                return reinterpret_cast<jfieldID>(&classOf(type).field(name, signature));
            };
            table.GetStaticFieldID  = table.GetFieldID;
            table.ToReflectedMethod = [](JNIEnv* env, jclass, jmethodID id, jboolean) {
                return self(env).local(std::make_shared<Reflection>("java/lang/reflect/Method", id));
            };
            table.ToReflectedField = [](JNIEnv* env, jclass, jfieldID id, jboolean) {
                return self(env).local(std::make_shared<Reflection>("java/lang/reflect/Field", id));
            };
            table.FromReflectedMethod = [](JNIEnv*, jobject reference) -> jmethodID {
                const auto method = get<Reflection>(reference);
                return method ? static_cast<jmethodID>(method->id) : nullptr;
            };
            table.FromReflectedField = [](JNIEnv*, jobject reference) -> jfieldID {
                const auto field = get<Reflection>(reference);
                return field ? static_cast<jfieldID>(field->id) : nullptr;
            };
            table.RegisterNatives = [](JNIEnv*, jclass type, const JNINativeMethod* methods, jint count) -> jint {
                for (const auto& [name, signature, function] : std::span(methods, count)) {
                    classOf(type).method(name, signature).native = function;
                }
                return JNI_OK;
            };
            table.UnregisterNatives = [](JNIEnv*, jclass) -> jint { return JNI_OK; };

            // 引用
            table.NewLocalRef = [](JNIEnv* env, jobject reference) {
                return self(env).local(Environment::resolve(reference));
            };
            table.NewGlobalRef = [](JNIEnv*, jobject reference) {
                return global(Environment::resolve(reference), JNIGlobalRefType);
            };
            table.NewWeakGlobalRef = [](JNIEnv*, jobject reference) {
                return global(Environment::resolve(reference), JNIWeakGlobalRefType);
            };
            table.DeleteLocalRef      = [](JNIEnv* env, jobject reference) { self(env).release(reference); };
            table.DeleteGlobalRef     = [](JNIEnv*, jobject reference) { drop(reference, JNIGlobalRefType); };
            table.DeleteWeakGlobalRef = [](JNIEnv*, jweak reference) { drop(reference, JNIWeakGlobalRefType); };
            table.GetObjectRefType    = [](JNIEnv*, jobject reference) {
                return reference != nullptr ? reinterpret_cast<Reference*>(reference)->kind : JNIInvalidRefType;
            };
            table.IsSameObject = [](JNIEnv*, jobject first, jobject second) -> jboolean {
                return Environment::resolve(first) == Environment::resolve(second);
            };
            table.EnsureLocalCapacity = [](JNIEnv*, jint) -> jint { return JNI_OK; };
            table.PushLocalFrame      = [](JNIEnv* env, jint) -> jint {
                self(env).pushFrame();
                return JNI_OK;
            };
            table.PopLocalFrame = [](JNIEnv* env, jobject result) {
                auto kept = Environment::resolve(result);
                self(env).popFrame();
                return self(env).local(std::move(kept));
            };

            // 对象
            table.AllocObject  = [](JNIEnv* env, jclass type) { return self(env).local(classOf(type).create()); };
            table.NewObject    = reinterpret_cast<decltype(table.NewObject)>(variadic<newObjectV, 3>());
            table.NewObjectV   = reinterpret_cast<decltype(table.NewObjectV)>(address(newObjectV));
            table.NewObjectA   = reinterpret_cast<decltype(table.NewObjectA)>(address(newObjectA));
            table.MonitorEnter = [](JNIEnv*, jobject reference) -> jint {
                const auto object = Environment::resolve(reference);
                if (object) object->monitor.lock();
                return object ? JNI_OK : JNI_ERR;
            };
            table.MonitorExit = [](JNIEnv*, jobject reference) -> jint {
                const auto object = Environment::resolve(reference);
                if (object) object->monitor.unlock();
                return object ? JNI_OK : JNI_ERR;
            };

            // 异常
            table.Throw = [](JNIEnv* env, jthrowable exception) -> jint {
                self(env).exception = Environment::resolve(exception);
                return JNI_OK;
            };
            table.ThrowNew = [](JNIEnv* env, jclass type, const char* message) -> jint {
                self(env).raise(classOf(type).name, message != nullptr ? message : "");
                return JNI_OK;
            };
            table.ExceptionOccurred = [](JNIEnv* env) { return local<jthrowable>(env, self(env).exception); };
            table.ExceptionCheck    = [](JNIEnv* env) -> jboolean { return self(env).exception != nullptr; };
            table.ExceptionClear    = [](JNIEnv* env) { self(env).exception = nullptr; };
            table.ExceptionDescribe = [](JNIEnv* env) {
                const auto exception = std::exchange(self(env).exception, nullptr);
                if (const auto* error = dynamic_cast<const Throwable*>(exception.get())) {
                    logError("JNI", "{}: {}", error->type().name, error->message);
                }
            };

            // 字符串
            table.NewString = [](JNIEnv* env, const jchar* units, jsize length) {
                return local<jstring>(env, std::make_shared<String>(std::u16string(units, units + length)));
            };
            table.NewStringUTF = [](JNIEnv* env, const char* bytes) -> jstring {
                return bytes != nullptr ? local<jstring>(env, string(bytes)) : nullptr;
            };
            table.GetStringLength = [](JNIEnv*, jstring reference) -> jsize {
                const auto string = get<String>(reference);
                return string ? static_cast<jsize>(string->text.size()) : 0;
            };
            table.GetStringUTFLength = [](JNIEnv*, jstring reference) -> jsize {
                return static_cast<jsize>(text(Environment::resolve(reference)).size());
            };
            table.GetStringChars = [](JNIEnv*, jstring reference, jboolean* copied) -> const jchar* {
                const auto string = get<String>(reference);
                if (copied != nullptr) *copied = JNI_FALSE;
                return string ? reinterpret_cast<const jchar*>(string->text.c_str()) : nullptr;
            };
            table.ReleaseStringChars    = [](JNIEnv*, jstring, const jchar*) {};
            table.GetStringCritical     = table.GetStringChars;
            table.ReleaseStringCritical = table.ReleaseStringChars;
            table.GetStringUTFChars     = [](JNIEnv*, jstring reference, jboolean* copied) -> const char* {
                const auto string = get<String>(reference);
                if (copied != nullptr) *copied = JNI_TRUE;
                return string ? ::strdup(encode(string->text).c_str()) : nullptr;
            };
            table.ReleaseStringUTFChars = [](JNIEnv*, jstring, const char* bytes) {
                std::free(const_cast<char*>(bytes));
            };
            table.GetStringRegion = [](JNIEnv* env, jstring reference, jsize start, jsize length, jchar* target) {
                const auto string = get<String>(reference);
                if (string && inside(env, string->text.size(), start, length)) {
                    std::copy_n(string->text.data() + start, length, target);
                }
            };
            table.GetStringUTFRegion = [](JNIEnv* env, jstring reference, jsize start, jsize length, char* target) {
                const auto string = get<String>(reference);
                if (string && inside(env, string->text.size(), start, length)) {
                    std::strcpy(target, encode(std::u16string_view(string->text).substr(start, length)).c_str());
                }
            };

            // 数组和缓冲区
            table.GetArrayLength = [](JNIEnv*, jarray reference) -> jsize {
                const auto array = get<Array>(reference);
                return array ? static_cast<jsize>(array->size()) : 0;
            };
            table.NewObjectArray = [](JNIEnv* env, jsize length, jclass element, jobject initial) {
                const auto&      name = classOf(element).name;
                std::vector<Ref> elements(length, Environment::resolve(initial));
                auto&            type = findClass(name.starts_with('[') ? "[" + name : "[L" + name + ";");
                return local<jobjectArray>(env, std::make_shared<ArrayOf<Ref>>(type, std::move(elements)));
            };
            table.GetObjectArrayElement = [](JNIEnv* env, jobjectArray reference, jsize index) -> jobject {
                const auto array = get<ArrayOf<Ref>>(reference);
                return array && inside(env, array->size(), index, 1) ? self(env).local(array->elements[index])
                                                                     : nullptr;
            };
            table.SetObjectArrayElement = [](JNIEnv* env, jobjectArray reference, jsize index, jobject element) {
                const auto array = get<ArrayOf<Ref>>(reference);
                if (array && inside(env, array->size(), index, 1)) {
                    array->elements[index] = Environment::resolve(element);
                }
            };
            table.GetPrimitiveArrayCritical = [](JNIEnv* env, jarray array, jboolean* copied) {
                return arrayElements(env, array, copied);
            };
            table.ReleasePrimitiveArrayCritical = [](JNIEnv*, jarray, void*, jint) {};
            table.NewDirectByteBuffer           = [](JNIEnv* env, void* address, jlong capacity) {
                return self(env).local(std::make_shared<ByteBuffer>(address, capacity));
            };
            table.GetDirectBufferAddress = [](JNIEnv*, jobject reference) -> void* {
                const auto buffer = get<ByteBuffer>(reference);
                return buffer ? buffer->address : nullptr;
            };
            table.GetDirectBufferCapacity = [](JNIEnv*, jobject reference) -> jlong {
                const auto buffer = get<ByteBuffer>(reference);
                return buffer ? buffer->capacity : -1;
            };
            return table;
        }
    } // namespace

    Environment::Environment() : mFrames{0} {
        static const auto table = makeTable();
        functions               = &table;
    }

    Environment* Environment::attached() { return tEnvironment; }

    Environment& Environment::current() {
        if (tEnvironment == nullptr) {
            struct ThreadEnd {
                ~ThreadEnd() { detach(); }
            };
            thread_local ThreadEnd end;
            tEnvironment = new Environment;
        }
        return *tEnvironment;
    }

    Ref Environment::resolve(jobject reference) {
        const auto* found = reinterpret_cast<const Reference*>(reference);
        if (found == nullptr) {
            return nullptr;
        }
        return found->kind == JNIWeakGlobalRefType ? found->weak.lock() : found->object;
    }

    jobject Environment::local(Ref object) {
        if (!object) {
            return nullptr;
        }
        return reinterpret_cast<jobject>(&mLocals.emplace_back(std::move(object)));
    }

    void Environment::release(jobject local) {
        auto* reference = reinterpret_cast<Reference*>(local);
        if (reference == nullptr || reference->kind != JNILocalRefType) {
            return;
        }
        reference->object = nullptr;
        // 长期不退出一帧的线程靠它收回位置：引用大多按相反的顺序释放。
        while (mLocals.size() > mFrames.back() && !mLocals.back().object) mLocals.pop_back();
    }

    void Environment::pushFrame() { mFrames.push_back(mLocals.size()); }

    void Environment::popFrame() {
        if (mFrames.size() == 1) {
            return; // 最外面一帧和线程一起结束
        }
        mLocals.resize(mFrames.back());
        mFrames.pop_back();
    }

    void Environment::raise(std::string_view type, std::string message) {
        exception = std::make_shared<Throwable>(findClass(type), std::move(message));
    }

    JavaVM* virtualMachine() {
        constexpr auto attach = [](JavaVM*, JNIEnv** env, void*) -> jint {
            *env = &Environment::current();
            return JNI_OK;
        };
        static const JNIInvokeInterface table{
            nullptr,
            nullptr,
            nullptr,
            [](JavaVM*) -> jint { return JNI_ERR; }, // 不支持关掉虚拟机
            attach,
            [](JavaVM*) -> jint {
                detach();
                return JNI_OK;
            },
            [](JavaVM*, void** env, jint) -> jint {
                *env = static_cast<JNIEnv*>(Environment::attached());
                return *env != nullptr ? JNI_OK : JNI_EDETACHED;
            },
            attach,
        };
        static JavaVM machine{&table};
        return &machine;
    }
} // namespace runtime::java
