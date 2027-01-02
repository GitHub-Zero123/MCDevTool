#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <thread>

#include <pthread.h>
#include <pthread/qos.h>
#include <sched.h>
#include <unistd.h>

#include "../options.hpp"
#include "abi.hpp"
#include "threads.hpp"
#include "topics.hpp"
#include "translate.hpp"
#include "waiting.hpp"

// 苹果的 C++ 运行库用它登记 thread_local 对象的析构函数，在线程结束、清理 pthread 键之前调用，与安卓的顺序一致。
extern "C" void _tlv_atexit(void (*destructor)(void*), void* object);

namespace runtime::bionic {
    namespace {
        constexpr std::int64_t Second           = 1'000'000'000;
        constexpr std::size_t  DefaultStackSize = 1 << 20;
        // 苹果自己的默认值，系统的框架指望至少有这么多；FMOD 有的线程只要 16 KB。
        constexpr std::size_t MinimumStackSize = 512 << 10;
        constexpr int         Detached         = 1; // PTHREAD_CREATE_DETACHED，也是 ThreadAttributes::flags 里的一位
        constexpr int         MaximumPriority  = 99;

        // 安卓的互斥锁、条件变量和读写锁装不下苹果的，只保证 4 字节对齐，也可能不经初始化就使用
        // （静态初始化：第一个整数里写着种类，其余全零）。所以真正的对象放在堆上，第一次使用时建立，
        // 指针记在第一个整数之后第一个对齐的 8 字节里。
        template <class Host>
        std::atomic<Host*>& hostSlot(int* object) {
            const auto place = (reinterpret_cast<std::uintptr_t>(object + 1) + 7) & ~std::uintptr_t{7};
            return *reinterpret_cast<std::atomic<Host*>*>(place);
        }

        constexpr int KindShift = 14; // 互斥锁的种类写在第一个整数的第 14 位起：0 普通、1 可重入、2 查错

        void construct(pthread_mutex_t* host, int first) {
            constexpr int       kinds[]{PTHREAD_MUTEX_NORMAL, PTHREAD_MUTEX_RECURSIVE, PTHREAD_MUTEX_ERRORCHECK, 0};
            pthread_mutexattr_t attributes;
            pthread_mutexattr_init(&attributes);
            pthread_mutexattr_settype(&attributes, kinds[first >> KindShift & 3]);
            pthread_mutex_init(host, &attributes);
            pthread_mutexattr_destroy(&attributes);
        }
        void construct(pthread_cond_t* host, int) { pthread_cond_init(host, nullptr); }
        void construct(pthread_rwlock_t* host, int) { pthread_rwlock_init(host, nullptr); }
        int  destruct(pthread_mutex_t* host) { return pthread_mutex_destroy(host); }
        int  destruct(pthread_cond_t* host) { return pthread_cond_destroy(host); }
        int  destruct(pthread_rwlock_t* host) { return pthread_rwlock_destroy(host); }

        template <class Host>
        [[gnu::noinline]] Host* create(int* object) {
            auto  created = std::make_unique<Host>();
            Host* winner  = nullptr;
            construct(created.get(), *object);
            if (hostSlot<Host>(object).compare_exchange_strong(winner, created.get(), std::memory_order_acq_rel)) {
                return created.release();
            }
            destruct(created.get()); // 另一个线程抢先建好了
            return winner;
        }

        template <class Host>
        Host* hosted(int* object) {
            Host* const existing = hostSlot<Host>(object).load(std::memory_order_acquire);
            return existing != nullptr ? existing : create<Host>(object);
        }

        // 只作用在一个对象上的系统函数：加锁、放开……
        template <auto Function>
        struct OnObject;
        template <class Host, int (*Function)(Host*)>
        struct OnObject<Function> {
            static int call(int* object) { return androidError(Function(hosted<Host>(object))); }
        };
        template <auto Function>
        void* onObject() {
            return address(OnObject<Function>::call);
        }

        // 还有线程在用时系统返回 EBUSY，对象留着：条件变量可以在被唤醒的线程离开之前销毁。
        template <class Host>
        int release(int* object) {
            auto&       slot  = hostSlot<Host>(object);
            Host* const host  = slot.load(std::memory_order_acquire);
            const int   error = host == nullptr ? 0 : destruct(host);
            if (error == 0) {
                slot.store(nullptr, std::memory_order_relaxed);
                delete host;
            }
            return androidError(error);
        }

