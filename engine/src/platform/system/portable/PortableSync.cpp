// Portable synchronization objects, threads and thread-local storage built on
// the C++17 standard library.

#include "PortableBackend.h"

#include "PortableCommon.h"

#if defined(SHINKOU_PLATFORM_WINDOWS)
#include "../windows/WindowsBackend.h"
#endif

#if defined(SHINKOU_PLATFORM_WINDOWS) && defined(_MSC_VER)
// MSVC keeps the promise's internal mutex locked until thread exit after
// set_value_at_thread_exit(). Even wait_for(0) can then block on that mutex.
#define SHINKOU_PORTABLE_WAIT_WIN32_THREAD 1
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>

namespace shinkou::platform::detail {
namespace {

struct PortableSyncToken {
    int value{0};
};
PortableSyncToken g_portable_sync_token;

std::atomic<std::uint64_t> g_next_thread_id{1};
thread_local std::uint64_t t_portable_thread_id{0};

#if !defined(SHINKOU_PLATFORM_WINDOWS)
std::atomic<std::uint32_t> g_thread_local_next{1};
thread_local std::unordered_map<std::uint32_t, void *> t_thread_local_values;
#endif

constexpr std::chrono::nanoseconds to_chrono(Nanoseconds value) {
    return std::chrono::nanoseconds{value};
}

} // namespace

std::uint64_t portable_current_thread_id() noexcept {
    if (t_portable_thread_id == 0)
        t_portable_thread_id = g_next_thread_id.fetch_add(1, std::memory_order_relaxed);
    return t_portable_thread_id;
}

// ---------------------------------------------------------------------------
// Mutex
// ---------------------------------------------------------------------------
class PortableMutex final : public IMutex {
  public:
    explicit PortableMutex(bool recursive) : recursive_(recursive) {
    }

    void lock() override {
        if (recursive_)
            recursive_mutex_.lock();
        else
            mutex_.lock();
    }

    bool try_lock() override {
        return recursive_ ? recursive_mutex_.try_lock() : mutex_.try_lock();
    }

    void unlock() override {
        if (recursive_)
            recursive_mutex_.unlock();
        else
            mutex_.unlock();
    }

    void *native_handle() noexcept override {
        return recursive_ ? static_cast<void *>(&recursive_mutex_) : static_cast<void *>(&mutex_);
    }

    const void *backend_token() const noexcept override {
        return &g_portable_sync_token;
    }

  private:
    bool recursive_{false};
    std::mutex mutex_;
    std::recursive_mutex recursive_mutex_;
};

// ---------------------------------------------------------------------------
// Condition variable
// ---------------------------------------------------------------------------
class PortableConditionVariable final : public IConditionVariable {
  public:
    void wait(IMutex &mutex) override {
        (void)wait_for(mutex, kInfiniteTimeout);
    }

    bool wait_for(IMutex &mutex, Nanoseconds timeout) override {
        if (mutex.backend_token() != &g_portable_sync_token)
            return false;
        if (timeout < 0) {
            condition_.wait(mutex);
            return true;
        }
        return condition_.wait_for(mutex, to_chrono(timeout)) == std::cv_status::no_timeout;
    }

    void notify_one() override {
        condition_.notify_one();
    }

    void notify_all() override {
        condition_.notify_all();
    }

    void *native_handle() noexcept override {
        return &condition_;
    }

  private:
    std::condition_variable_any condition_;
};

// ---------------------------------------------------------------------------
// Semaphore
// ---------------------------------------------------------------------------
class PortableSemaphore final : public ISemaphore {
  public:
    explicit PortableSemaphore(const SemaphoreOptions &options) {
        if (options.initial_count < 0 || options.maximum_count <= 0 ||
            options.initial_count > options.maximum_count) {
            error_ = make_error(ErrorCode::InvalidArgument, 0,
                                "semaphore count must satisfy 0 <= initial <= maximum");
            return;
        }
        count_ = options.initial_count;
        maximum_ = options.maximum_count;
        valid_ = true;
    }

    bool valid() const noexcept {
        return valid_;
    }

    const SystemError &error() const noexcept {
        return error_;
    }

