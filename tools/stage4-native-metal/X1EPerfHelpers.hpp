// SPDX-License-Identifier: MIT
// Small host-testable helpers for NativeAdrenoMetalV2 user-space hot paths.
#ifndef X1E_PERF_HELPERS_HPP
#define X1E_PERF_HELPERS_HPP

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <iterator>
#include <list>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <string>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

// Bounded pool of persistent large-stack workers. MTLCompiler.framework requests
// (MSL -> AIR, request 13) and other codegen paths need a 16 MiB stack, and browsers
// / multi-threaded Metal clients can issue several pipeline compiles concurrently.
// This pool keeps up to maxWorkers large-stack threads alive (reclaiming idle workers
// after idleTimeoutMs so TLS codegen services and 16 MiB stacks are returned to the OS).
// Calls remain synchronous for the caller; nested calls from a pool worker and calls
// from a forked child run inline without deadlock.
class X1ELargeStackWorkerPool {
public:
    static constexpr uint64_t kDefaultIdleTimeoutMs = 60000ULL;

    explicit X1ELargeStackWorkerPool(size_t maxWorkers = 4u,
                                     size_t stackBytes = 16u << 20,
                                     uint64_t idleTimeoutMs = kDefaultIdleTimeoutMs)
        : maxWorkers_(maxWorkers ? maxWorkers : 1u),
          stackBytes_(stackBytes),
          idleTimeoutMs_(idleTimeoutMs),
          ownerPid_(::getpid()) {}

    ~X1ELargeStackWorkerPool() {
        if (ownerPid_ != ::getpid()) return; // threads do not survive fork
        std::vector<pthread_t> toJoin;
        {
            std::lock_guard<std::mutex> lk(mu_);
            stopping_ = true;
            toJoin.swap(threads_);
        }
        cv_.notify_all();
        for (pthread_t th : toJoin) (void)pthread_join(th, nullptr);
        // Wait for any idle-timed-out workers finishing their final detach/decrement
        // before destroying mu_/cv_/exitCv_.
        std::unique_lock<std::mutex> lk(mu_);
        exitCv_.wait(lk, [this] { return detachingThreads_ == 0u; });
    }

    X1ELargeStackWorkerPool(const X1ELargeStackWorkerPool &) = delete;
    X1ELargeStackWorkerPool &operator=(const X1ELargeStackWorkerPool &) = delete;

    bool is_worker_thread() const noexcept {
        return ownerPid_ == ::getpid() && tl_pool_ == this;
    }

    size_t worker_count() const {
        std::lock_guard<std::mutex> lk(mu_);
        return threads_.size();
    }

    // Runs fn(ctx) on one of the pool workers and waits for completion.
    void run_sync(void (*fn)(void *), void *ctx) {
        if (!fn) return;
        if (ownerPid_ != ::getpid() || tl_pool_ == this) {
            fn(ctx);
            return;
        }
        Job job;
        job.fn = fn;
        job.ctx = ctx;
        bool runInline = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (stopping_) {
                runInline = true;
            } else {
                queue_.push_back(&job);
                if (busyWorkers_ + queue_.size() > threads_.size() &&
                    threads_.size() < maxWorkers_) {
                    if (!spawn_worker_locked() && threads_.empty()) {
                        queue_.pop_back();
                        runInline = true;
                    }
                }
            }
        }
        if (runInline) {
            fn(ctx);
            return;
        }
        cv_.notify_one();
        std::unique_lock<std::mutex> lk(job.doneMu);
        job.doneCv.wait(lk, [&job] { return job.done; });
#if defined(__cpp_exceptions)
        if (job.ep) {
            std::rethrow_exception(job.ep);
        }
#endif
    }