        int initializeMutex(int* mutex, const long* kind) {
            *mutex = kind == nullptr ? 0 : static_cast<int>(*kind) << KindShift;
            hostSlot<pthread_mutex_t>(mutex).store(nullptr, std::memory_order_relaxed);
            return 0;
        }

        int clearAttributes(long* attributes) { // 互斥锁和条件变量的都是一个 long
            *attributes = 0;
            return 0;
        }

        int setMutexKind(long* attributes, int kind) {
            if (kind < 0 || kind > 2) {
                return androidError(EINVAL);
            }
            *attributes = kind;
            return 0;
        }

        // 条件变量的第一个整数记着计时用的时钟，编号与 clock_gettime 的相同；静态初始化的是 0，日历时间。
        int initializeCondition(int* condition, const long* clock) {
            *condition = clock == nullptr ? 0 : static_cast<int>(*clock);
            hostSlot<pthread_cond_t>(condition).store(nullptr, std::memory_order_relaxed);
            return 0;
        }

        int setConditionClock(long* attributes, int clock) {
            if (clock != 0 && clock != 1) {
                return androidError(EINVAL);
            }
            *attributes = clock;
            return 0;
        }

        template <int (*Function)(pthread_cond_t*)>
        int notify(int* condition) {
            // 还没建立就是没有线程等过
            pthread_cond_t* const host = hostSlot<pthread_cond_t>(condition).load(std::memory_order_acquire);
            return host == nullptr ? 0 : androidError(Function(host));
        }

        int wait(int* condition, int* mutex) {
            return androidError(pthread_cond_wait(hosted<pthread_cond_t>(condition), hosted<pthread_mutex_t>(mutex)));
        }

        int waitUntil(int* condition, int* mutex, const timespec* deadline) {
            if (deadline->tv_nsec < 0 || deadline->tv_nsec >= Second) {
                return androidError(EINVAL);
            }
            // 苹果的绝对时刻只能是日历时间，所以换成还要等多久。0 在内核里表示永远等下去；
            // 已经过期也要等 1 纳秒，因为调用者指望这期间锁被放开过一次。
            const auto     left = std::max<std::int64_t>(nanosecondsUntil(*hostClock(*condition), *deadline), 1);
            const timespec relative{left / Second, left % Second};
            return androidError(pthread_cond_timedwait_relative_np(
                hosted<pthread_cond_t>(condition),
                hosted<pthread_mutex_t>(mutex),
                &relative
            ));
        }

        int initializeLock(int* lock, const void*) {
            hostSlot<pthread_rwlock_t>(lock).store(nullptr, std::memory_order_relaxed);
            return 0;
        }

        int once(std::atomic<std::uint32_t>* state, void (*routine)()) {
            enum : std::uint32_t { New, Running, Done };
            auto seen = state->load(std::memory_order_acquire);
            while (seen != Done) {
                if (seen == Running) {
                    waitOn(*state, Running);
                    seen = state->load(std::memory_order_acquire);
                } else if (state->compare_exchange_strong(seen, Running, std::memory_order_acquire)) {
                    routine();
                    state->store(Done, std::memory_order_release);
                    wake(*state, true);
                    break;
                }
            }
            return 0;
        }

        // 信号量只有 16 字节，苹果又没有匿名信号量。第一个整数是余量，Contended 表示余量为 0 而且有线程在等。
        using Semaphore                   = std::atomic<std::uint32_t>;
        constexpr std::uint32_t Contended = ~0u;

        int initializeSemaphore(Semaphore* semaphore, int, unsigned count) {
            semaphore->store(count);
            return 0;
        }

        bool take(Semaphore& semaphore) {
            auto count = semaphore.load(std::memory_order_relaxed);
            while (count != 0 && count != Contended) {
                if (semaphore.compare_exchange_weak(count, count - 1, std::memory_order_acquire)) {
                    return true;
                }
            }
            return false;
        }

        int tryWaitSemaphore(Semaphore* semaphore) { return take(*semaphore) ? 0 : fail(EAGAIN); }

        int waitSemaphoreUntil(Semaphore* semaphore, const timespec* deadline) {
            while (!take(*semaphore)) {
                std::uint32_t empty = 0;
                semaphore->compare_exchange_strong(empty, Contended, std::memory_order_relaxed);
                if (empty != 0 && empty != Contended) {
                    continue; // 刚好有人放了一个
                }
                const auto left =
                    deadline == nullptr ? std::nullopt : std::optional(nanosecondsUntil(CLOCK_REALTIME, *deadline));
                if (!waitOn(*semaphore, Contended, left)) {
                    return fail(ETIMEDOUT);
                }
            }
            return 0;
        }
        int waitSemaphore(Semaphore* semaphore) { return waitSemaphoreUntil(semaphore, nullptr); }