    void wait() override {
        std::unique_lock<std::mutex> lock(mutex_);
        condition_.wait(lock, [this] { return count_ > 0; });
        --count_;
    }

    bool wait_for(Nanoseconds timeout) override {
        std::unique_lock<std::mutex> lock(mutex_);
        if (timeout < 0) {
            condition_.wait(lock, [this] { return count_ > 0; });
            --count_;
            return true;
        }
        if (!condition_.wait_for(lock, to_chrono(timeout), [this] { return count_ > 0; }))
            return false;
        --count_;
        return true;
    }

    bool try_wait() override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (count_ <= 0)
            return false;
        --count_;
        return true;
    }

    void post(std::int32_t count) override {
        if (count <= 0)
            return;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            count = std::min(count, maximum_ - count_);
            count_ += count;
        }
        if (count == 1)
            condition_.notify_one();
        else if (count > 1)
            condition_.notify_all();
    }

    void *native_handle() noexcept override {
        return &mutex_;
    }

  private:
    std::mutex mutex_;
    std::condition_variable condition_;
    std::int32_t count_{0};
    std::int32_t maximum_{1};
    bool valid_{false};
    SystemError error_;
};

// ---------------------------------------------------------------------------
// Event
// ---------------------------------------------------------------------------
class PortableEvent final : public IEvent {
  public:
    explicit PortableEvent(const EventOptions &options)
        : manual_reset_(options.manual_reset), signalled_(options.initial_state) {
    }

    void set() override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            signalled_ = true;
        }
        if (manual_reset_)
            condition_.notify_all();
        else
            condition_.notify_one();
    }

    void reset() override {
        std::lock_guard<std::mutex> lock(mutex_);
        signalled_ = false;
    }

    void wait() override {
        std::unique_lock<std::mutex> lock(mutex_);
        condition_.wait(lock, [this] { return signalled_; });
        if (!manual_reset_)
            signalled_ = false;
    }

    bool wait_for(Nanoseconds timeout) override {
        std::unique_lock<std::mutex> lock(mutex_);
        if (timeout < 0) {
            condition_.wait(lock, [this] { return signalled_; });
            if (!manual_reset_)
                signalled_ = false;
            return true;
        }
        if (!condition_.wait_for(lock, to_chrono(timeout), [this] { return signalled_; }))
            return false;
        if (!manual_reset_)
            signalled_ = false;
        return true;
    }

    bool is_signalled() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        return signalled_;
    }

    void *native_handle() noexcept override {
        return &mutex_;
    }

  private:
    mutable std::mutex mutex_;
    std::condition_variable condition_;
    bool manual_reset_{false};
    bool signalled_{false};
};

// ---------------------------------------------------------------------------
// Thread-local storage
// ---------------------------------------------------------------------------
#if !defined(SHINKOU_PLATFORM_WINDOWS)
class PortableThreadLocal final : public IThreadLocal {
  public:
    PortableThreadLocal() : key_(g_thread_local_next.fetch_add(1, std::memory_order_relaxed)) {
    }

    ~PortableThreadLocal() override {
        t_thread_local_values.erase(key_);
    }

    void *get() const override {
        const auto found = t_thread_local_values.find(key_);
        return found == t_thread_local_values.end() ? nullptr : found->second;
    }

    void set(void *value) override {
        if (value == nullptr)
            t_thread_local_values.erase(key_);
        else
            t_thread_local_values[key_] = value;
    }

    std::uintptr_t native_key() const noexcept override {
        return static_cast<std::uintptr_t>(key_);
    }

  private:
    std::uint32_t key_{0};
};
#endif

// ---------------------------------------------------------------------------
// Threads
// ---------------------------------------------------------------------------
class PortableThread final : public IThread {
  public:
    explicit PortableThread(ThreadFunction function)
        : id_(g_next_thread_id.fetch_add(1, std::memory_order_relaxed)) {
#if defined(SHINKOU_PORTABLE_WAIT_WIN32_THREAD)
        thread_ = std::thread([id = id_, function = std::move(function)] {
            t_portable_thread_id = id;
            function();
        });
#else
        std::promise<void> done;
        finished_ = done.get_future();
        thread_ = std::thread(
            [id = id_, done = std::move(done), function = std::move(function)]() mutable {
                t_portable_thread_id = id;
                function();
                done.set_value_at_thread_exit();
            });
#endif
    }

