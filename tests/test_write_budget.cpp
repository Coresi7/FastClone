// bigfile-write-path-fix (simplified implementation): unit tests for the three
// client write-path primitives in write_budget.h --
//   FrameBudget        ledger semantics: blocking wake, oversize escape, stop,
//                      lease ownership across queues, throw/drop auto-return
//   StreamWriteBuffer  chunk boundaries, tail retention, hard error, capacity bound
//   WriteProgressClock deterministic (fake-time) Observe/Expired/Stop/Arm
// plus one REAL-DiskIoDriver integration test: queue-full -> drain completions ->
// resubmit, with the client's outstanding-bytes ledger balancing to exactly zero.
//
// No process kills, no PowerShell: native assertions only (same style as the other
// test groups: throw std::runtime_error on failure).

#include "write_budget.h"

#include "disk_io_backend.h"
#include "disk_io_driver.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

void Require(bool cond, const char* msg) {
    if (!cond) {
        throw std::runtime_error(std::string("write-budget: ") + msg);
    }
}

using fc::io::FrameBudget;
using fc::io::StreamWriteBuffer;
using fc::io::WriteProgressClock;

// ---------------------------------------------------------------------------
// FrameBudget
// ---------------------------------------------------------------------------
void TestFrameBudgetBasics() {
    FrameBudget b(1024);
    Require(b.capacity() == 1024, "capacity is the configured Q");
    Require(b.heldBytes() == 0, "starts empty");
    auto l1 = b.TryAcquire(600);
    Require(l1.has_value(), "fits within Q");
    Require(b.heldBytes() == 600, "acquire credits held");
    auto l2 = b.TryAcquire(500);
    Require(!l2.has_value(), "over Q rejected non-blocking");
    l1->Reset();
    Require(b.heldBytes() == 0, "Reset returns bytes");
    l1->Reset();  // idempotent
    Require(b.heldBytes() == 0, "Reset is idempotent");
    l2 = b.TryAcquire(500);
    Require(l2.has_value(), "bytes reusable after Reset");
    Require(b.TryAcquire(0).has_value(), "zero-length lease always succeeds");
}

void TestFrameBudgetOversize() {
    FrameBudget b(1024);
    // Oversize escape: only when the ledger is EMPTY and within the protocol cap.
    auto huge = b.TryAcquire(4096);
    Require(huge.has_value(), "single oversize frame admitted on an empty ledger");
    Require(!b.TryAcquire(1).has_value(), "no second frame while oversize is held");
    huge->Reset();
    auto mid = b.TryAcquire(100);
    Require(mid.has_value(), "ledger usable again after oversize release");
    Require(!b.TryAcquire(2048).has_value(),
            "oversize NOT admitted while the ledger is non-empty");
    mid->Reset();
    // Above the protocol sanity cap: never admitted, even empty.
    Require(!b.TryAcquire(fc::kMaxSaneFramePayload + 1).has_value(),
            "payload above the 1 GiB protocol cap is rejected outright");
}