        int postSemaphore(Semaphore* semaphore) {
            auto count = semaphore->load(std::memory_order_relaxed);
            while (!semaphore->compare_exchange_weak(
                count,
                count == Contended ? 1 : count + 1,
                std::memory_order_release,
                std::memory_order_relaxed
            )) {}
            if (count == Contended) {
                wake(*semaphore, true); // 没抢到的会重新记上 Contended
            }
            return 0;
        }

        int initializeAttributes(ThreadAttributes* attributes) {
            *attributes           = {};
            attributes->stackSize = DefaultStackSize;
            return 0;
        }

        int setDetachState(ThreadAttributes* attributes, int state) {
            if (state != 0 && state != Detached) {
                return androidError(EINVAL);
            }
            attributes->flags = (attributes->flags & ~Detached) | state;
            return 0;
        }

        int setStackSize(ThreadAttributes* attributes, std::size_t size) {
            if (size < PTHREAD_STACK_MIN) {
                return androidError(EINVAL);
            }
            attributes->stackSize = size;
            return 0;
        }

        int getStack(const ThreadAttributes* attributes, void** stack, std::size_t* size) {
            *stack = attributes->stack;
            *size  = attributes->stackSize;
            return 0;
        }

        int
        createThread(pthread_t* thread, const ThreadAttributes* requested, void* (*routine)(void*), void* argument) {
            pthread_attr_t attributes;
            pthread_attr_init(&attributes);
            const std::size_t page = getpagesize();
            const std::size_t size =
                requested == nullptr ? DefaultStackSize : std::max(requested->stackSize, MinimumStackSize);
            pthread_attr_setstacksize(&attributes, (size + page - 1) & ~(page - 1)); // 必须是整页
            if (requested != nullptr && (requested->flags & Detached) != 0) {
                pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
            }
            // 系统按这个决定用快的还是省电的核心
            pthread_attr_set_qos_class_np(
                &attributes,
                options().background ? QOS_CLASS_USER_INITIATED : QOS_CLASS_USER_INTERACTIVE,
                0
            );
            const int error = pthread_create(thread, &attributes, routine, argument);
            pthread_attr_destroy(&attributes);
            return androidError(error);
        }

        // V8 和 Python 用它得知栈有多大。
        int getAttributes(pthread_t thread, ThreadAttributes* attributes) {
            initializeAttributes(attributes);
            attributes->stackSize = pthread_get_stacksize_np(thread);
            attributes->stack     = static_cast<std::byte*>(pthread_get_stackaddr_np(thread)) - attributes->stackSize;
            return 0;
        }

        int setName(pthread_t thread, const char* name) {
            // 苹果只能给当前线程起名，引擎也只这样用
            return pthread_equal(thread, pthread_self()) != 0 ? androidError(pthread_setname_np(name)) : 0;
        }

        int threadIdOf(pthread_t thread) {
            if (pthread_equal(thread, pthread_self()) != 0) {
                return threadId();
            }
            std::uint64_t id = 0;
            pthread_threadid_np(thread, &id);
            return static_cast<int>(id);
        }

        // 键在安卓是 int，苹果是 long。
        int createKey(int* key, void (*destructor)(void*)) {
            pthread_key_t host  = 0;
            const int     error = pthread_key_create(&host, destructor);
            *key                = static_cast<int>(host);
            return androidError(error);
        }
        int   deleteKey(unsigned key) { return androidError(pthread_key_delete(key)); }
        void* getSpecific(unsigned key) { return pthread_getspecific(key); }
        int   setSpecific(unsigned key, const void* value) { return androidError(pthread_setspecific(key, value)); }

        int atThreadExit(void (*destructor)(void*), void* object, void*) {
            _tlv_atexit(destructor, object);
            return 0;
        }

        // 核心和优先级由系统按 QoS 安排，引擎的要求一概答应而不执行：
        // 在苹果上改优先级会让线程永久失去 QoS，setpriority 则会改掉整个进程的。
        int agree() { return 0; }

        int getSchedule(pthread_t, int* policy, int* priority) {
            *policy   = 0; // SCHED_OTHER
            *priority = 0;
            return 0;
        }
        int maximumPriority(int policy) { return policy == 1 || policy == 2 ? MaximumPriority : 0; }
        int minimumPriority(int policy) { return policy == 1 || policy == 2 ? 1 : 0; }

