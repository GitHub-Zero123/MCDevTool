#include "graphics.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>

#include <dlfcn.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl32.h>

#include "../log.hpp"
#include "native_window.hpp"
#include "window.hpp"

namespace runtime {
    namespace {
        // clang-format off
        // EGL 1.5 和 GLES 2.0 的全部函数。更新的引擎用 eglGetProcAddress 去要，不直接引用。
        constexpr const char* EglNames[]{
            "eglBindAPI", "eglBindTexImage", "eglChooseConfig", "eglClientWaitSync", "eglCopyBuffers",
            "eglCreateContext", "eglCreateImage", "eglCreatePbufferFromClientBuffer", "eglCreatePbufferSurface",
            "eglCreatePixmapSurface", "eglCreatePlatformPixmapSurface", "eglCreatePlatformWindowSurface",
            "eglCreateSync", "eglCreateWindowSurface", "eglDestroyContext", "eglDestroyImage", "eglDestroySurface",
            "eglDestroySync", "eglGetConfigAttrib", "eglGetConfigs", "eglGetCurrentContext", "eglGetCurrentDisplay",
            "eglGetCurrentSurface", "eglGetDisplay", "eglGetError", "eglGetPlatformDisplay", "eglGetProcAddress",
            "eglGetSyncAttrib", "eglInitialize", "eglMakeCurrent", "eglQueryAPI", "eglQueryContext",
            "eglQueryString", "eglQuerySurface", "eglReleaseTexImage", "eglReleaseThread", "eglSurfaceAttrib",
            "eglSwapBuffers", "eglSwapInterval", "eglTerminate", "eglWaitClient", "eglWaitGL", "eglWaitNative",
            "eglWaitSync",
        };
        constexpr const char* GlesNames[]{
            "glActiveTexture", "glAttachShader", "glBindAttribLocation", "glBindBuffer", "glBindFramebuffer",
            "glBindRenderbuffer", "glBindTexture", "glBlendColor", "glBlendEquation", "glBlendEquationSeparate",
            "glBlendFunc", "glBlendFuncSeparate", "glBufferData", "glBufferSubData", "glCheckFramebufferStatus",
            "glClear", "glClearColor", "glClearDepthf", "glClearStencil", "glColorMask", "glCompileShader",
            "glCompressedTexImage2D", "glCompressedTexSubImage2D", "glCopyTexImage2D", "glCopyTexSubImage2D",
            "glCreateProgram", "glCreateShader", "glCullFace", "glDeleteBuffers", "glDeleteFramebuffers",
            "glDeleteProgram", "glDeleteRenderbuffers", "glDeleteShader", "glDeleteTextures", "glDepthFunc",
            "glDepthMask", "glDepthRangef", "glDetachShader", "glDisable", "glDisableVertexAttribArray",
            "glDrawArrays", "glDrawElements", "glEnable", "glEnableVertexAttribArray", "glFinish", "glFlush",
            "glFramebufferRenderbuffer", "glFramebufferTexture2D", "glFrontFace", "glGenBuffers",
            "glGenFramebuffers", "glGenRenderbuffers", "glGenTextures", "glGenerateMipmap", "glGetActiveAttrib",
            "glGetActiveUniform", "glGetAttachedShaders", "glGetAttribLocation", "glGetBooleanv",
            "glGetBufferParameteriv", "glGetError", "glGetFloatv", "glGetFramebufferAttachmentParameteriv",
            "glGetIntegerv", "glGetProgramInfoLog", "glGetProgramiv", "glGetRenderbufferParameteriv",
            "glGetShaderInfoLog", "glGetShaderPrecisionFormat", "glGetShaderSource", "glGetShaderiv", "glGetString",
            "glGetTexParameterfv", "glGetTexParameteriv", "glGetUniformLocation", "glGetUniformfv", "glGetUniformiv",
            "glGetVertexAttribPointerv", "glGetVertexAttribfv", "glGetVertexAttribiv", "glHint", "glIsBuffer",
            "glIsEnabled", "glIsFramebuffer", "glIsProgram", "glIsRenderbuffer", "glIsShader", "glIsTexture",
            "glLineWidth", "glLinkProgram", "glPixelStorei", "glPolygonOffset", "glReadPixels",
            "glReleaseShaderCompiler", "glRenderbufferStorage", "glSampleCoverage", "glScissor", "glShaderBinary",
            "glShaderSource", "glStencilFunc", "glStencilFuncSeparate", "glStencilMask", "glStencilMaskSeparate",
            "glStencilOp", "glStencilOpSeparate", "glTexImage2D", "glTexParameterf", "glTexParameterfv",
            "glTexParameteri", "glTexParameteriv", "glTexSubImage2D", "glUniform1f", "glUniform1fv", "glUniform1i",
            "glUniform1iv", "glUniform2f", "glUniform2fv", "glUniform2i", "glUniform2iv", "glUniform3f",
            "glUniform3fv", "glUniform3i", "glUniform3iv", "glUniform4f", "glUniform4fv", "glUniform4i",
            "glUniform4iv", "glUniformMatrix2fv", "glUniformMatrix3fv", "glUniformMatrix4fv", "glUseProgram",
            "glValidateProgram", "glVertexAttrib1f", "glVertexAttrib1fv", "glVertexAttrib2f", "glVertexAttrib2fv",
            "glVertexAttrib3f", "glVertexAttrib3fv", "glVertexAttrib4f", "glVertexAttrib4fv",
            "glVertexAttribPointer", "glViewport",
        };
        // clang-format on

