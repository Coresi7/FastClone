#pragma once
// Client receive/write-path primitives: FrameBudget (payload ledger),
// StreamWriteBuffer (chunked writer), WriteProgressClock (stall watchdog).

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

#include "protocol.h"  // kMaxSaneFramePayload (oversize escape cap)

namespace fc::io {

// FrameBudget: hard receive-side payload ledger (payload bytes only).
// Capacity is the configured value AS-IS (default 256 MiB; the caller owns
// the bound). One oversize frame is admitted only on an EMPTY ledger and
// only within kMaxSaneFramePayload (1 GiB).
class FrameBudget {
    struct State;
public:
    static constexpr uint64_t kDefaultCapacityBytes = 256ULL << 20;
    // Move-only owner of n budgeted bytes; shared State so a Lease outlives
    // the budget itself (queued frames release safely).
    class Lease {
    public:
        Lease() = default;
        Lease(Lease&& o) noexcept : st_(std::move(o.st_)), n_(std::exchange(o.n_, 0)) {}
        Lease& operator=(Lease&& o) noexcept {
            if (this != &o) {
                Reset();
                st_ = std::move(o.st_);
                n_ = std::exchange(o.n_, 0);
            }
            return *this;
        }
        ~Lease() { Reset(); }
        // Idempotent. Callers free the payload FIRST, then Reset.
        void Reset() noexcept {
            if (st_ != nullptr && n_ != 0) {
                {
                    std::lock_guard<std::mutex> lock(st_->mu);
                    st_->held = (st_->held >= n_) ? st_->held - n_ : 0;  // floor
                }
                st_->cv.notify_all();
            }
            st_.reset();
            n_ = 0;
        }
        uint64_t bytes() const noexcept { return n_; }
        explicit operator bool() const noexcept { return n_ != 0; }