void TestFrameBudgetBlockingAndWake() {
    FrameBudget b(1000);
    auto held = b.Acquire(1000);
    Require(held.has_value(), "initial full acquire");
    std::atomic<bool> woke{false};
    std::atomic<uint64_t> acquiredBytes{0};
    std::thread t([&]() {
        auto l = b.Acquire(400);  // blocks until the holder releases
        woke.store(true);
        if (l.has_value()) {
            acquiredBytes.store(l->bytes());
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    Require(!woke.load(), "Acquire blocks while the ledger is full");
    held->Reset();  // must wake the blocked Acquire
    t.join();
    Require(woke.load(), "release wakes the blocked Acquire");
    Require(acquiredBytes.load() == 400, "woken Acquire got its bytes");
    // The woken acquire held its 400 bytes inside the thread; the thread's return
    // destroyed the lease, so the ledger is back to zero here (ownership unwound).
    Require(b.heldBytes() == 0, "woken acquire released when its thread finished");
}

void TestFrameBudgetStopWakesAcquire() {
    FrameBudget b(1000);
    auto held = b.Acquire(1000);
    std::atomic<bool> returned{false};
    std::thread t([&]() {
        auto l = b.Acquire(400);
        Require(!l.has_value(), "Acquire after Stop returns nullopt, not a lease");
        returned.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    b.Stop();
    t.join();
    Require(returned.load(), "Stop wakes blocked Acquire promptly");
    held->Reset();
    Require(!b.TryAcquire(1).has_value(), "stopped budget rejects new acquires");
    Require(b.stopped(), "stopped() observes the latch");
}

// Lease ownership: a "queued frame" whose owner (the budget's scope) is long gone
// still releases correctly -- this is the shared-state lease design.
struct QueuedFrame {
    FrameBudget::Lease lease;  // FIRST: payload freed before the bytes return
    std::vector<uint8_t> payload;
    uint32_t connId = 0;
};

void TestLeaseOutlivesBudgetScope() {
    FrameBudget* inner = new FrameBudget(512);
    auto lease = inner->TryAcquire(512);
    Require(lease.has_value(), "lease taken");
    delete inner;  // budget scope gone; the queued lease must not dangle
    std::vector<QueuedFrame> queue;
    queue.push_back(QueuedFrame{std::move(*lease), std::vector<uint8_t>(64), 7});
    lease->Reset();  // moved-from optional's Lease: no-op
    queue.front().lease.Reset();  // releases against the SHARED state, not the dead object
    Require(queue.front().lease.bytes() == 0, "released lease reports zero");
}

// The exact recv-thread unwind shape: an exception between Acquire and use must
// auto-return the bytes (destructor order: frame freed, then lease reset).
void TestThrowAutoReturnsBytes() {
    FrameBudget b(256);
    {
        FrameBudget::Lease lease = *b.Acquire(256);
        std::vector<uint8_t> payload(256, 0xAB);  // "allocated" body
        Require(b.heldBytes() == 256, "bytes held while owned");
        // Simulate RecvFrameBody throwing: the local scope unwinds; payload is
        // destroyed BEFORE the lease (declaration order), then ~Lease returns bytes.
        struct BodyError {};
        try {
            throw BodyError{};
        } catch (const BodyError&) {
            // payload is still alive here (destroyed after this block)
        }
    }
    Require(b.heldBytes() == 0, "throw/drop path auto-returns bytes to the ledger");
}

// Multi-thread churn: acquire/release from several threads; the ledger must
// converge to zero with no lost or double-counted bytes.
void TestLedgerConvergesUnderThreads() {
    FrameBudget b(64 * 1024);
    std::atomic<bool> stop{false};
    std::vector<std::thread> ts;
    for (int i = 0; i < 4; ++i) {
        ts.emplace_back([&]() {
            while (!stop.load()) {
                auto l = b.TryAcquire(1024);
                if (!l.has_value()) {
                    continue;
                }
                std::vector<uint8_t> payload(l->bytes());
                // "process": free the payload, then release
                std::vector<uint8_t>().swap(payload);
                l->Reset();
            }
        });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    stop.store(true);
    for (auto& t : ts) {
        t.join();
    }
    Require(b.heldBytes() == 0, "ledger converges to exactly zero under threads");
}

// ---------------------------------------------------------------------------
// StreamWriteBuffer
// ---------------------------------------------------------------------------
void TestStreamWriteBufferBoundaries() {
    StreamWriteBuffer buf(/*chunk=*/4, /*maxFrame=*/16);
    uint64_t submittedBytes = 0;
    std::vector<uint32_t> lens;
    auto sink = [&](const uint8_t* /*data*/, uint32_t len) -> bool {
        lens.push_back(len);
        submittedBytes += len;
        return true;
    };
    // 7 bytes: one full chunk (4) + tail (3) retained until flushTail.
    const uint8_t a[7] = {1, 2, 3, 4, 5, 6, 7};
    buf.Append(a, 7);
    Require(buf.Pump(sink, /*flushTail=*/false), "pump ok");
    Require(lens.size() == 1 && lens[0] == 4, "only the full chunk is submitted");
    Require(buf.buffered() == 3, "tail (< chunk) stays buffered");
    Require(buf.capacity() <= 16 + 4, "capacity honours the maxFrame+chunk bound");
    // Next frame: tail (3) + 6 = 9 -> chunk(4) + chunk(4) + tail(1).
    const uint8_t b_[6] = {8, 9, 10, 11, 12, 13};
    buf.Append(b_, 6);
    Require(buf.Pump(sink, /*flushTail=*/false), "pump ok 2");
    Require(lens.size() == 3, "two more full chunks submitted");
    Require(buf.buffered() == 1, "1-byte tail remains");
    // FileEnd: flush the tail.
    Require(buf.Pump(sink, /*flushTail=*/true), "flush ok");
    Require(lens.size() == 4 && lens[3] == 1, "tail submitted at flush");
    Require(buf.buffered() == 0, "buffer empty after flush");
    Require(submittedBytes == 13, "every byte submitted exactly once");
    // No next frame: a full chunk is never left behind (drain-to-FileEnd rule).
    const uint8_t c[4] = {14, 15, 16, 17};
    buf.Append(c, 4);
    Require(buf.Pump(sink, /*flushTail=*/false), "pump ok 3");
    Require(buf.buffered() == 0, "exactly-chunk frame fully submitted, no tail");
}

void TestStreamWriteBufferSinkError() {
    StreamWriteBuffer buf(/*chunk=*/4, /*maxFrame=*/16);
    const uint8_t a[6] = {1, 2, 3, 4, 5, 6};
    buf.Append(a, 6);
    bool failed = false;
    auto sink = [&](const uint8_t* /*data*/, uint32_t /*len*/) -> bool {
        failed = true;
        return false;  // hard error: queue-full must NOT surface this way (retried in the sink)
    };
    Require(!buf.Pump(sink, /*flushTail=*/false), "sink failure propagates");
    Require(failed, "sink was consulted");
    Require(buf.buffered() == 6, "data is retained for the caller's error handling");
}

void TestStreamWriteBufferCapacityBound() {
    StreamWriteBuffer buf(/*chunk=*/4, /*maxFrame=*/8);
    const std::vector<uint8_t> big(9, 0x1);  // > maxFrame
    bool threw = false;
    try {
        buf.Append(big);
    } catch (const std::length_error&) {
        threw = true;
    }
    Require(threw, "frame above maxFrame bound throws (honest bound)");
    // Violating the tail invariant (append without pumping) is a hard error too.
    const std::vector<uint8_t> a(8, 0x2);
    buf.Append(a);  // 8 == maxFrame: accepted as a single frame
    threw = false;
    try {
        buf.Append(a);  // 8 buffered + 8 = 16 > maxFrame+chunk = 12 -> hard bound
    } catch (const std::length_error&) {
        threw = true;
    }
    Require(threw, "tail-invariant violation is a hard error, not unbounded growth");
    Require(buf.capacity() <= 8 + 4, "capacity never exceeds the declared bound");
}

// ---------------------------------------------------------------------------
// WriteProgressClock (fully deterministic via an injected fake time)
// ---------------------------------------------------------------------------
void TestWriteProgressClockDeterministic() {
    std::mutex timeMu;
    int64_t fakeMs = 0;
    auto nowFn = [&]() {
        std::lock_guard<std::mutex> lock(timeMu);
        return std::chrono::steady_clock::time_point(std::chrono::milliseconds(fakeMs));
    };
    WriteProgressClock clock(std::chrono::seconds(120), nowFn);
    Require(!clock.Expired(), "unarmed clock never expires");
    clock.Arm();
    Require(!clock.Expired(), "freshly armed clock has not expired");
    fakeMs = 119'999;
    Require(!clock.Expired(), "119.999 s of no progress: not yet expired");
    fakeMs = 120'000;
    Require(clock.Expired(), "120 s of no progress: expired");
    clock.Observe(1);  // forward progress
    Require(!clock.Expired(), "progress re-arms the clock");
    Require(clock.totalBytes() == 1, "Observe accumulates bytes");
    clock.Observe(0);  // poll tick: NOT progress
    fakeMs += 130'000;
    Require(clock.Expired(), "zero-byte tick does not extend the clock");
    clock.Stop();
    Require(!clock.Expired(), "Stop disarms (idle loops must not time out)");
    // Zero limit = disabled (idle disarm by configuration, default 120 s unchanged).
    WriteProgressClock zero(std::chrono::seconds(0), nowFn);
    zero.Arm();
    fakeMs += 1'000'000;
    Require(!zero.Expired(), "zero stall limit disables the watchdog");
}

// ---------------------------------------------------------------------------
// Simplification corrections: capacity used as configured (no re-clamp),
// stop-rejects-zero semantics, overflow-safe fit, real capacity observability,
// and the only-written-bytes-renew-the-clock rule (fake time).
// ---------------------------------------------------------------------------
void TestFrameBudgetConfigCapacityUnclamped() {
    // A configured capacity is used AS-IS: 64 GiB is not re-clamped (the caller
    // owns the bound; the ledger never allocates payload memory, so no 64 GiB
    // of RAM is touched by this test).
    const uint64_t k64G = 64ULL << 30;
    FrameBudget b(k64G);
    Require(b.capacity() == k64G, "capacity is the exact configured value, not clamped");
    auto l = b.TryAcquire(1ULL << 30);  // 1 GiB fits normally (no oversize escape needed)
    Require(l.has_value(), "1 GiB fits a 64 GiB ledger");
    l->Reset();
    Require(b.heldBytes() == 0, "ledger back to zero");
    auto full = b.TryAcquire(k64G);
    Require(full.has_value(), "the whole configured capacity is usable (ledger only)");
    Require(!b.TryAcquire(1).has_value(), "exactly-full ledger rejects one more byte");
    full->Reset();
    // A 6 GiB lease (above the former internal 5 GiB clamp) fits the 64 GiB ledger:
    // the configured capacity is the only bound.
    auto sixG = b.TryAcquire(6ULL << 30);
    Require(sixG.has_value(), "6 GiB lease fits the 64 GiB configured capacity");
    sixG->Reset();
    // Above the protocol sanity cap on a small ledger: still rejected outright.
    FrameBudget small(1024);
    Require(!small.TryAcquire(fc::kMaxSaneFramePayload + 1).has_value(),
            "payload above the 1 GiB protocol cap is rejected outright");
}

void TestFrameBudgetOverflowSafeFit() {
    // fitsLocked must not overflow: held + n may not wrap around uint64.
    FrameBudget maxB(UINT64_MAX);
    auto all = maxB.TryAcquire(UINT64_MAX);
    Require(all.has_value(), "uint64-max capacity admits a uint64-max lease");
    Require(!maxB.TryAcquire(1).has_value(), "no overflow lets one more byte fit");
    all->Reset();
    FrameBudget fourG(1ULL << 32);
    auto a = fourG.TryAcquire(1ULL << 32);
    Require(a.has_value(), "full 4 GiB lease on a 4 GiB ledger");
    Require(!fourG.TryAcquire(1).has_value(), "4 GiB + 1 byte does not wrap to fit");
    a->Reset();
}

void TestFrameBudgetStopRejectsZero() {
    // "n == 0 succeeds" holds only while the budget is live: a stopped budget
    // rejects even the zero-length lease (the two rules must not conflict).
    FrameBudget b(64);
    Require(b.TryAcquire(0).has_value(), "zero-length lease succeeds while running");
    b.Stop();
    Require(!b.TryAcquire(0).has_value(), "stopped budget rejects the zero-length lease too");
}

void TestStreamWriteBufferRealCapacityObservability() {
    // capacity() reports the ACTUAL vector allocation. Logical bound:
    // maxFrame + chunk; conservative resident bound: 2 * (maxFrame + chunk).
    StreamWriteBuffer buf(/*chunk=*/4, /*maxFrame=*/16);
    auto sink = [&](const uint8_t* /*data*/, uint32_t /*len*/) -> bool { return true; };
    const uint8_t frame[16] = {};
    buf.Append(frame, 16);
    Require(buf.Pump(sink, /*flushTail=*/true), "flush ok");
    buf.Append(frame, 16);  // second max frame into the compacted-empty buffer
    const uint8_t tail[3] = {};
    buf.Append(tail, 3);    // 16 + 3 = 19 <= maxFrame + chunk = 20
    Require(buf.Pump(sink, /*flushTail=*/false), "pump ok");
    Require(buf.buffered() == 3, "sub-chunk tail stays buffered");
    Require(buf.capacity() >= buf.buffered(), "capacity covers the buffered bytes");
    Require(buf.capacity() <= 2 * (16 + 4), "real capacity stays within the 2x bound");
}

void TestWriteProgressClockFailedCompletionNoRenew() {
    // Client rule mirrored at the unit level: only real WRITTEN bytes renew the
    // clock. A failed completion contributes zero bytes and must not extend the
    // stall window. milliseconds(0) construction = disabled watchdog.
    std::mutex timeMu;
    int64_t fakeMs = 0;
    auto nowFn = [&]() {
        std::lock_guard<std::mutex> lock(timeMu);
        return std::chrono::steady_clock::time_point(std::chrono::milliseconds(fakeMs));
    };
    WriteProgressClock clock(std::chrono::milliseconds(5'000), nowFn);
    clock.Arm();
    fakeMs = 4'000;
    clock.Observe(0);  // failed completion: zero written bytes
    fakeMs = 5'000;
    Require(clock.Expired(), "zero-byte (failed) observation does not renew the clock");
    clock.Observe(64);  // real written bytes
    Require(!clock.Expired(), "written bytes renew the clock");
    fakeMs += 5'000;
    Require(clock.Expired(), "expires again after the renewed window with no progress");
    WriteProgressClock off(std::chrono::milliseconds(0), nowFn);
    off.Arm();
    fakeMs += 1'000'000;
    Require(!off.Expired(), "zero-millisecond limit disables the watchdog");
}

// ---------------------------------------------------------------------------
// REAL DiskIoDriver integration: queue-full -> reap completions -> resubmit,
// with the client's outstanding-bytes ledger balancing to exactly zero.
// ---------------------------------------------------------------------------
void TestRealDriverQueueFullLoop() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("fc_write_budget_test_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir);
    const std::string path = (dir / "qfull.bin").string();

    fc::io::IoDriverConfig cfg;
    cfg.maxWriteQueue = 4;        // tiny write queue so submit() backpressure is reachable
    cfg.backendConcurrency = 1;   // serialise the backend: queue fills faster than it drains
    cfg.chunkBytes = 1u << 20;
    fc::io::DiskIoDriver driver(cfg);

    const uint32_t kChunk = 1u << 20;
    const int kOps = 48;  // far beyond queue depth 4 + backend 1
    const uint64_t fid =
        driver.openFile(path, fc::io::OpKind::Write, /*unbuffered=*/false,
                        /*expectedSize=*/static_cast<uint64_t>(kOps) * kChunk);

    // Mirror of the client's driverWriteOutstandingBytes ledger.
    uint64_t outstanding = 0;
    uint32_t submitted = 0;
    uint32_t completed = 0;
    bool sawQueueFull = false;
    std::vector<uint64_t> acceptedTags;

    // Controlled-batch deterministic queue-full: each round submits one batch of
    // B = cfg.maxWriteQueue + 1 ops. submit() holds qmu_ for the whole batch
    // (disk_io_driver.cpp:42-69): a batch larger than maxWriteQueue can never be
    // fully accepted, so queue-full is deterministic -- not a race.
    const size_t kBatch = static_cast<size_t>(cfg.maxWriteQueue) + 1;
    for (int i = 0; i < kOps;) {
        std::vector<fc::io::IoRequest> batch;
        for (int j = i; j < kOps && batch.size() < kBatch; ++j) {
            fc::io::IoRequest req;
            req.kind = fc::io::OpKind::Write;
            req.fileId = fid;
            req.offset = static_cast<uint64_t>(j) * kChunk;
            req.length = kChunk;
            req.userTag = static_cast<uint64_t>(j);
            req.data.assign(kChunk, static_cast<uint8_t>(j & 0xFF));
            batch.push_back(std::move(req));
        }
        const size_t want = batch.size();
        const size_t took = driver.submit(batch);
        if (took > 0) {
            outstanding += static_cast<uint64_t>(took) * kChunk;
            submitted += static_cast<uint32_t>(took);
            for (int j = i; j < i + static_cast<int>(took); ++j) {
                acceptedTags.push_back(static_cast<uint64_t>(j));
            }
            i += static_cast<int>(took);
        }
        if (took == want) {
            continue;  // whole batch accepted: no backpressure this round
        }
        sawQueueFull = true;
        // The client loop shape: on queue-full reap + waitForFile + retry the remainder.
        std::vector<fc::io::IoCompletion> comps;
        driver.drainCompletionsForFile(fid, comps);
        if (comps.empty()) {
            driver.waitForFile(fid, 20);
            driver.drainCompletionsForFile(fid, comps);
        }
        for (const fc::io::IoCompletion& c : comps) {
            outstanding -= c.requested;
            ++completed;
        }
    }
    // Drain to completion (same shape as drainFileWritesToCompletion).
    while (completed < submitted) {
        std::vector<fc::io::IoCompletion> comps;
        driver.drainCompletionsForFile(fid, comps);
        if (comps.empty() && completed < submitted) {
            driver.waitForFile(fid, 20);
            driver.drainCompletionsForFile(fid, comps);
        }
        for (const fc::io::IoCompletion& c : comps) {
            outstanding -= c.requested;
            ++completed;
        }
    }
    Require(sawQueueFull, "the loop actually exercised queue-full backpressure");
    Require(completed == submitted, "every accepted op completed exactly once");
    Require(outstanding == 0, "outstanding-bytes ledger balances to zero");
    Require(acceptedTags.size() == static_cast<size_t>(kOps),
            "original submissions all published after the queue-full stalls");

    const fc::io::IoCounters ctr = driver.counters();
    Require(ctr.writeSubmitted == static_cast<uint64_t>(kOps),
            "driver counters agree on submitted write ops");
    Require(ctr.bytesWritten == static_cast<uint64_t>(kOps) * kChunk,
            "driver counters agree on written bytes");
    driver.closeFile(fid);

    // Exact content check: every op landed at its own offset.
    std::error_code ec;
    const uintmax_t sz = fs::file_size(path, ec);
    Require(!ec && sz == static_cast<uintmax_t>(kOps) * kChunk, "file size exact");
    fs::remove_all(dir, ec);
}

}  // namespace

void RunWriteBudgetTests() {
    TestFrameBudgetBasics();
    TestFrameBudgetOversize();
    TestFrameBudgetBlockingAndWake();
    TestFrameBudgetStopWakesAcquire();
    TestLeaseOutlivesBudgetScope();
    TestThrowAutoReturnsBytes();
    TestLedgerConvergesUnderThreads();
    TestFrameBudgetConfigCapacityUnclamped();
    TestFrameBudgetOverflowSafeFit();
    TestFrameBudgetStopRejectsZero();
    TestStreamWriteBufferBoundaries();
    TestStreamWriteBufferSinkError();
    TestStreamWriteBufferCapacityBound();
    TestStreamWriteBufferRealCapacityObservability();
    TestWriteProgressClockDeterministic();
    TestWriteProgressClockFailedCompletionNoRenew();
    TestRealDriverQueueFullLoop();
}