        // 可以赋给任何类型的函数指针。
        struct Address {
            void* value;

            template <class Function>
            operator Function*() const {
                return reinterpret_cast<Function*>(value);
            }
        };

        // ANGLE 的两个库，在程序包的 Frameworks 里，和其中我们自己要调用的函数。
        struct Angle {
            void* egl  = open("@rpath/libEGL.dylib");
            void* gles = open("@rpath/libGLESv2.dylib");

            PFNEGLGETPLATFORMDISPLAYPROC  getPlatformDisplay  = Address{::dlsym(egl, "eglGetPlatformDisplay")};
            PFNEGLCREATEWINDOWSURFACEPROC createWindowSurface = Address{::dlsym(egl, "eglCreateWindowSurface")};
            PFNEGLDESTROYSURFACEPROC      destroySurface      = Address{::dlsym(egl, "eglDestroySurface")};
            PFNEGLQUERYSURFACEPROC        querySurface        = Address{::dlsym(egl, "eglQuerySurface")};
            PFNEGLSWAPBUFFERSPROC         swapBuffers         = Address{::dlsym(egl, "eglSwapBuffers")};
            PFNEGLGETPROCADDRESSPROC      getProcAddress      = Address{::dlsym(egl, "eglGetProcAddress")};

            PFNGLBINDBUFFERPROC      bindBuffer      = Address{::dlsym(gles, "glBindBuffer")};
            PFNGLBINDFRAMEBUFFERPROC bindFramebuffer = Address{::dlsym(gles, "glBindFramebuffer")};
            PFNGLFINISHPROC          finish          = Address{::dlsym(gles, "glFinish")};
            PFNGLGETINTEGERVPROC     getIntegerv     = Address{::dlsym(gles, "glGetIntegerv")};
            PFNGLPIXELSTOREIPROC     pixelStorei     = Address{::dlsym(gles, "glPixelStorei")};
            PFNGLREADPIXELSPROC      readPixels      = Address{::dlsym(gles, "glReadPixels")};

            static void* open(const char* name) {
                auto* const library = ::dlopen(name, RTLD_NOW | RTLD_LOCAL);
                if (library == nullptr) fatal("Launcher", std::string("无法装载图形库：") + ::dlerror());
                return library;
            }
        };

        const Angle& angle() {
            static const Angle loaded;
            return loaded;
        }

        // 引擎画面所在的表面。只在引擎的渲染线程上用。
        struct Screen {
            EGLDisplay            display = EGL_NO_DISPLAY;
            EGLSurface            surface = EGL_NO_SURFACE;
            void*                 layer   = nullptr;
            std::function<void()> done; // 见 onFrame
        };

