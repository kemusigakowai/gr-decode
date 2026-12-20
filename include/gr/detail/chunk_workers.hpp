#pragma once

#include <memory>
#include <utility>
#include <vector>
#if defined(GR_ENABLE_THREADS)
#include <condition_variable>
#include <exception>
#include <mutex>
#include <thread>
#endif

namespace gr::detail::storage {
// Each worker owns a single reusable input/output slot. Only the caller
// performs I/O and calls consumers, in submission order. A full ring applies
// backpressure before we allocate or read the next chunk.
template <class Job>
class OrderedChunks {
    struct Slot {
        Job job;
#if defined(GR_ENABLE_THREADS)
        std::mutex mutex;
        std::condition_variable changed;
        bool ready{false};
        bool stop{false};
        std::exception_ptr error;
        std::thread worker;

        void start() {
            worker = std::thread([this] {
                std::unique_lock<std::mutex> lock(mutex);
                for (;;) {
                    changed.wait(lock, [&] { return ready || stop; });
                    if (stop) return;
                    lock.unlock();
                    try {
                        job.run();
                    } catch (...) {
                        error = std::current_exception();
                    }
                    lock.lock();
                    ready = false;
                    changed.notify_one();
                }
            });
        }
        ~Slot() {
            if (!worker.joinable()) return;
            {
                std::lock_guard<std::mutex> lock(mutex);
                stop = true;
                changed.notify_one();
            }
            worker.join();
        }
#endif
        void submit() {
#if defined(GR_ENABLE_THREADS)
            if (worker.joinable()) {
                std::lock_guard<std::mutex> lock(mutex);
                ready = true;
                changed.notify_one();
                return;
            }
#endif
            job.run();
        }
        void wait() {
#if defined(GR_ENABLE_THREADS)
            if (worker.joinable()) {
                std::unique_lock<std::mutex> lock(mutex);
                changed.wait(lock, [&] { return !ready; });
                if (error) std::rethrow_exception(error);
            }
#endif
        }
    };
    std::vector<std::unique_ptr<Slot>> slots_;
    std::size_t in_{0};
    std::size_t out_{0};

public:
    explicit OrderedChunks(unsigned jobs) {
        if (jobs == 0) jobs = 1;
        for (unsigned i = 0; i < jobs; ++i) {
            slots_.push_back(std::make_unique<Slot>());
#if defined(GR_ENABLE_THREADS)
            if (jobs > 1) slots_.back()->start();
#endif
        }
    }
    template <class Consume>
    void pop(Consume consume) {
        auto& s = *slots_[out_ % slots_.size()];
        s.wait();
        consume(s.job);
        ++out_;
    }
    template <class Prepare, class Consume>
    void push(Prepare prepare, Consume consume) {
        if (in_ - out_ == slots_.size()) pop(consume);
        auto& s = *slots_[in_ % slots_.size()];
        prepare(s.job);
        s.submit();
        ++in_;
        if (slots_.size() == 1) pop(consume);
    }
    template <class Consume>
    void finish(Consume consume) {
        while (out_ != in_) pop(consume);
    }
};
} // namespace gr::detail::storage