private:
    struct Job {
        void (*fn)(void *) = nullptr;
        void *ctx = nullptr;
        std::mutex doneMu;
        std::condition_variable doneCv;
        bool done = false;
#if defined(__cpp_exceptions)
        std::exception_ptr ep = nullptr;
#endif
    };

    struct DoneGuard {
        X1ELargeStackWorkerPool *pool;
        Job *job;
        ~DoneGuard() {
            {
                std::lock_guard<std::mutex> lk(pool->mu_);
                --pool->busyWorkers_;
            }
            {
                std::lock_guard<std::mutex> lk(job->doneMu);
                job->done = true;
                // Notify while holding doneMu: the caller may destroy this stack-allocated
                // Job as soon as it observes done == true.
                job->doneCv.notify_one();
            }
        }
    };

    static void *thread_main(void *arg) {
        static_cast<X1ELargeStackWorkerPool *>(arg)->thread_loop();
        return nullptr;
    }

    bool spawn_worker_locked() {
        pthread_attr_t attr;
        if (pthread_attr_init(&attr) != 0) return false;
        pthread_t th{};
        const bool configured = (pthread_attr_setstacksize(&attr, stackBytes_) == 0);
        int rc = -1;
        if (configured) rc = pthread_create(&th, &attr, &X1ELargeStackWorkerPool::thread_main, this);
        pthread_attr_destroy(&attr);
        if (rc != 0) return false;
        threads_.push_back(th);
        return true;
    }

    void thread_loop() {
        tl_pool_ = this;
        bool timedOut = false;
        for (;;) {
            Job *job = nullptr;
            {
                std::unique_lock<std::mutex> lk(mu_);
                if (idleTimeoutMs_ > 0ULL) {
                    cv_.wait_for(lk, std::chrono::milliseconds(idleTimeoutMs_),
                                 [this] { return stopping_ || !queue_.empty(); });
                } else {
                    cv_.wait(lk, [this] { return stopping_ || !queue_.empty(); });
                }
                if (!queue_.empty()) {
                    job = queue_.front();
                    queue_.pop_front();
                    ++busyWorkers_;
                } else if (stopping_) {
                    break;
                } else if (idleTimeoutMs_ > 0ULL) {
                    // Idle timeout: remove self from threads_ under mu_ and detach so
                    // TLS destructors (e.g. MTLCodeGenServiceDestroy) run and the OS
                    // immediately reclaims the 16 MiB worker stack.
                    const pthread_t self = pthread_self();
                    for (auto it = threads_.begin(); it != threads_.end(); ++it) {
                        if (pthread_equal(*it, self) != 0) {
                            threads_.erase(it);
                            break;
                        }
                    }
                    ++detachingThreads_;
                    timedOut = true;
                    break;
                } else {
                    continue;
                }
            }
            {
                DoneGuard guard{this, job};
#if defined(__cpp_exceptions)
                try {
                    job->fn(job->ctx);
                } catch (...) {
                    job->ep = std::current_exception();
                }
#else
                job->fn(job->ctx);
#endif
            }
        }
        tl_pool_ = nullptr;
        if (timedOut) {
            (void)pthread_detach(pthread_self());
            std::lock_guard<std::mutex> lk(mu_);
            --detachingThreads_;
            if (detachingThreads_ == 0u) exitCv_.notify_all();
        }
    }

    size_t maxWorkers_;
    size_t stackBytes_;
    uint64_t idleTimeoutMs_;
    pid_t ownerPid_ = 0;
    std::vector<pthread_t> threads_;
    size_t busyWorkers_ = 0;
    size_t detachingThreads_ = 0;
    bool stopping_ = false;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::condition_variable exitCv_;
    std::deque<Job *> queue_;
    inline static thread_local const X1ELargeStackWorkerPool *tl_pool_ = nullptr;
};

// Thread-safe O(1) bounded LRU cache keyed by value (std::string), immune to
// pointer-identity bugs (e.g. freshly constructed NSString * keys) and safe with
// Objective-C ARC value types (evicted/replaced values are destroyed strictly
// outside the cache mutex so arbitrary -dealloc never runs under lock).
// Order invariant: lru_.front() is least-recently-used (evicted first),
// lru_.back() is most-recently-used (promoted on every hit/put).
template <typename Value>
class X1EBoundedLruCache {
public:
    X1EBoundedLruCache(size_t maxEntries, size_t maxTotalBytes, size_t maxSingleBytes)
        : maxEntries_(maxEntries ? maxEntries : 1u),
          maxTotalBytes_(maxTotalBytes),
          maxSingleBytes_(maxSingleBytes) {}

    X1EBoundedLruCache(const X1EBoundedLruCache &) = delete;
    X1EBoundedLruCache &operator=(const X1EBoundedLruCache &) = delete;