        Screen& screen() {
            static Screen shared;
            return shared;
        }

        std::atomic<unsigned long long> drawn{0};

        EGLDisplay getDisplay(EGLNativeDisplayType) {
            constexpr EGLAttrib metal[]{EGL_PLATFORM_ANGLE_TYPE_ANGLE, EGL_PLATFORM_ANGLE_TYPE_METAL_ANGLE, EGL_NONE};
            return angle().getPlatformDisplay(EGL_PLATFORM_ANGLE_ANGLE, nullptr, metal);
        }

        // 窗口大小变了以后引擎会销毁表面再建一个。
        EGLSurface createWindowSurface(
            EGLDisplay          display,
            EGLConfig           config,
            EGLNativeWindowType window,
            const EGLint*       attributes
        ) {
            auto& target   = screen();
            target.display = display;
            target.layer   = static_cast<ANativeWindow*>(window)->layer;
            target.surface = angle().createWindowSurface(display, config, target.layer, attributes);
            return target.surface;
        }

        EGLBoolean destroySurface(EGLDisplay display, EGLSurface surface) {
            if (surface == screen().surface) screen().surface = EGL_NO_SURFACE;
            return angle().destroySurface(display, surface);
        }

        // 引擎自己不限制帧数。
        void pace(int framesPerSecond) {
            using Clock        = std::chrono::steady_clock;
            const auto  period = std::chrono::nanoseconds(std::chrono::seconds(1)) / framesPerSecond;
            static auto due    = Clock::now();
            // 看得见的窗口还要等屏幕刷新，两边的步子不会完全一样：晚了一点就不再等，也不从头算。
            due = std::max(due + period, Clock::now() - period / 4);
            std::this_thread::sleep_until(due);
        }

        EGLBoolean swapBuffers(EGLDisplay display, EGLSurface surface) {
            if (surface != screen().surface) return angle().swapBuffers(display, surface);
            ++drawn;
            if (screen().done) screen().done();
            if (const int limit = frameLimit(); limit != 0) pace(limit);
            if (nextDrawableReady(screen().layer)) return angle().swapBuffers(display, surface);
            // 窗口看不见，或者不限帧率、画得比屏幕刷新快，系统还没归还画布。这一帧不交出去，引擎接着在同一块上画。
            angle().finish();
            return EGL_TRUE;
        }

        // 引擎把间隔设成 0，由安卓的 Swappy 掌握节奏。这里没有 Swappy，始终跟着屏幕刷新走。
        EGLBoolean swapInterval(EGLDisplay, EGLint) { return EGL_TRUE; }

        template <std::size_t Size>
        struct Name {
            char text[Size]{};
            consteval Name(const char (&source)[Size]) { std::ranges::copy(source, text); }
        };

        // 前 8 个参数在寄存器里，两边相同。其余的在栈上，安卓每个占 8 字节，苹果的平台按各自的大小
        // 紧挨着放，所以栈上不止一个小参数的函数要转一道：每个按 8 字节取，再照原来的类型交给 ANGLE。
        template <Name Function, class Prototype>
        struct FromAndroid;
        template <Name Function, class... Arguments>
        struct FromAndroid<Function, void (*)(Arguments...)> {
            static inline void (*target)(Arguments...) = nullptr;

            template <std::size_t... Index>
            static void* wrap(std::index_sequence<Index...>) {
                constexpr auto call = [](std::conditional_t<(Index < 8), Arguments, std::uint64_t>... values) {
                    target((Arguments)values...);
                };
                return reinterpret_cast<void*>(+call);
            }

            static std::pair<const std::string, void*> entry() {
                target = Address{::dlsym(angle().gles, Function.text)};
                return {Function.text, target == nullptr ? nullptr : wrap(std::index_sequence_for<Arguments...>{})};
            }
        };

        void* getProcAddress(const char* name);