    private:
        friend class FrameBudget;
        Lease(std::shared_ptr<State> st, uint64_t n) noexcept : st_(std::move(st)), n_(n) {}
        std::shared_ptr<State> st_;
        uint64_t n_ = 0;
    };
    explicit FrameBudget(uint64_t capacityBytes = kDefaultCapacityBytes)
        : capacity_(capacityBytes), st_(std::make_shared<State>()) {}
    // Non-blocking; nullopt when stopped, over capacity, or above the
    // escape. n == 0 succeeds unless stopped.
    std::optional<Lease> TryAcquire(uint64_t n) {
        std::lock_guard<std::mutex> lock(st_->mu);
        if (!fitsLocked(n)) {
            return std::nullopt;
        }
        st_->held += n;
        return Lease(st_, n);
    }
    // Blocking; wakes on release or Stop(). nullopt ONLY on stop.
    std::optional<Lease> Acquire(uint64_t n) {
        std::unique_lock<std::mutex> lock(st_->mu);
        while (!fitsLocked(n)) {
            if (st_->stopped) {
                return std::nullopt;
            }
            st_->cv.wait(lock);
        }
        st_->held += n;
        return Lease(st_, n);
    }
    void Stop() {  // latch + wake every blocked Acquire
        {
            std::lock_guard<std::mutex> lock(st_->mu);
            st_->stopped = true;
        }
        st_->cv.notify_all();
    }
    bool stopped() const {
        std::lock_guard<std::mutex> lock(st_->mu);
        return st_->stopped;
    }
    uint64_t heldBytes() const {
        std::lock_guard<std::mutex> lock(st_->mu);
        return st_->held;
    }
    uint64_t capacity() const noexcept { return capacity_; }

private:
    struct State {
        mutable std::mutex mu;
        std::condition_variable cv;
        uint64_t held = 0;
        bool stopped = false;
    };
    // Overflow-safe: the subtraction form cannot wrap, so a full ledger
    // never "fits" one more byte near uint64 max.
    bool fitsLocked(uint64_t n) const {
        if (st_->stopped) {
            return false;
        }
        if (n == 0) {
            return true;  // zero-length frame, fine while running
        }
        if (st_->held <= capacity_ && n <= capacity_ - st_->held) {
            return true;
        }
        return st_->held == 0 && n <= kMaxSaneFramePayload;  // oversize escape
    }
    uint64_t capacity_;
    std::shared_ptr<State> st_;
};

// StreamWriteBuffer: one vector + [pos, end) cursor for one in-flight file.
// Post-Pump tail < chunkBytes (compacted); Append needs that invariant, so
// the LOGICAL bound maxFrameBytes + chunkBytes is a hard throw. Growth is
// exact-fit; capacity() is the ACTUAL vector allocation (conservative
// resident bound 2 * (maxFrameBytes + chunkBytes)). sink false = hard error.
class StreamWriteBuffer {
public:
    using ChunkSink = std::function<bool(const uint8_t* data, uint32_t len)>;
    StreamWriteBuffer() = default;
    StreamWriteBuffer(uint32_t chunkBytes, size_t maxFrameBytes)
        : chunkBytes_(chunkBytes ? chunkBytes : (1u << 20)), maxFrameBytes_(maxFrameBytes) {}
    void Append(const uint8_t* data, size_t len) {
        if (len > maxFrameBytes_) {
            throw std::length_error("StreamWriteBuffer: frame exceeds max frame bound");
        }
        if (end_ + len > buf_.size()) {
            Compact();
            if (end_ + len > buf_.size()) {
                const size_t bound = maxFrameBytes_ + chunkBytes_;
                if (end_ + len > bound) {
                    // Only reachable by appending without pumping.
                    throw std::length_error("StreamWriteBuffer: tail invariant violated");
                }
                if (buf_.capacity() < end_ + len) {
                    buf_.reserve(end_ + len);  // exact-fit growth
                }
                buf_.resize(end_ + len);
            }
        }
        std::memcpy(buf_.data() + end_, data, len);
        end_ += len;
    }
    void Append(const std::vector<uint8_t>& payload) { Append(payload.data(), payload.size()); }
    // Submit full chunks (and the tail when flushTail) to sink; pos_
    // advances only on acceptance.
    bool Pump(const ChunkSink& sink, bool flushTail) {
        while ((end_ - pos_) >= chunkBytes_) {
            if (!sink(buf_.data() + pos_, chunkBytes_)) {
                return false;
            }
            pos_ += chunkBytes_;
        }
        if (flushTail && end_ > pos_) {
            const uint32_t len = static_cast<uint32_t>(end_ - pos_);
            if (!sink(buf_.data() + pos_, len)) {
                return false;
            }
            pos_ = end_;
        }
        Compact();
        return true;
    }
    size_t buffered() const noexcept { return end_ - pos_; }
    size_t capacity() const noexcept { return buf_.capacity(); }  // actual allocation
    void Clear() noexcept { pos_ = 0; end_ = 0; }

private:
    void Compact() noexcept {
        if (pos_ == end_) {
            pos_ = end_ = 0;
        } else if (pos_ != 0) {
            std::memmove(buf_.data(), buf_.data() + pos_, end_ - pos_);
            end_ -= pos_;
            pos_ = 0;
        }
    }
    std::vector<uint8_t> buf_;
    size_t pos_ = 0;
    size_t end_ = 0;
    uint32_t chunkBytes_ = 1u << 20;
    size_t maxFrameBytes_ = 0;
};

// WriteProgressClock: stall watchdog for the driver wait loops. Observe()
// counts only real progress (WRITTEN bytes from Ok completions; an accepted
// submission is not progress); Expired() flips true after stallLimit with
// zero progress. Zero limit or Stop() disarms. Default 120 s; the client
// constructs it from g_idleTimeoutMs (env default 120 s, 0 disables).
class WriteProgressClock {
public:
    using NowFn = std::function<std::chrono::steady_clock::time_point()>;
    explicit WriteProgressClock(std::chrono::steady_clock::duration stallLimit =
                                    std::chrono::seconds(120),
                                NowFn now = NowFn())
        : stallLimit_(stallLimit), now_(std::move(now)) {}
    void Observe(uint64_t progressBytes) {  // 0 = poll tick, not progress
        if (progressBytes == 0) {
            return;
        }
        totalBytes_ += progressBytes;
        lastProgressAt_ = now();
        armed_ = true;
    }
    void Arm() {  // start of a wait episode (no bytes counted)
        armed_ = true;
        lastProgressAt_ = now();
    }
    bool Expired() const {
        if (!armed_ || stallLimit_.count() == 0) {
            return false;
        }
        return (now() - lastProgressAt_) >= stallLimit_;
    }
    void Stop() noexcept { armed_ = false; }  // idle: disarmed
    bool armed() const noexcept { return armed_; }
    uint64_t totalBytes() const noexcept { return totalBytes_; }

private:
    std::chrono::steady_clock::time_point now() const {
        return now_ ? now_() : std::chrono::steady_clock::now();
    }
    std::chrono::steady_clock::duration stallLimit_;
    NowFn now_;
    std::chrono::steady_clock::time_point lastProgressAt_{};
    uint64_t totalBytes_ = 0;
    bool armed_ = false;
};

}  // namespace fc::io