    bool get(const std::string &key, Value &out) {
        if (key.empty()) return false;
        Value hit{};
        bool found = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = index_.find(key);
            if (it != index_.end()) {
                lru_.splice(lru_.end(), lru_, it->second);
                hit = it->second->value;
                found = true;
            }
        }
        if (found) out = std::move(hit);
        return found;
    }

    void put(std::string key, Value value, size_t valueBytes) {
        if (key.empty() || valueBytes == 0u ||
            valueBytes > maxSingleBytes_ || valueBytes > maxTotalBytes_) {
            return;
        }
        std::vector<Value> toRelease;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = index_.find(key);
            if (it != index_.end()) {
                totalBytes_ -= it->second->bytes;
                toRelease.push_back(std::move(it->second->value));
                it->second->value = std::move(value);
                it->second->bytes = valueBytes;
                totalBytes_ += valueBytes;
                lru_.splice(lru_.end(), lru_, it->second);
            } else {
                lru_.push_back(Entry{std::move(key), std::move(value), valueBytes});
                auto lastIt = std::prev(lru_.end());
                index_.emplace(lastIt->key, lastIt);
                totalBytes_ += valueBytes;
            }
            while (lru_.size() > maxEntries_ || totalBytes_ > maxTotalBytes_) {
                auto victimIt = lru_.begin();
                totalBytes_ -= victimIt->bytes;
                index_.erase(victimIt->key);
                toRelease.push_back(std::move(victimIt->value));
                lru_.erase(victimIt);
            }
        }
        // `toRelease` is destroyed here, strictly outside `mu_`.
    }

    size_t clear() {
        std::vector<Value> toRelease;
        size_t removed = 0u;
        {
            std::lock_guard<std::mutex> lk(mu_);
            removed = lru_.size();
            toRelease.reserve(removed);
            for (auto &entry : lru_) {
                toRelease.push_back(std::move(entry.value));
            }
            lru_.clear();
            index_.clear();
            totalBytes_ = 0u;
        }
        // `toRelease` is destroyed here, strictly outside `mu_`.
        return removed;
    }

    // Memory-pressure eviction: on critical pressure, clear all entries; on warn,
    // evict oldest LRU entries until both entry count and total bytes are halved.
    // Destroyed values are always released strictly outside `mu_`.
    size_t trim_for_memory_pressure(bool critical) {
        if (critical) return clear();
        std::vector<Value> toRelease;
        size_t removed = 0u;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (lru_.empty()) return 0u;
            const size_t targetEntries = lru_.size() / 2u;
            const size_t targetBytes = totalBytes_ / 2u;
            while (!lru_.empty() && (lru_.size() > targetEntries || totalBytes_ > targetBytes)) {
                auto victimIt = lru_.begin();
                totalBytes_ -= victimIt->bytes;
                index_.erase(victimIt->key);
                toRelease.push_back(std::move(victimIt->value));
                lru_.erase(victimIt);
                ++removed;
            }
        }
        return removed;
    }

    size_t entry_count() const {
        std::lock_guard<std::mutex> lk(mu_);
        return index_.size();
    }

    size_t order_size() const {
        std::lock_guard<std::mutex> lk(mu_);
        return lru_.size();
    }

    size_t total_bytes() const {
        std::lock_guard<std::mutex> lk(mu_);
        return totalBytes_;
    }

    std::optional<std::string> lru_key() const {
        std::lock_guard<std::mutex> lk(mu_);
        if (lru_.empty()) return std::nullopt;
        return lru_.front().key;
    }

    std::optional<std::string> mru_key() const {
        std::lock_guard<std::mutex> lk(mu_);
        if (lru_.empty()) return std::nullopt;
        return lru_.back().key;
    }

private:
    struct Entry {
        std::string key;
        Value value;
        size_t bytes = 0u;
    };

    size_t maxEntries_;
    size_t maxTotalBytes_;
    size_t maxSingleBytes_;
    mutable std::mutex mu_;
    std::list<Entry> lru_;
    std::unordered_map<std::string, typename std::list<Entry>::iterator> index_;
    size_t totalBytes_ = 0u;
};

#endif  // X1E_PERF_HELPERS_HPP