        // 不能直接交给引擎的函数。
        const Symbols& replacements() {
            static const Symbols symbols{
                {"eglGetDisplay", address(getDisplay)},
                {"eglCreateWindowSurface", address(createWindowSurface)},
                {"eglDestroySurface", address(destroySurface)},
                {"eglSwapBuffers", address(swapBuffers)},
                {"eglSwapInterval", address(swapInterval)},
                {"eglGetProcAddress", address(getProcAddress)},
                FromAndroid<"glBlitFramebuffer", PFNGLBLITFRAMEBUFFERPROC>::entry(),
                FromAndroid<"glBlitFramebufferANGLE", PFNGLBLITFRAMEBUFFERPROC>::entry(),
                FromAndroid<"glBlitFramebufferNV", PFNGLBLITFRAMEBUFFERPROC>::entry(),
                FromAndroid<"glTexSubImage3D", PFNGLTEXSUBIMAGE3DPROC>::entry(),
                FromAndroid<"glTexSubImage3DOES", PFNGLTEXSUBIMAGE3DPROC>::entry(),
                FromAndroid<"glCompressedTexSubImage3D", PFNGLCOMPRESSEDTEXSUBIMAGE3DPROC>::entry(),
                FromAndroid<"glCompressedTexSubImage3DOES", PFNGLCOMPRESSEDTEXSUBIMAGE3DPROC>::entry(),
                FromAndroid<"glCopyImageSubData", PFNGLCOPYIMAGESUBDATAPROC>::entry(),
                FromAndroid<"glCopyImageSubDataEXT", PFNGLCOPYIMAGESUBDATAPROC>::entry(),
                FromAndroid<"glCopyImageSubDataOES", PFNGLCOPYIMAGESUBDATAPROC>::entry(),
            };
            return symbols;
        }

        void* getProcAddress(const char* name) {
            const auto found = replacements().find(name);
            return found != replacements().end() ? found->second : address(angle().getProcAddress(name));
        }

        GLint integer(GLenum name) {
            GLint value = 0;
            angle().getIntegerv(name, &value);
            return value;
        }
    } // namespace

    Symbols eglSymbols() {
        Symbols symbols;
        for (const auto* name : EglNames) symbols[name] = getProcAddress(name);
        return symbols;
    }

    Symbols glesSymbols() {
        Symbols symbols;
        for (const auto* name : GlesNames) symbols[name] = ::dlsym(angle().gles, name);
        return symbols;
    }

    void onFrame(std::function<void()> callback) { screen().done = std::move(callback); }

    unsigned long long framesDrawn() { return drawn; }

    Frame readFrame() {
        const auto& gl = angle();
        Frame       frame;
        gl.querySurface(screen().display, screen().surface, EGL_WIDTH, &frame.width);
        gl.querySurface(screen().display, screen().surface, EGL_HEIGHT, &frame.height);
        frame.pixels.resize(static_cast<std::size_t>(frame.width) * static_cast<std::size_t>(frame.height) * 4);

        // 引擎的状态用完放回去。
        const auto                         framebuffer = static_cast<GLuint>(integer(GL_READ_FRAMEBUFFER_BINDING));
        const auto                         buffer      = static_cast<GLuint>(integer(GL_PIXEL_PACK_BUFFER_BINDING));
        constexpr std::pair<GLenum, GLint> layout[]{
            {GL_PACK_ALIGNMENT, 4},
            {GL_PACK_ROW_LENGTH, 0},
            {GL_PACK_SKIP_ROWS, 0},
            {GL_PACK_SKIP_PIXELS, 0},
        };
        std::vector<GLint> kept;
        for (const auto& [name, value] : layout) {
            kept.push_back(integer(name));
            gl.pixelStorei(name, value);
        }
        gl.bindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        gl.bindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        gl.readPixels(0, 0, frame.width, frame.height, GL_RGBA, GL_UNSIGNED_BYTE, frame.pixels.data());
        gl.bindBuffer(GL_PIXEL_PACK_BUFFER, buffer);
        gl.bindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
        for (std::size_t index = 0; index < kept.size(); ++index) gl.pixelStorei(layout[index].first, kept[index]);
        return frame;
    }
} // namespace runtime