        int getAffinity(int, std::size_t size, void* set) {
            std::memset(set, 0, size);
            const auto cores = std::min<std::size_t>(coreCount(), size * 8);
            for (std::size_t core = 0; core < cores; ++core) {
                static_cast<unsigned char*>(set)[core / 8] |= 1 << core % 8;
            }
            return 0;
        }
    } // namespace

    int threadId() {
        if (pthread_main_np() != 0) {
            return getpid(); // Linux 上主线程的编号就是进程号
        }
        std::uint64_t id = 0;
        pthread_threadid_np(nullptr, &id);
        return static_cast<int>(id);
    }

    int coreCount() { return static_cast<int>(std::clamp(std::thread::hardware_concurrency(), 4u, 8u)); }

    Symbols threadSymbols() {
        Symbols table{
            {"__cxa_thread_atexit_impl", address(atThreadExit)},
            {"gettid", address(threadId)},
            {"pthread_attr_destroy", address(agree)},
            {"pthread_attr_getstack", address(getStack)},
            {"pthread_attr_init", address(initializeAttributes)},
            {"pthread_attr_setdetachstate", address(setDetachState)},
            {"pthread_attr_setschedparam", address(agree)},
            {"pthread_attr_setstacksize", address(setStackSize)},
            {"pthread_cond_broadcast", address(notify<pthread_cond_broadcast>)},
            {"pthread_cond_destroy", address(release<pthread_cond_t>)},
            {"pthread_cond_init", address(initializeCondition)},
            {"pthread_cond_signal", address(notify<pthread_cond_signal>)},
            {"pthread_cond_timedwait", address(waitUntil)},
            {"pthread_cond_wait", address(wait)},
            {"pthread_condattr_destroy", address(agree)},
            {"pthread_condattr_init", address(clearAttributes)},
            {"pthread_condattr_setclock", address(setConditionClock)},
            {"pthread_create", address(createThread)},
            {"pthread_detach", errorAdapted<::pthread_detach>()},
            {"pthread_getattr_np", address(getAttributes)},
            {"pthread_getschedparam", address(getSchedule)},
            {"pthread_getspecific", address(getSpecific)},
            {"pthread_gettid_np", address(threadIdOf)},
            {"pthread_join", errorAdapted<::pthread_join>()},
            {"pthread_key_create", address(createKey)},
            {"pthread_key_delete", address(deleteKey)},
            {"pthread_mutex_destroy", address(release<pthread_mutex_t>)},
            {"pthread_mutex_init", address(initializeMutex)},
            {"pthread_mutex_lock", onObject<::pthread_mutex_lock>()},
            {"pthread_mutex_trylock", onObject<::pthread_mutex_trylock>()},
            {"pthread_mutex_unlock", onObject<::pthread_mutex_unlock>()},
            {"pthread_mutexattr_destroy", address(agree)},
            {"pthread_mutexattr_init", address(clearAttributes)},
            {"pthread_mutexattr_settype", address(setMutexKind)},
            {"pthread_once", address(once)},
            {"pthread_rwlock_destroy", address(release<pthread_rwlock_t>)},
            {"pthread_rwlock_init", address(initializeLock)},
            {"pthread_rwlock_rdlock", onObject<::pthread_rwlock_rdlock>()},
            {"pthread_rwlock_tryrdlock", onObject<::pthread_rwlock_tryrdlock>()},
            {"pthread_rwlock_trywrlock", onObject<::pthread_rwlock_trywrlock>()},
            {"pthread_rwlock_unlock", onObject<::pthread_rwlock_unlock>()},
            {"pthread_rwlock_wrlock", onObject<::pthread_rwlock_wrlock>()},
            {"pthread_setname_np", address(setName)},
            {"pthread_setschedparam", address(agree)},
            {"pthread_setspecific", address(setSpecific)},
            {"sched_get_priority_max", address(maximumPriority)},
            {"sched_get_priority_min", address(minimumPriority)},
            {"sched_getaffinity", address(getAffinity)},
            {"sched_setaffinity", address(agree)},
            {"sem_destroy", address(agree)},
            {"sem_init", address(initializeSemaphore)},
            {"sem_post", address(postSemaphore)},
            {"sem_timedwait", address(waitSemaphoreUntil)},
            {"sem_trywait", address(tryWaitSemaphore)},
            {"sem_wait", address(waitSemaphore)},
            {"setpriority", address(agree)},
        };
        direct(table, "pthread_equal pthread_exit pthread_self sched_yield");
        return table;
    }
} // namespace runtime::bionic