    ~PortableThread() override {
        if (thread_.joinable())
            thread_.detach();
    }

    std::uint64_t id() const noexcept override {
        return id_;
    }

    bool joinable() const noexcept override {
        return thread_.joinable();
    }

    void join() override {
        (void)join_for(kInfiniteTimeout);
    }

    bool join_for(Nanoseconds timeout) override {
        if (!thread_.joinable())
            return true;
        if (thread_.get_id() == std::this_thread::get_id())
            return false;
#if defined(SHINKOU_PORTABLE_WAIT_WIN32_THREAD)
        if (timeout >= 0 && WaitForSingleObject(thread_.native_handle(), win32_timeout(timeout)) !=
                                WAIT_OBJECT_0)
            return false;
#else
        if (timeout >= 0 && finished_.wait_for(to_chrono(timeout)) != std::future_status::ready)
            return false;
#endif
        thread_.join();
        return true;
    }

    void detach() override {
        if (thread_.joinable())
            thread_.detach();
    }

    bool set_priority(ThreadPriority) override {
        return false;
    }

    ThreadPriority priority() const override {
        return ThreadPriority::Normal;
    }

    bool set_affinity(std::uint64_t) override {
        return false;
    }

    std::uint64_t affinity() const override {
        return 0;
    }

    bool set_name(std::string_view) override {
        return false;
    }

    void *native_handle() noexcept override {
        return nullptr;
    }

  private:
#if !defined(SHINKOU_PORTABLE_WAIT_WIN32_THREAD)
    std::future<void> finished_;
#endif
    std::thread thread_;
    std::uint64_t id_{0};
};

// ---------------------------------------------------------------------------
// Factories
// ---------------------------------------------------------------------------
Result<std::unique_ptr<IMutex>> make_portable_mutex(const MutexOptions &options) {
    if (!options.name.empty())
        return make_error(ErrorCode::NotSupported, 0,
                          "named kernel mutexes are not available in the portable backend");
    return std::unique_ptr<IMutex>(std::make_unique<PortableMutex>(options.recursive));
}

Result<std::unique_ptr<IConditionVariable>> make_portable_condition_variable() {
    return std::unique_ptr<IConditionVariable>(std::make_unique<PortableConditionVariable>());
}

Result<std::unique_ptr<ISemaphore>> make_portable_semaphore(const SemaphoreOptions &options) {
    if (!options.name.empty())
        return make_error(ErrorCode::NotSupported, 0,
                          "named semaphores are not available in the portable backend");
    auto semaphore = std::make_unique<PortableSemaphore>(options);
    if (!semaphore->valid())
        return semaphore->error();
    return std::unique_ptr<ISemaphore>(std::move(semaphore));
}

Result<std::unique_ptr<IEvent>> make_portable_event(const EventOptions &options) {
    if (!options.name.empty())
        return make_error(ErrorCode::NotSupported, 0,
                          "named events are not available in the portable backend");
    return std::unique_ptr<IEvent>(std::make_unique<PortableEvent>(options));
}

Result<std::unique_ptr<IThreadLocal>> make_portable_thread_local() {
#if defined(SHINKOU_PLATFORM_WINDOWS)
    return make_windows_thread_local();
#else
    return std::unique_ptr<IThreadLocal>(std::make_unique<PortableThreadLocal>());
#endif
}

Result<std::unique_ptr<IThread>> make_portable_thread(const ThreadDesc &, ThreadFunction function) {
    if (!function)
        return make_error(ErrorCode::InvalidArgument, 0, "thread function is empty");
    try {
        return std::unique_ptr<IThread>(std::make_unique<PortableThread>(std::move(function)));
    } catch (const std::system_error &error) {
        return portable_error(error.code(), ErrorCode::SystemFailure, "std::thread");
    }
}

} // namespace shinkou::platform::detail
