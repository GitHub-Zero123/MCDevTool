#pragma once

#include <cstddef>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "object.hpp"

namespace runtime::java {
    // 引擎手里的 jobject 指向它。局部引用放在线程自己的 Environment 里，全局引用和弱引用单独分配。
    struct Reference {
        Ref                   object;
        std::weak_ptr<Object> weak;
        jobjectRefType        kind = JNILocalRefType;
    };

    // 一个线程的 JNIEnv。
    class Environment : public JNIEnv {
    public:
        Environment();

        static Environment& current();  // 没有登记过的线程先登记
        static Environment* attached(); // 没有登记过时为空

        [[nodiscard]] static Ref resolve(jobject reference);

        [[nodiscard]] jobject local(Ref object);
        void                  release(jobject local);
        void                  pushFrame();
        void                  popFrame();

        Ref  exception; // 已经抛出、还没有处理的异常
        void raise(std::string_view type, std::string message);

    private:
        std::deque<Reference>    mLocals; // 在末尾增减不影响其余元素的地址
        std::vector<std::size_t> mFrames; // 每一帧从 mLocals 的第几个开始
    };

    // 我们调用引擎的本地方法时放一个，期间产生的局部引用离开时全部放掉。
    class LocalFrame {
    public:
        LocalFrame() : environment(Environment::current()) { environment.pushFrame(); }
        ~LocalFrame() { environment.popFrame(); }
        LocalFrame(const LocalFrame&)            = delete;
        LocalFrame& operator=(const LocalFrame&) = delete;

        Environment& environment;
    };

    JavaVM* virtualMachine();
} // namespace runtime::java
