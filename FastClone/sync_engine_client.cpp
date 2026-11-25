#include "sync_engine_internal.h"

#include "compare_phase.h"
#include "compare_pipeline.h"
#include "extra_scan.h"     // unify-probe-extra-shared: shared extra enumeration + SelfExcludeUnderRoot
#include "local_probe.h"    // unify-probe-extra-shared: shared probe + DirProbeCache
#include "task_queue_shutdown.h"  // ci-once-multi-test-budget 59 §3.1: locked stop/cap writes
#include "write_path_accounting.h"
#include "write_budget.h"  // bigfile-write-path-fix: FrameBudget / StreamWriteBuffer / WriteProgressClock

#include <shared_mutex>

namespace fs = std::filesystem;

namespace fc {

using namespace detail;

namespace {

// Schedule the next reconnect attempt after a transient failure (session drop or
// server-not-ready connect/handshake). Returns the process exit code when the
// caller must terminate; std::nullopt means backoff completed and the outer session
// loop should continue (retry ConnectTo).
//
// The reconnect budget is a per-(re)connection attempt COUNT only: reconnectAttemptsUsed
// is reset to 0 every time a session is successfully established (see the reset just
// before `ClientConnection& primary = *pool[0]`), so each network drop independently
// gets up to reconnectRetries attempts. There is deliberately NO time-window limit: a
// long-lived healthy session that drops after >30min of transfer still retries its full
// budget instead of being abandoned by an elapsed-time cap (the legacy 30-minute
// reconnect-window was removed).
std::optional<int> ScheduleClientReconnectOrExit(const std::string& reason,
                                                  uint32_t reconnectRetries,
                                                  uint32_t& reconnectAttemptsUsed,
                                                  int exitWhenDisabled) {
    if (IsFatalClientDisconnectReason(reason)) {
        std::cerr << "[reconnect] fatal error, not retrying: \"" << reason << "\"" << std::endl;
        return kExitUsage;
    }
    if (reconnectRetries == 0) {
        return exitWhenDisabled;
    }
    if (reconnectAttemptsUsed >= reconnectRetries) {
        std::cerr << "[reconnect] budget exhausted attempts=" << reconnectAttemptsUsed
                  << "/" << reconnectRetries << " reason=\"" << reason << "\"" << std::endl;
        return kExitReconnectExhausted;
    }
    ++reconnectAttemptsUsed;
    const uint32_t backoffShift = std::min<uint32_t>(reconnectAttemptsUsed - 1, 5u);
    const uint32_t backoffSec = std::min<uint32_t>(30u, 1u << backoffShift);
    std::cerr << "[reconnect] attempt=" << reconnectAttemptsUsed << " reason=\"" << reason
              << "\" backoff_s=" << backoffSec << std::endl;
    std::this_thread::sleep_for(std::chrono::seconds(backoffSec));
    return std::nullopt;
}

// --- Task ci-integration-test-timeout: phase markers + heartbeat (design section 3.8) ---

// Phase markers. Diagnostic-only: they write to stderr and never affect control flow, exit
// codes or the wire protocol (NFR-02/NFR-04). The t_ms base is shared by BOTH overloads
// (function-local static singleton) so timestamps stay comparable across all markers.
const std::chrono::steady_clock::time_point& PhaseClockBase() {
    static const auto t0 = std::chrono::steady_clock::now();
    return t0;
}

void EmitPhase(const char* tag) {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - PhaseClockBase()).count();
    std::cerr << "[phase] tag=" << tag << " t_ms=" << ms << std::endl;
}

// Detail-carrying overload (design section 3.8.3 lists markers like "connect_ok rtt_ms=" /
// "aux_end n=" / "exit code=N" that need a value appended; the plain-const-char* signature
// cannot carry it, so this overload is the minimal faithful carrier).
void EmitPhase(const char* tag, const std::string& detail) {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - PhaseClockBase()).count();
    std::cerr << "[phase] tag=" << tag << " " << detail << " t_ms=" << ms << std::endl;
}

// v2 (R-04 / gate H-9): RAII heartbeat. Owns BOTH the thread and the state shared with it,
// so nothing is captured by reference from a stack frame that can go away. Stop() is
// idempotent and runs from the destructor, which makes ALL of RunClient's return paths
// (:687 catch, :4803 reconnect-exhausted, :4907 normal) safe -- a bare local std::thread
// would be destroyed while still joinable on the first two and std::terminate() the process.
// Output: stderr ONLY (goes to the .err redirect, never the assertion-side .out), default
// every 5s, FASTCLONE_HB_INTERVAL_MS overrides (milliseconds), 0 = fully disabled (no thread).
class HeartbeatThread {
public:
    explicit HeartbeatThread(int intervalMs) : intervalMs_(intervalMs) {
        if (intervalMs_ <= 0) { return; }   // disabled via FASTCLONE_HB_INTERVAL_MS=0
        t_ = std::thread([this] { Loop(); });
    }
    ~HeartbeatThread() { Stop(); }

    void SetStage(const char* stage) {      // callers pass string literals (static storage);
                                            // main thread only (gate H-7)
        std::lock_guard<std::mutex> g(mu_);
        stage_ = stage;
    }
    void Stop() {                           // idempotent
        if (!t_.joinable()) { return; }
        { std::lock_guard<std::mutex> g(mu_); stop_ = true; }
        cv_.notify_all();
        t_.join();                          // bounded: Loop() wakes at most every 100ms
    }
    HeartbeatThread(const HeartbeatThread&) = delete;
    HeartbeatThread& operator=(const HeartbeatThread&) = delete;

private:
    void Loop() {
        std::unique_lock<std::mutex> g(mu_);
        const auto t0 = std::chrono::steady_clock::now();
        auto nextEmit = t0;
        for (;;) {
            // 100ms slices: keeps Stop()/join latency <=100ms so the normal exit path (:4907)
            // does not pay up to one full interval per client invocation (10x5s = +50s).
            cv_.wait_for(g, std::chrono::milliseconds(100), [this] { return stop_; });
            if (stop_) { return; }
            const auto now = std::chrono::steady_clock::now();
            if (now < nextEmit) { continue; }
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - t0).count();
            // stderr ONLY: stdout (.out) is what the assertion side greps; stderr goes to .err.
            std::cerr << "[hb] t_ms=" << ms << " stage=" << stage_ << std::endl;
            nextEmit = now + std::chrono::milliseconds(intervalMs_);
        }
    }

    int intervalMs_ = 0;
    std::thread t_;
    std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
    const char* stage_ = "init";
};

struct ClientHashTask {
    std::string relPath;
    fs::path absPath;
};

enum class CompareAction {
    Skip,
    TransferNow,
    FallbackHash
};

// fastcheck pure refactor: comparison decisions all go through the shared compare_phase::DecideCompare (Fast mode);
// the mtime tolerance / normalization / legacy raw-value fallback logic has been migrated verbatim into compare_phase,
// and the Fast branch truth table is byte-level equivalent to the old implementation. Here we only map CompareOutcome
// back to the client's existing CompareAction: Missing/Diff->TransferNow, Same->Skip, needHash->FallbackHash.
// Map a CompareOutcome to the client's CompareAction. This is the ONE outcome->action truth table:
// both the legacy DecideCompareAction entry point and the ComparePipeline drain path (fastcheck-
// compare-pipeline FR-06) go through here, so the mapping stays byte-level identical (AC-05/AC-24).
CompareAction CompareActionFromOutcome(const CompareOutcome& outcome) {
    if (outcome.needHash) {
        return CompareAction::FallbackHash;
    }
    switch (outcome.category) {
        case CompareCategory::Missing:
        case CompareCategory::Diff:
            return CompareAction::TransferNow;
        case CompareCategory::Same:
        default:
            return CompareAction::Skip;
    }
}

CompareAction DecideCompareAction(const std::optional<FileEntry>& localFile, const FileEntry& remoteFile) {
    return CompareActionFromOutcome(DecideCompare(CompareMode::Fast, localFile, remoteFile));
}

struct RemoveLocalExtrasResult {
    size_t deletedFiles = 0;
    size_t failedOps = 0;
};

// Parallel reconciliation + delete (unify-probe-extra-shared FR-06: the enumeration phase
// is now the shared fc::CollectExtraFilesAndDirs walk, one implementation for both this
// side and FastCheck; the delete/action layer stays here). Deletion is pure metadata I/O
// -- unlinking hits the same MFT-latency wall single-threaded -- so the delete fan-out is
// kept. The two-phase invariant is preserved structurally (I-7): the shared walk returns
// its results BY VALUE, so by the time we delete anything below, the whole tree has been
// enumerated and every find handle is closed (never delete while a directory handle is
// open - modifying a directory mid-enumeration is undefined on both NTFS and POSIX).
// remoteFiles/remoteDirs are immutable here (post-ManifestEnd), so the shared walk's
// membership lookups are lock-free concurrent reads. Extra directories are removed
// deepest-first at the very end (serial: directory count is tiny next to files, and
// deepest-first has an inherent ordering dependency).
RemoveLocalExtrasResult RemoveLocalExtras(const fs::path& root,
                                          const std::unordered_set<std::string>& remoteDirs,
                                          const std::unordered_map<std::string, FileEntry>& remoteFiles,
                                          const std::optional<fs::path>& exclude,
                                          std::unordered_set<std::string>& existingLocalDirs) {
    RemoveLocalExtrasResult result;
    std::atomic<uint64_t> deletedFiles{0};
    std::atomic<uint64_t> failedOps{0};

    // Phase 1: shared parallel scan (extra_scan.cpp) - exclude injected by the caller,
    // dir info collected (FastClone form). The same (tree, remote set, exclude) triple
    // FastCheck scans => the same extraFiles answer (FR-09).
    const fc::ExtraScanOptions scanOptions{exclude, /*collectDirs=*/true};
    fc::ExtraScanResult scan = fc::CollectExtraFilesAndDirs(root, remoteFiles, remoteDirs, scanOptions);

    // Phase 2: delete the extra files now that the enumeration is fully closed. The
    // deleted/failed accounting is unchanged: remove() success -> deleted, error_code
    // set -> failed.
    const size_t fileCount = scan.extraFiles.size();
    if (fileCount > 0) {
        const unsigned deleteWorkers =
            std::min<unsigned>(ResolveDirWalkWorkerCount(), static_cast<unsigned>(fileCount));
        std::atomic<size_t> nextFile{0};
        auto deleteWorker = [&]() {
            size_t i = nextFile.fetch_add(1, std::memory_order_relaxed);
            while (i < fileCount) {
                std::error_code ec;
                if (fs::remove(JoinRel(root, scan.extraFiles[i]), ec)) {
                    deletedFiles.fetch_add(1, std::memory_order_relaxed);
                } else if (ec) {
                    failedOps.fetch_add(1, std::memory_order_relaxed);
                }
                i = nextFile.fetch_add(1, std::memory_order_relaxed);
            }
        };
        if (deleteWorkers <= 1) {
            deleteWorker();
        } else {
            std::vector<std::thread> deletePool;
            deletePool.reserve(deleteWorkers);
            for (unsigned t = 0; t < deleteWorkers; ++t) {
                deletePool.emplace_back(deleteWorker);
            }
            for (std::thread& t : deletePool) {
                t.join();
            }
        }
    }

    // Hand back the set of directories that already exist locally so the caller can
    // skip create_directories() for them (on a re-sync that is all of them, and those
    // calls are pure wasted, filter-driver-intercepted metadata I/O).
    existingLocalDirs.insert(std::make_move_iterator(scan.localDirs.begin()),
                             std::make_move_iterator(scan.localDirs.end()));

    // Extra directories: remove deepest-first.
    std::sort(scan.extraDirs.begin(), scan.extraDirs.end(), [](const std::string& a, const std::string& b) {
        return a.size() > b.size();
    });
    for (const std::string& dir : scan.extraDirs) {
        std::error_code ec;
        fs::remove(JoinRel(root, dir), ec);
        if (ec) {
            failedOps.fetch_add(1, std::memory_order_relaxed);
        }
    }
    result.deletedFiles = static_cast<size_t>(deletedFiles.load());
    result.failedOps = static_cast<size_t>(failedOps.load());
    return result;
}

// OS-level durability flush (FR-22 / NFR-05). ofstream::flush only empties the C++ stream
// buffer; FlushFileBuffers / fsync ensures reconstructed bytes reach stable storage before
// the mandatory XXH3 verify and atomic rename.
bool SyncFileToDisk(const fs::path& path) {
#ifdef _WIN32
    // FlushFileBuffers requires a handle opened with GENERIC_WRITE (MSDN); read-only open fails.
    HANDLE handle = CreateFileW(path.wstring().c_str(), GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    const BOOL ok = FlushFileBuffers(handle);
    CloseHandle(handle);
    return ok != 0;
#else
    // fsync must be on a writable fd: macOS (and some Linux filesystems) reject fsync on an
    // O_RDONLY descriptor (EBADF/EINVAL), which would falsely fail the delta durability flush
    // and force an unnecessary full-transfer fallback. We own this freshly-written temp file,
    // so O_RDWR always succeeds; mirrors the Windows GENERIC_WRITE requirement above.
    const int fd = open(path.c_str(), O_RDWR);
    if (fd < 0) {
        return false;
    }
    const bool ok = (fsync(fd) == 0);
    close(fd);
    return ok;
#endif
}

// One client-side transport connection in the multipath pool (design section 4.2). connId 0 is
// the primary link. Non-copyable/non-movable (atomics + thread); held via unique_ptr.
struct ClientConnection {
    uint32_t connId = 0;
    SocketHandle socket;
    std::string localBind;            // source IP / iface bound (diagnostics)
    std::string serverAddr;           // "host:port" of the peer
    bool isPrimary = false;
    uint32_t nextStreamId = 1;        // per-connection streamId space (main-loop only)
    std::atomic<bool> healthy{true};
    std::string downReason;          // recvThread failure cause (set once on failure)
    size_t inFlight = 0;             // active streams on this connection (main-loop only)
    bool drained = false;            // failover requeue already performed
    std::thread recvThread;
};

// A connection successfully established + joined to the session, returned by the
// auxiliary-connection establishment helper for the caller to wrap into the pool.
struct EstablishedLink {
    SocketHandle socket;
    std::string localBind;
    std::string serverAddr;
};

// Heuristic: a textual local endpoint is a source IP if it looks like a numeric address
// (contains '.' for IPv4 or ':' for IPv6); otherwise it is an interface name (design section 6.5).
ConnectBinding BindingFromLocal(const std::string& local) {
    ConnectBinding binding;
    if (local.empty()) {
        return binding;
    }
    if (local.find('.') != std::string::npos || local.find(':') != std::string::npos) {
        binding.localAddr = local;
    } else {
        binding.ifaceName = local;
    }
    return binding;
}

// Establish the auxiliary (non-primary) connections of the pool and JOIN them to the
// session (design section 6, FR-005/007/008/009). Best-effort: a failed lane is skipped, never
// fatal (FR-016 / NFR-002). The primary lane (already connected) is excluded via
// primaryServerKey. Explicit --link pins bypass automatic selection (FR-008 / AC-005).
std::vector<EstablishedLink> EstablishAuxiliaryConnections(const CliOptions& options,
                                                           const std::string& sessionId,
                                                           const std::string& primaryServerKey,
                                                           const std::string& primaryLocal,
                                                           const std::string& primaryActualLocal,
                                                           const AuthOkInfo& authInfo,
                                                           bool debugEnabled,
                                                           long* outProbeMinRttMs = nullptr) {
    std::vector<EstablishedLink> links;
    const size_t maxAux = (options.maxConnections > 0) ? (options.maxConnections - 1) : 0;
    if (maxAux == 0) {
        return links;
    }

    struct Plan {
        std::string local;
        std::string host;
        uint16_t port = 0;
    };
    std::vector<Plan> plans;

    // NIC lookup table for debug logging: ip -> LocalAddress (friendlyName, ifaceKey).
    // Populated lazily only when debug output is enabled.
    std::unordered_map<std::string, LocalAddress> nicLookup;
    if (debugEnabled) {
        for (const LocalAddress& c : EnumerateLocalCandidates()) {
            nicLookup.emplace(c.ip, c);
        }
    }

    if (!options.linkPins.empty()) {
        // Explicit mode: pins[0] is the primary (already up); the rest are auxiliaries.
        for (size_t i = 1; i < options.linkPins.size(); ++i) {
            plans.push_back(Plan{options.linkPins[i].local, options.linkPins[i].server,
                                 options.linkPins[i].port});
        }
    } else {
        // Automatic mode: server endpoint set = CLI servers + server-advertised addrs.
        // CLI endpoints have no NIC group (unknown); advertised endpoints carry the server's
        // physical-NIC group as "g<n>". When an advertised endpoint matches a CLI entry
        // (e.g. --server 30.29.53.25 == the primary), backfill the real group onto it so the
        // primary lane's server endpoint resolves to its true NIC for dedup (L-r6-01 / section 7.1).
        std::vector<ServerEndpoint> serverEndpoints;
        std::unordered_map<std::string, size_t> serverIndex;  // "host:port" -> index
        auto addServer = [&](const std::string& host, uint16_t port, const std::string& nicGroup) {
            const std::string key = host + ":" + std::to_string(port);
            auto it = serverIndex.find(key);
            if (it == serverIndex.end()) {
                serverIndex.emplace(key, serverEndpoints.size());
                serverEndpoints.push_back(ServerEndpoint{host, port, nicGroup});
            } else if (!nicGroup.empty() && serverEndpoints[it->second].nicGroup.empty()) {
                serverEndpoints[it->second].nicGroup = nicGroup;
            }
        };
        for (const auto& ep : options.servers) {
            addServer(ep.first, ep.second, std::string());
        }
        for (const AdvertisedEndpoint& adv : authInfo.serverAddrs) {
            const auto hp = SplitServerKey(adv.endpoint, options.port);
            addServer(hp.first, hp.second, "g" + std::to_string(adv.nicGroup));
        }
        // Use probe-filtered candidates: deprecated and temporary/privacy IPv6 are
        // excluded, and at most one stable address per (NIC, family) is kept, reducing
        // the probe count from ~60 to a small constant on machines with many deprecated
        // or privacy-extension IPv6 addresses.
        std::vector<LocalAddress> localCands = EnumerateProbeCandidates();
        // Only probe when there is genuine topology to exploit; otherwise stay single-link
        // (degenerate == FC5 behavior, FR-020-adjacent).
        if (serverEndpoints.size() > 1 || localCands.size() > 1) {
            const ReachabilityMatrix matrix = ProbeReachability(localCands, serverEndpoints);
            // Secondary RTT source (design section 3.1 / D-01): the minimum reachable connect RTT in
            // the probe matrix is a single-round-trip estimate that refines the primary lane's
            // connect timing. Single-NIC single-server WAN never probes, so this stays unset
            // and the connect-measured RTT is the sole source.
            if (outProbeMinRttMs != nullptr) {
                long probeMin = -1;
                for (const auto& row : matrix.cells) {
                    for (const ReachabilityCell& cell : row) {
                        if (cell.reachable && cell.rttMs >= 0 &&
                            (probeMin < 0 || cell.rttMs < probeMin)) {
                            probeMin = cell.rttMs;
                        }
                    }
                }
                if (probeMin >= 0) {
                    *outProbeMinRttMs = probeMin;
                }
            }
            // Seed the heuristic with the primary's REAL source IP (resolved via
            // getsockname when it used the OS default route), mapped to its physical NIC,
            // plus its server endpoint, so the primary participates in same-NIC + same-side
            // dedup and auxiliaries cannot open a second connection on the primary's NIC
            // (FR-009 / review B-01).
            const std::string primaryDedupLocal =
                !primaryActualLocal.empty() ? primaryActualLocal : primaryLocal;
            const std::string primaryIface = InterfaceKeyForLocalAddress(primaryDedupLocal);
            // Fall back to the IP literal as the seed key when the primary's source IP is
            // not on an enumerable NIC (still blocks the server endpoint via primaryServerKey).
            const std::string primaryDedupIface =
                !primaryIface.empty() ? primaryIface : primaryDedupLocal;
            const std::vector<LinkPlan> auto_ =
                SelectAutoLinks(matrix, options.maxConnections, primaryDedupIface, primaryServerKey);
            for (const LinkPlan& lp : auto_) {
                plans.push_back(Plan{lp.localAddr, lp.serverHost, lp.serverPort});
            }
        }
    }

    std::set<std::string> establishedKeys;
    establishedKeys.insert(primaryLocal + "=>" + primaryServerKey);
    if (!primaryActualLocal.empty()) {
        establishedKeys.insert(primaryActualLocal + "=>" + primaryServerKey);
    }
    for (const Plan& plan : plans) {
        if (links.size() >= maxAux) {
            break;
        }
        const std::string serverKey = plan.host + ":" + std::to_string(plan.port);
        const std::string laneKey = plan.local + "=>" + serverKey;
        if (!establishedKeys.insert(laneKey).second) {
            continue;  // duplicate lane (incl. the primary) -> skip
        }
        try {
            SocketHandle aux = ConnectTo(plan.host, plan.port, BindingFromLocal(plan.local));
            HandshakeClientJoin(aux, options.password, sessionId);
            EstablishedLink link;
            link.socket = std::move(aux);
            link.localBind = plan.local;
            link.serverAddr = serverKey;
            links.push_back(std::move(link));
            if (debugEnabled) {
                std::cout << "[mp] conn_join connId=" << links.size()
                          << " sessionId=" << sessionId << " local=" << plan.local
                          << " server=" << serverKey << " primary=0" << std::endl;
            }
            if (debugEnabled) {
                const auto nicIt = nicLookup.find(plan.local);
                const std::string& nicName =
                    (nicIt != nicLookup.end()) ? nicIt->second.friendlyName : std::string();
                const std::string& ifaceKey =
                    (nicIt != nicLookup.end()) ? nicIt->second.ifaceKey : std::string();
                std::cerr << "[mp][debug] conn_join_nic connId=" << links.size()
                          << " nic=\"" << nicName << "\""
                          << " ifaceKey=" << ifaceKey
                          << " local=" << plan.local
                          << " server=" << serverKey << std::endl;
            }
        } catch (const std::exception& ex) {
            if (debugEnabled) {
                std::cerr << "[mp] conn_join_failed local=" << plan.local
                          << " server=" << serverKey << " reason=\"" << ex.what() << "\""
                          << std::endl;
            }
        }
    }
    return links;
}

struct DownloadState {
    // unbuffered-writes FR-05/AC-06: single-file download content is written through the unified
    // disk IO driver (no std::ofstream). bigfile-write-path-fix: `streamBuf` (ONE vector + cursor,
    // fc::io::StreamWriteBuffer) replaces the erase-front writeBuffer -- chunks are submitted from
    // the buffer in place, the <chunk tail compacts once per frame, and its size is hard-bounded
    // at maxFrame+chunk (a rejected full chunk is retried inside the sink, never left buffered).
    std::string relPath;
    fc::io::StreamWriteBuffer streamBuf;
    uint64_t fileId = 0;          // driver write handle (0 => not open / failed)
    uint64_t nextWriteOffset = 0;  // offset of the next write op (== bytes already submitted)
    uint32_t submittedWrites = 0;
    uint32_t completedWrites = 0;
    bool writeError = false;
};

struct BatchDownloadEntry {
    std::string relPath;
    uint64_t fileSize = 0;
    int64_t mtimeNs = 0;
    bool serverOk = false;
    bool shouldWrite = false;
    bool finalized = false;
    uint64_t received = 0;
    std::ofstream output;
    // Received bytes are buffered here and handed to the async I/O worker pool once
    // the whole file is in; the single main thread no longer writes file payloads to
    // disk inline (which previously serialised all transfer I/O and starved manifest
    // ingestion / compare).
    std::vector<uint8_t> buffer;
};

struct BatchDownloadState {
    bool headerReady = false;
    std::vector<BatchDownloadEntry> entries;
    size_t currentIndex = 0;
};

// Diagnostic pointer to the client driver (set in RunClient). Used by PrintClientCounters to
// report DiskWrite rate without changing the function signature / 12 call sites. Valid only
// during RunClient (all PrintClientCounters calls are inside RunClient).
fc::io::DiskIoDriver* g_clientDriverForDiag = nullptr;

void PrintClientCounters(size_t enumerated,
                         size_t compared,
                         size_t unchanged,
                         size_t failed,
                         size_t transferred,
                         size_t deleted,
                         size_t connections,
                         size_t& lastEnumerated,
                         size_t& lastCompared,
                         size_t& lastUnchanged,
                         size_t& lastFailed,
                         size_t& lastTransferred,
                         size_t& lastDeleted,
                         bool force = false) {
    using clock = std::chrono::steady_clock;
    static clock::time_point lastPrint = clock::now();
    static uint64_t lastHashBytes = 0;
    static uint64_t lastNetSent = 0;
    static uint64_t lastNetRecv = 0;
    static uint64_t lastWriteBytes = 0;
    const auto now = clock::now();
    const bool tickReached = (now - lastPrint) >= std::chrono::seconds(1);
    const bool changedEnough = (enumerated != lastEnumerated) ||
                               (compared != lastCompared) ||
                               (unchanged != lastUnchanged) ||
                               (failed != lastFailed) ||
                               (transferred != lastTransferred) ||
                               (deleted != lastDeleted);
    if (!force && (!tickReached || !changedEnough)) {
        return;
    }
    const double intervalSec = std::chrono::duration<double>(now - lastPrint).count();
    lastPrint = now;
    lastEnumerated = enumerated;
    lastCompared = compared;
    lastUnchanged = unchanged;
    lastFailed = failed;
    lastTransferred = transferred;
    lastDeleted = deleted;
    // DiskRead now covers ALL driver reads (hash + verify + delta), symmetric with DiskWrite.
    const uint64_t hashBytes = g_clientDriverForDiag ? g_clientDriverForDiag->counters().bytesRead : 0;
    const uint64_t netSent = fc::NetBytesSent();
    const uint64_t netRecv = fc::NetBytesRecv();
    const uint64_t writeBytes = g_clientDriverForDiag ? g_clientDriverForDiag->counters().bytesWritten : 0;
    const uint64_t dHashBytes = hashBytes - lastHashBytes;
    const uint64_t dNetSent = netSent - lastNetSent;
    const uint64_t dNetRecv = netRecv - lastNetRecv;
    const uint64_t dWriteBytes = writeBytes - lastWriteBytes;
    const double diskReadMbS = (intervalSec > 0) ? (dHashBytes / (1024.0 * 1024.0)) / intervalSec : 0.0;
    const double netSendMbS = (intervalSec > 0) ? (dNetSent / (1024.0 * 1024.0)) / intervalSec : 0.0;
    const double netRecvMbS = (intervalSec > 0) ? (dNetRecv / (1024.0 * 1024.0)) / intervalSec : 0.0;
    const double diskWriteMbS = (intervalSec > 0) ? (dWriteBytes / (1024.0 * 1024.0)) / intervalSec : 0.0;
    lastHashBytes = hashBytes;
    lastNetSent = netSent;
    lastNetRecv = netRecv;
    lastWriteBytes = writeBytes;
    // CONSTRAINT-C1: each progress update occupies its own line (no '\r' overwrite),
    // so output stays consistent across Windows/Linux/macOS terminals and log files.
    std::cout << "Enumrated: " << enumerated
              << "  Compared: " << compared
              << "  Unchanged: " << unchanged
              << "  Failed: " << failed
              << "  Transfered: " << transferred
              << "  Connections: " << connections
              << "  DiskRead: " << std::fixed << std::setprecision(1) << diskReadMbS << "MB/s"
              << "  DiskWrite: " << diskWriteMbS << "MB/s"
              << "  NetSend: " << netSendMbS << "MB/s"
              << "  NetRecv: " << netRecvMbS << "MB/s"
              << "  Interval: " << std::setprecision(0) << (intervalSec * 1000.0) << "ms"
              << std::endl;
}

}  // namespace

int RunClient(const CliOptions& options) {
    const auto syncStartTime = std::chrono::steady_clock::now();
    auto formatElapsed = [&]() -> std::string {
        const auto elapsed = std::chrono::steady_clock::now() - syncStartTime;
        long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
        const long long h = ms / 3600000; ms %= 3600000;
        const long long m = ms / 60000; ms %= 60000;
        const double s = static_cast<double>(ms) / 1000.0;
        std::ostringstream os;
        if (h > 0) {
            os << h << "h ";
        }
        if (h > 0 || m > 0) {
            os << m << "m ";
        }
        os << std::fixed << std::setprecision(1) << s << "s";
        return os.str();
    };
    WsaContext wsa;
    const bool debugEnabled = IsDebugEnabled();
    // --diag flag OR FASTCLONE_DIAG env var enables diagnostics (design section A.3).
    const bool diagnostics = options.diagnostics || IsDiagEnabled();
    // unbuffered-writes M1/FR-12: single read-only intent threaded through every client write open
    // (whole-file/batch, single-file streaming, delta copy/range). Default false = zero regression.
    const bool unbufferedWrites = options.unbufferedWrites;
    const TunedTransferOptions tuned = ResolveTransferOptions(options);
    const uint32_t streamLimit = tuned.streamLimit;
    const uint32_t effectiveChunkSize = EffectiveChunkSizeForStreams(tuned.chunkSize, streamLimit);
    const size_t downloadFlushThreshold = DownloadFlushThresholdForStreams(streamLimit, effectiveChunkSize);
    std::error_code ec;
    fs::create_directories(options.rootDir, ec);

    // unify-probe-extra-shared (FR-08 / OQ-01=A): the extra-walk exclude target is
    // computed by the shared injector - this process's executable file, kept only when
    // it lies under the sync root - so FastCheck injects the exact same rule and the two
    // sides agree on exclusions (rule-level parity, small change B).
    const std::optional<fs::path> selfPath = fc::SelfExcludeUnderRoot(options.rootDir);

    // --- Session reconnect loop: cross-session vs per-session state ---
    // PERSIST across reconnect attempts of a single drop (declared outside while):
    //   reconnectAttemptsUsed -- reconnect attempt count for the CURRENT drop; reset to 0
    //                            whenever a session is successfully established (see the reset
    //                            just before `ClientConnection& primary = *pool[0]`), so each
    //                            network drop independently gets up to reconnectRetries tries.
    //   syncStartTime/formatElapsed -- total wall time for the CLI run
    //   tuned/streamLimit/effectiveChunkSize -- CLI transfer tuning (fixed at start)
    //   selfPath, options, diagnostics/debug flags -- run configuration
    //   WsaContext -- process-wide socket init
    // DO NOT add per-session maps/queues/counters here without resetting them inside while.
    // RESET every session (declared inside while, after ConnectTo succeeds):
    //   socket, remoteFiles/remoteDirs, all transfer/hash/compare queues & maps,
    //   activeDownloads/BatchDownloads, worker threads, recv thread, progress counters,
    //   binary-delta state (deltaStates/deltaAbandoned/pendingDeltaSigRequests/
    //   deltaSigRequested/pendingDeltaRanges/activeDeltaRanges) -- all declared INSIDE the
    //   while below so each session re-evaluates delta from scratch (FR-25 per-session),
    //   large-file block state (fileRangeStates/pendingFileRanges/activeFileRanges/
    //   pendingFileRangePlans/fileRangePendingHash/fileRangeAbandoned) -- same per-session
    //   reset discipline (T-largefile-block-multinic §6: no cross-session block resume),
    //   manifestDone, recvError/recvClosed -- each session is a fresh FC5 handshake +
    //   ManifestRequest. Already-synced local files persist on DISK only; the next session
    //   re-enumerates and skips them via size+mtime compare (no in-memory carry-over).
    uint32_t reconnectAttemptsUsed = 0;

    // Task ci-integration-test-timeout (design sections 3.8.2/3.10.4): env-only knobs, read
    // once. Defaults keep the healthy path bit-for-bit unchanged; 0 disables each mechanism
    // (rollback switches R-3/R-4). Naming follows the design doc ("g_idleTimeoutMs"); these
    // are RunClient-locals, not globals.
    const int g_idleTimeoutMs = [] {
        if (const char* v = std::getenv("FASTCLONE_IDLE_TIMEOUT_MS")) {
            if (v[0]) {
                const int ms = std::atoi(v);
                if (ms > 0) { return ms; }
                if (ms == 0 && v[0] == '0') { return 0; }
            }
        }
        return 120000;
    }();
    const int hbIntervalMs = [] {
        if (const char* v = std::getenv("FASTCLONE_HB_INTERVAL_MS")) {
            if (v[0]) {
                const int ms = std::atoi(v);
                if (ms > 0) { return ms; }
                if (ms == 0 && v[0] == '0') { return 0; }
            }
        }
        return 5000;
    }();

    // v2 (R-04 / gate H-9): constructed BEFORE the reconnect loop (design: :588, adjacent to
    // reconnectAttemptsUsed) so ALL of RunClient's return paths -- :687 (connect/handshake
    // catch), :4803 (reconnect-exhausted), :4907 (normal) -- unwind through the destructor
    // (Stop+join, bounded <=100ms). A bare local std::thread would std::terminate() here.
    HeartbeatThread hb(hbIntervalMs);
    hb.SetStage("init");
    EmitPhase("init");

    // ConnectTo + handshake failures (server not ready) reuse the same reconnect budget
    // as mid-session drops; see ScheduleClientReconnectOrExit().
    while (true) {
    // Phase markers (task ci-integration-test-timeout, design section 3.8.3): main-thread
    // only (gate H-7). attempt count is available in the [reconnect] log lines.
    hb.SetStage("session_begin");
    EmitPhase("session_begin");
    // Multipath connection pool (design section 4.2). pool[0] is the primary link.
    std::vector<std::unique_ptr<ClientConnection>> pool;
    std::string sessionId;
    // Binary delta (FC7): enabled this session only when the client opted in
    // (--delta-min-size > 0) AND the server advertised the delta capability bit in AuthOk
    // (binary-delta section 8.1 / AC-17). Set right after the primary handshake below.
    bool deltaEnabled = false;
    // Large-file block mode (T-largefile-block-multinic, design §4.1.3): true when the server
    // advertised kCapFileRange in AuthOk. Combined with --large-file-block + isLarge +
    // >=2 healthy lanes at the admission gate (§3.2); false keeps every file on the legacy
    // FileOpen/FileChunk path (AC-08).
    bool serverCapFileRange = false;
    // Measured session RTT (design section 3.1, FR-01). Primary source: the primary lane's TCP
    // connect timing (one round trip). Secondary: the probe matrix minimum (when multipath
    // probing runs). 0 == unknown -> treated as LAN so a missing RTT never enables WAN
    // behavior nor aborts the sync (AC-15 / B7).
    long sessionRttMs = 0;
    long probeMinRttMs = -1;
    try {
        // Primary lane + new-session handshake. Explicit mode: linkPins[0] is the primary
        // (FR-002). Otherwise servers[0] with the OS-default source route.
        ConnectBinding primaryBinding;
        std::string primaryHost = options.host;
        uint16_t primaryPort = options.port;
        std::string primaryLocal;
        if (!options.linkPins.empty()) {
            primaryLocal = options.linkPins.front().local;
            primaryBinding = BindingFromLocal(primaryLocal);
            primaryHost = options.linkPins.front().server;
            primaryPort = options.linkPins.front().port;
        }
        // EmitPhase flushes std::cerr synchronously (~5ms, spikes higher under load): keep it
        // OUTSIDE the connect-RTT window (b535564 semantics) or the WAN threshold misjudges
        // (FR-A root cause, task ci-integration-test-timeout). Still before ConnectTo.
        hb.SetStage("connect_begin");
        EmitPhase("connect_begin");
        const auto rttConnectStart = std::chrono::steady_clock::now();
        SocketHandle primarySocket = ConnectTo(primaryHost, primaryPort, primaryBinding);
        // TCP connect returns after the SYN/SYN-ACK exchange ~= one round trip, so this is a
        // close application-independent RTT estimate for the primary lane (design D-01).
        sessionRttMs = static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - rttConnectStart).count());
        // [phase] connect_ok without a following handshake_begin pins a stall inside
        // ConnectTo itself (residual unbounded point FU-2, design R-10).
        hb.SetStage("connect_ok");
        EmitPhase("connect_ok", "rtt_ms=" + std::to_string(sessionRttMs));
        hb.SetStage("handshake_begin");
        EmitPhase("handshake_begin");
        const AuthOkInfo authInfo = HandshakeClientNew(primarySocket, options.password);
        hb.SetStage("handshake_ok");
        EmitPhase("handshake_ok");
        sessionId = authInfo.sessionId;
        deltaEnabled = (options.deltaMinSizeBytes > 0) &&
                       ((authInfo.capabilities & kCapDelta) != 0);
        serverCapFileRange = ((authInfo.capabilities & kCapFileRange) != 0);

        auto primaryConn = std::make_unique<ClientConnection>();
        primaryConn->connId = 0;
        primaryConn->socket = std::move(primarySocket);
        primaryConn->localBind = primaryLocal;
        primaryConn->serverAddr = primaryHost + ":" + std::to_string(primaryPort);
        primaryConn->isPrimary = true;
        pool.push_back(std::move(primaryConn));
        if (debugEnabled) {
            std::cout << "[mp] conn_join connId=0 sessionId=" << sessionId
                      << " local=" << primaryLocal << " server=" << pool[0]->serverAddr
                      << " primary=1" << std::endl;
        }

        // Resolve the primary's REAL bound source IP so it joins same-side dedup even when
        // it was connected via the OS default route with no explicit bind (review B-01).
        const std::string primaryActualLocal = LocalAddressOf(pool[0]->socket);
        if (debugEnabled) {
            const std::string& lookupIp =
                !primaryActualLocal.empty() ? primaryActualLocal : primaryLocal;
            if (!lookupIp.empty()) {
                for (const LocalAddress& c : EnumerateLocalCandidates()) {
                    if (c.ip == lookupIp) {
                        std::cerr << "[mp][debug] conn_join_nic connId=0"
                                  << " nic=\"" << c.friendlyName << "\""
                                  << " ifaceKey=" << c.ifaceKey
                                  << " local=" << lookupIp
                                  << " server=" << pool[0]->serverAddr << std::endl;
                        break;
                    }
                }
            }
        }
        // Auxiliary lanes (best-effort; a failed lane is skipped, FR-016 / NFR-002).
        hb.SetStage("aux_begin");
        EmitPhase("aux_begin");
        std::vector<EstablishedLink> auxLinks = EstablishAuxiliaryConnections(
            options, sessionId, pool[0]->serverAddr, primaryLocal, primaryActualLocal,
            authInfo, debugEnabled, &probeMinRttMs);
        hb.SetStage("aux_end");
        EmitPhase("aux_end", "n=" + std::to_string(auxLinks.size()));
        for (auto& link : auxLinks) {
            auto conn = std::make_unique<ClientConnection>();
            conn->connId = static_cast<uint32_t>(pool.size());
            conn->socket = std::move(link.socket);
            conn->localBind = link.localBind;
            conn->serverAddr = link.serverAddr;
            conn->isPrimary = false;
            pool.push_back(std::move(conn));
        }
    } catch (const std::exception& ex) {
        const std::string connectReason = ex.what();
        if (const std::optional<int> exitCode = ScheduleClientReconnectOrExit(
                connectReason, options.reconnectRetries, reconnectAttemptsUsed,
                /*exitWhenDisabled=*/kExitUsage)) {
            if (*exitCode == kExitUsage) {
                std::cerr << "FastClone error: " << connectReason << std::endl;
            }
            return *exitCode;
        }
        continue;
    }
    // A session was successfully established (primary handshake + pool built). Reset the
    // reconnect attempt count so the NEXT network drop independently gets the full
    // reconnectRetries budget (per-drop semantics: each drop retries up to reconnectRetries
    // times; the budget is not shared across drops within a single run).
    reconnectAttemptsUsed = 0;
    ClientConnection& primary = *pool[0];
    if (debugEnabled) {
        std::cout << "[mp] pool_size=" << pool.size() << " sessionId=" << sessionId << std::endl;
    }

    // --- WAN small-file second-pass tuning (design section 3.1/section 3.2/section 3.3, FR-01/02/12/13) ---
    // Refine the connect-measured RTT with the probe matrix minimum when available; either
    // source missing degrades to LAN behavior (AC-15 / B7). RTT now drives the stream count,
    // hash in-flight depth and delta-signal depth -- not just route selection (FR-01).
    if (probeMinRttMs >= 0) {
        sessionRttMs = (sessionRttMs > 0) ? std::min<long>(sessionRttMs, probeMinRttMs) : probeMinRttMs;
    }
    const uint32_t wanHwConcurrency = std::max<uint32_t>(1, std::thread::hardware_concurrency());
    const WanTuning wanTune = ResolveWanTuning(tuned, options, sessionRttMs, wanHwConcurrency);
    const bool wanMode = wanTune.wanMode;
    // activeStreamLimit is the live fan-out cap used by lane selection + the global slot cap.
    // It starts at the WAN-resolved count and can be halved by the failure-rate backoff
    // (FR-13). streamLimit (const, base) still drives chunk sizing / batch tuning, so LAN is
    // byte-for-byte unchanged (HC-04).
    uint32_t activeStreamLimit = wanTune.streamLimit;
    const size_t maxInFlightDeltaSig = wanTune.maxInFlightDeltaSig;
    // Soft-reserve pool[0] as the control lane when WAN + >=2 healthy lanes: large/bulk data
    // is biased onto aux lanes so hash/BlockSig traffic is not head-of-line blocked behind a
    // big file on the same TCP (design section 3.5, FR-09/10/11). Single-lane WAN relies on the
    // main-loop control-first ordering alone.
    const bool wanControlReserve = wanMode && (pool.size() >= 2);
    // Failure-rate backoff bookkeeping (FR-13 / NFR-04): sampled windows of completions vs
    // failures; on a weak SSD spike the effective stream count is halved (floor 4) so the
    // session self-heals without the user manually downgrading (NFR-06 / B8).
    size_t lastBackoffFailed = 0;
    size_t lastBackoffCompleted = 0;
    auto lastBackoffCheck = std::chrono::steady_clock::now();

    if (options.streamAutoTune || options.chunkAutoTune) {
        std::cout << "[auto-tune] streams=" << activeStreamLimit
                  << " chunk-kb=" << (tuned.chunkSize / 1024)
                  << " session_rtt_ms=" << sessionRttMs
                  << " wan_mode=" << (wanMode ? 1 : 0)
                  << " hash_inflight_cap=" << wanTune.maxInFlightHashRequests
                  << std::endl;
    }
    if (!options.streamAutoTune && streamLimit > 8) {
        std::cerr << "[warning] streams=" << streamLimit
                  << " may increase file transfer failure probability on unstable disks/controllers."
                  << std::endl;
    }

    // Manifest is requested only on the primary link (design section 7.5): the server enumerates
    // and streams the manifest on the first connection; auxiliary lanes carry file data only.
    // A peer reset between the handshake and this request (mid-session drop, e.g. server
    // killed) must not be fatal: no manifest was received, so honor the reconnect budget and
    // otherwise exit 3 exactly like the post-loop incomplete-manifest gate (FR-016 / AC-012,
    // IT-3). This send precedes the recv threads / failover machinery, so it is handled here.
    try {
        SendFrame(primary.socket, Frame{MsgType::ManifestRequest, 0, {}});
        hb.SetStage("manifest_req");
        EmitPhase("manifest_req");
    } catch (const std::exception& ex) {
        for (auto& cptr : pool) {
            ShutdownBoth(cptr->socket);
        }
        std::cout << "Sync aborted (incomplete manifest). changed_files=0 failed_files=0"
                  << " enumerated=0 elapsed=" << formatElapsed() << std::endl;
        if (const std::optional<int> exitCode = ScheduleClientReconnectOrExit(
                ex.what(), options.reconnectRetries, reconnectAttemptsUsed,
                /*exitWhenDisabled=*/kExitIncompleteNoReconnect)) {
            return *exitCode;
        }
        continue;
    }
    std::unordered_map<std::string, FileEntry> remoteFiles;
    std::unordered_set<std::string> remoteDirs;
    // Transfer state is keyed by a composite (connId, streamId) so each lane has an
    // independent streamId space and frames never collide across connections (design section 7.5).
    // Invariant: connId and streamId each occupy a disjoint 32-bit half of the 64-bit key.
    // connId is sourced from a uint32_t connection counter and streamId from a uint32_t
    // stream counter, so neither can overflow its half today. The static_assert pins the
    // parameter widths so a future widening of either id (e.g. to uint64_t) fails to
    // compile here rather than silently aliasing keys across lanes (review S-03).
    auto streamKey = [](uint32_t connId, uint32_t streamId) -> uint64_t {
        static_assert(sizeof(connId) * 8 + sizeof(streamId) * 8 <= 64,
                      "streamKey requires connId+streamId to fit in 64 bits without aliasing");
        return (static_cast<uint64_t>(connId) << 32) | static_cast<uint64_t>(streamId);
    };
    std::unordered_map<uint64_t, DownloadState> activeDownloads;
    std::unordered_map<uint64_t, BatchDownloadState> activeBatchDownloads;
    std::unordered_map<uint64_t, std::string> streamToPath;
    std::deque<std::string> pendingTransfers;
    std::deque<std::string> pendingBatchTransfers;
    std::deque<std::string> pendingRetryTransfers;
    std::deque<std::string> pendingRetryBatchTransfers;
    std::unordered_set<std::string> scheduledTransfers;
    std::unordered_map<std::string, uint8_t> transferRetryCounts;

    // --- Binary delta (FC7) per-session state (reset every session, binary-delta section 6.4) ---
    // Each in-progress delta file: verification hash from BlockSigResponse, temp reconstruct
    // file + writer, and the count of outstanding (possibly sliced) miss ranges.
    struct DeltaFileState {
        Hash256 verifyHash{};        // full-file XXH3-128 for the FR-23 reconstruction check
        uint64_t newFileBytes = 0;
        std::filesystem::path tempPath;
        // unbuffered-writes FR-06/FR-07: reconstruction temp is written through the unified driver
        // (no std::ofstream). copy writes (onCopy) are submitted+drained on the plan worker; range
        // writes are submitted on the main loop. submitted/completed drive the finalize write gate
        // (FR-08/D-06); the copy phase seeds submitted==completed via the plan result.
        uint64_t tempFileId = 0;     // driver write handle for the temp (0 => not open)
        uint32_t submittedWrites = 0;  // onCopy + range writes accepted by the driver
        uint32_t completedWrites = 0;  // reaped write completions
        bool writeError = false;       // any short write / driver error -> reconstruct_io fallback
        uint32_t pendingRanges = 0;  // outstanding miss-range tasks (DeltaRangeEnd decrements)
        bool sigReceived = false;    // guards duplicate BlockSigResponse (failover re-request)
    };
    std::unordered_map<std::string, DeltaFileState> deltaStates;
    std::unordered_set<std::string> deltaAbandoned;        // never retry delta this session (FR-25)
    std::deque<std::string> pendingDeltaSigRequests;       // rel awaiting BlockSigRequest send
    std::unordered_set<std::string> deltaSigRequested;     // rel: BlockSigRequest in flight/sent
    struct DeltaRangeTask {
        std::string rel;
        uint64_t offset = 0;
        uint32_t length = 0;
    };
    std::deque<DeltaRangeTask> pendingDeltaRanges;         // miss ranges awaiting a lane
    struct ActiveDeltaRange {
        std::string rel;
        uint64_t destOffset = 0;
        uint32_t length = 0;
        uint32_t received = 0;
    };
    std::unordered_map<uint64_t, ActiveDeltaRange> activeDeltaRanges;  // (connId,streamId) -> range
    uint64_t deltaReconstructed = 0;  // diagnostics: files completed via delta this session

    // --- Large-file block (file-range) per-session state (T-largefile-block-multinic, §3.3) ---
    // Independent containers mirroring the delta state machine but NEVER sharing it (AC-09
    // isolation). Each block carries a fixed [offset,length) and lands at destOffset via the
    // driver; FileRangeFileState.pendingRanges is the completion barrier (FileRangeEnd
    // decrements); verifyHash is the whole-file XXH3-128 fetched via H1 (HashRequest) BEFORE
    // any block fan-out (§3.8). length/received are u64 (wire width): the 4 GiB CLI block
    // maximum would overflow u32.
    struct FileRangeTask {
        std::string rel;
        uint64_t offset = 0;
        uint64_t length = 0;
    };
    struct ActiveFileRange {
        std::string rel;
        uint64_t destOffset = 0;
        uint64_t length = 0;
        uint64_t received = 0;
    };
    struct FileRangeFileState {
        uint64_t tempFileId = 0;        // driver write handle (delta temp semantics)
        std::filesystem::path tempPath;
        uint32_t pendingRanges = 0;     // completion barrier (FileRangeEnd decrements)
        uint32_t submittedWrites = 0;
        uint32_t completedWrites = 0;
        bool writeError = false;
        uint64_t fileSize = 0;
        Hash256 verifyHash{};           // whole-file XXH3-128 reference (H1), finalize check
    };
    std::deque<FileRangeTask> pendingFileRanges;                     // blocks awaiting a lane
    std::unordered_map<uint64_t, ActiveFileRange> activeFileRanges;  // (connId,streamId) -> block
    std::unordered_map<std::string, FileRangeFileState> fileRangeStates;
    std::deque<std::string> pendingFileRangePlans;        // hash-ready rels awaiting block plan
    // FR-2 (T-block-lane-quota-and-h1-hash): never written any more (admission no longer
    // prefetches an H1 hash), so this set is ALWAYS EMPTY and every reader below is an
    // unreachable no-op. Kept deliberately (design D-04) to minimize the diff; do not extend.
    std::unordered_set<std::string> fileRangePendingHash; // admitted, H1 hash in flight (§3.8)
    std::unordered_set<std::string> fileRangeAbandoned;   // never retry block mode this session
    // Admission gate (§3.2). Declared here and ASSIGNED after healthyConnCount comes into
    // scope; both call sites (handleCompareResult / resolveFallbackIfReady) only run from the
    // main loop, long after the assignment.
    std::function<bool(const std::string&)> tryEnterFileRange;

    // --- BuildPlan offload (design section 3.4, FR-07/FR-10) ---
    // The heavy delta reconstruct (old-file read + delta::BuildPlan + temp pre-write) used to
    // run synchronously on the main loop inside BlockSigResponse handling, periodically
    // freezing the control plane on massive small-file sets. It is offloaded to a worker pool
    // (same task-queue + result-deque pattern as the hash workers); the main loop only applies
    // results (state mutation + range enqueue) so the wire protocol, plan inputs/outputs and
    // on-disk XXH3-128 verification are unchanged (FR-08 / NFR-05).
    struct DeltaPlanTask {
        std::string rel;
        Hash256 fileHash{};
        delta::SignatureSet sig;
    };
    struct DeltaPlanResult {
        std::string rel;
        bool ok = false;             // false => fall back to a full download
        std::string fallbackReason;  // meaningful when !ok
        bool benefitRejected = false;
        uint64_t downloadBytes = 0;
        uint64_t newFileBytes = 0;
        Hash256 verifyHash{};
        std::filesystem::path tempPath;
        // unbuffered-writes FR-06: the plan worker opens the temp on the driver and submits + drains
        // all copy (onCopy) writes itself, so by the time the main loop applies the result the copy
        // phase is complete. It hands the still-open handle + copy write counts to the main loop,
        // which continues with range writes on the same handle.
        uint64_t tempFileId = 0;
        uint32_t submittedWrites = 0;  // copy writes submitted by the worker
        uint32_t completedWrites = 0;  // copy write completions reaped by the worker
        bool writeError = false;       // copy write short/error -> reconstruct_io fallback
        std::vector<DeltaRangeTask> ranges;
        delta::DeltaStats stats{};
    };
    std::deque<DeltaPlanTask> deltaPlanTaskQueue;
    std::mutex deltaPlanTaskMu;
    std::condition_variable deltaPlanTaskCv;
    std::atomic<bool> deltaPlanStop{false};
    std::deque<DeltaPlanResult> deltaPlanResults;
    std::mutex deltaPlanResultMu;
    std::atomic<size_t> deltaPlanInFlight{0};  // dispatched but result not yet applied

    std::unordered_map<std::string, Hash256> remoteHashes;
    std::unordered_map<std::string, Hash256> localHashes;
    std::unordered_set<std::string> hashResolved;
    std::unordered_set<std::string> hashRequested;
    std::deque<std::string> pendingHashRequests;
    // Parallel enqueue timestamps for the control-plane latency P95 (AC-07 / section 3.5): pushed
    // alongside pendingHashRequests (single push site) and popped at send (single pop site),
    // so it stays index-aligned with pendingHashRequests.
    std::deque<std::chrono::steady_clock::time_point> pendingHashRequestsAt;
    std::unordered_set<std::string> localHashFailed;
    std::mutex fallbackReadyMu;
    std::deque<std::string> fallbackReadyQueue;
    // Compare orchestration is delegated to the shared fc::ComparePipeline (fastcheck-compare-pipeline
    // FR-01/§5): batch enqueue -> worker pool probe + DecideCompare -> main-thread Drain. The inline
    // CompareTask/CompareResult structs, task/result queues, worker pool, stop flag and issued/handled
    // counters that used to live here now live inside the component (design §8 extraction table). Only
    // compareResultCv (woken by the pipeline's onResultsReady callback) and the diagnostics-only mtime
    // delta samples stay on the client side; the pipeline object itself is declared after clientDriver
    // further below (§6.4 lifetime).
    std::condition_variable compareResultCv;
    // Dedicated mutex paired with compareResultCv for the main loop's brief timed wait. The pipeline
    // owns its own internal result mutex; this one only guards the CV wait (predicate reads the
    // pipeline's atomic HasResults()), replacing the former compareResultMu wait.
    std::mutex compareWaitMu;
    // Running total of compare results handled on the main thread (mirrors the pipeline's internal
    // drained counter); feeds the stall-watchdog forward-progress signal. Main-thread only, no atomic.
    size_t compareResultsHandled = 0;
    // Diagnostics-only: |local.mtimeNs - remote.mtimeNs| samples for size-equal files (accumulated on
    // the main-thread drain path now that probing lives in the pipeline workers).
    std::vector<int64_t> mtimeDeltas;

    // Async file-write pool. Batch transfer payloads are buffered per file and handed
    // off here; workers do EnsureParentDir + open/write/close + SetFileModifyTime in
    // parallel and report success/failure back to the main thread (which owns all the
    // counters / retry bookkeeping, so no atomics are needed for those). This removes
    // the disk-I/O serialisation from the single main loop so it can keep draining the
    // manifest backlog and feeding the compare workers.
    struct IoWriteTask {
        std::string relPath;
        std::vector<uint8_t> data;
        int64_t mtimeNs = 0;
        // W-03/FR-08: steady_clock nanoseconds at dispatch, so the worker can report the write
        // completion latency the active-cap controller samples (0 == unset).
        int64_t enqueueSteadyNs = 0;
    };
    struct IoWriteResult {
        std::string relPath;
        bool ok = false;
        bool fastPath = false;  // W-05/FR-15: true when written via the small-file sync fast path
        // W-03/FR-08 controller signals: bytes written and enqueue->complete latency (ns).
        uint64_t bytes = 0;
        int64_t latencyNs = 0;
    };
    std::mutex ioTaskMu;
    std::condition_variable ioTaskCv;
    std::deque<IoWriteTask> ioTasks;
    std::mutex ioResultMu;
    std::deque<IoWriteResult> ioResults;
    std::atomic<bool> ioStop = false;
    // Set by a whole-file write worker that bailed with write ops still in flight
    // (session stop / driver stall). The main ioResults drain turns it into a
    // session-level throw so the file is NOT retried on the same wedged path.
    std::atomic<bool> writeAbort = false;
    std::atomic<uint64_t> ioInFlightBytes = 0;
    // unbuffered-writes FR-09/D-05: bytes submitted to the unified driver's WRITE queue but not yet
    // reaped as completions (single-file streaming + delta copy/range + batch whole-file). Added on
    // submit (+op length), subtracted on completion (-requested). Combined with incomingQueuedBytes
    // and ioInFlightBytes it forms the single --queued-file-size backpressure budget (section 3.6).
    std::atomic<uint64_t> driverWriteOutstandingBytes{0};
    // Main-thread only: number of files dispatched to the I/O pool whose result has not
    // yet been handled. Used as a completion-gate term so the sync does not finish while
    // writes are still pending.
    size_t ioOutstanding = 0;
    // FR-15 diagnostics (main-thread only, no atomics): count of successfully written whole files by
    // path. driverPathFiles = files finished via the DiskIoDriver write path (batch worker driver
    // branch + single-file streaming FileEnd + delta reconstruct); fastPathFiles = files finished via
    // the W-05 small-file synchronous fast path. Surfaced on the --diag line (AC-17).
    uint64_t driverPathFiles = 0;
    uint64_t fastPathFiles = 0;

    // Unified async disk IO driver (unified-disk-io-driver C7/C8/C10): the single client-side
    // locus for old-file reads (streaming delta plan), download/temp writes, and the finalize
    // verify read. Declared before the worker pools so it outlives every thread that submits to
    // it (all pools are joined before RunClient returns / rethrows). Read/write share one driver
    // so fairness + backpressure apply across the whole client (design section 3.2/section 5.4).
    fc::io::IoDriverConfig clientIoCfg;
    fc::io::DiskIoDriver clientDriver(clientIoCfg);
    g_clientDriverForDiag = &clientDriver;
    std::cout << "[disk-io] backend=" << clientDriver.backendName() << std::endl;

    // Directory creation is offloaded to a small worker pool. With deep trees the
    // manifest can carry millions of directory entries; calling fs::create_directories
    // for each one inline on the single main loop serialised millions of filesystem
    // syscalls and was the dominant "wall" (the main thread could not drain manifest
    // frames while blocked in create_directories). Workers create them in parallel and
    // off the critical path; the main loop just records remoteDirs and hands off.
    std::mutex dirTaskMu;
    std::condition_variable dirTaskCv;
    std::deque<std::string> dirTasks;
    std::atomic<bool> dirStop = false;
    std::atomic<size_t> dirTasksIssued = 0;
    std::atomic<size_t> dirTasksDone = 0;

    // Local hash worker pool (fallback-hash phase). This is an INTENTIONALLY DIVERGED twin of the
    // hash worker pool in FastCheck/check_engine.cpp (~line 318): same structure (task queue + CV +
    // pop -> ComputeFileHash -> push to ready queue). FastCheck's twin adds a hashWorkerCap AIMD
    // gate (with baton-passing on over-cap wake) that this pool does NOT have -- here all workers run
    // active. If you change the notify/pairing semantics here, check the FastCheck twin too -- they
    // are not yet a shared component (per-engine transport/reconnect/transfer coupling makes a full
    // HashFallbackPipeline extraction poor risk/reward today; see design discussion).
    std::mutex hashTaskMu;
    std::mutex hashResultMu;
    std::condition_variable hashTaskCv;
    std::deque<ClientHashTask> hashTaskQueue;
    std::atomic<bool> hashStop = false;
    std::atomic<size_t> localHashInFlight = 0;

    const uint32_t workerCount = std::max<uint32_t>(1, std::thread::hardware_concurrency());
    std::vector<std::thread> hashWorkers;
    hashWorkers.reserve(workerCount);
    for (uint32_t i = 0; i < workerCount; ++i) {
        hashWorkers.emplace_back([&]() {
            while (true) {
                ClientHashTask task;
                {
                    std::unique_lock<std::mutex> lock(hashTaskMu);
                    hashTaskCv.wait(lock, [&]() { return hashStop.load() || !hashTaskQueue.empty(); });
                    if (hashStop.load() && hashTaskQueue.empty()) {
                        return;
                    }
                    task = std::move(hashTaskQueue.front());
                    hashTaskQueue.pop_front();
                }
                localHashInFlight.fetch_add(1, std::memory_order_relaxed);
                const auto hashStart = std::chrono::steady_clock::now();
                uint64_t hashFileSize = 0;
                try {
                    hashFileSize = static_cast<uint64_t>(fs::file_size(task.absPath));
                } catch (...) {}
                try {
                    const std::optional<uint64_t> knownSize =
                        (hashFileSize > 0) ? std::optional<uint64_t>(hashFileSize) : std::nullopt;
                    Hash256 hash = ComputeFileHashViaDriver(clientDriver, task.absPath, knownSize);
                    const auto hashEnd = std::chrono::steady_clock::now();
                    const double hashSec = std::chrono::duration<double>(hashEnd - hashStart).count();
                    if (hashSec > 1.0) {
                        std::cerr << "[warn][client] slow_hash path=" << task.relPath
                                  << " size_mb=" << (hashFileSize / (1024ULL * 1024ULL))
                                  << " elapsed_s=" << std::fixed << std::setprecision(2) << hashSec
                                  << " mb_s=" << std::setprecision(1)
                                  << (hashSec > 0 ? (hashFileSize / (1024.0 * 1024.0)) / hashSec : 0.0)
                                  << std::endl;
                    }
                    {
                        std::lock_guard<std::mutex> lock(hashResultMu);
                        localHashes[task.relPath] = hash;
                    }
                } catch (...) {
                    {
                        std::lock_guard<std::mutex> lock(hashResultMu);
                        localHashFailed.insert(task.relPath);
                    }
                }
                localHashInFlight.fetch_sub(1, std::memory_order_relaxed);
                {
                    std::lock_guard<std::mutex> lock(fallbackReadyMu);
                    fallbackReadyQueue.push_back(task.relPath);
                }
            }
        });
    }

    bool manifestDone = false;
    std::deque<FileEntry> delayedCompareEntries;

    size_t enumerated = 0;
    size_t compared = 0;
    size_t unchanged = 0;
    size_t failed = 0;
    size_t transferred = 0;
    size_t deleted = 0;
    size_t fallbackCount = 0;
    size_t fallbackResolved = 0;
    size_t hashRequestsSent = 0;
    size_t hashResponsesReceived = 0;
    // hash in-flight cap: RTT-adaptive on WAN (breaks the legacy 8192 ceiling, FR-02/AC-02),
    // byte-for-byte the legacy clamp on LAN/metro (HC-04). See ComputeHashInflightDepth.
    const size_t maxInFlightHashRequests = wanTune.maxInFlightHashRequests;
    size_t hashInflightPeak = 0;        // observability (NFR-07 / AC-12 / AC-02)
    size_t deltaSigInFlight = 0;        // BlockSigRequests sent but not yet answered (WAN gate)
    size_t deltaSigInflightPeak = 0;    // observability (NFR-07 / AC-12)
    // --- AC-12 / NFR-07 acceptance observability (reviewer B-02 / B-03) ---
    uint64_t manifestTotalBytes = 0;             // sum of remote file sizes (AC-12 total bytes)
    std::array<uint64_t, 6> smallFileSizeHist{}; // <4K /4-16K /16-64K /64-256K /256K-1M />=1M
    uint64_t blockSigWaitTotalUs = 0;            // sum of per-file BlockSig wait (AC-04)
    size_t blockSigWaitCount = 0;                // files that completed a BlockSig round trip
    std::unordered_map<std::string, std::chrono::steady_clock::time_point> deltaSigSentAt;
    std::array<uint64_t, 32> ctrlLatencyHistUs{};  // ctrl-msg enqueue->send latency hist (AC-07)
    double maxCtrlGapSec = 0.0;                  // longest stall with no ctrl event (AC-08)
    auto lastCtrlEventAt = std::chrono::steady_clock::now();
    // Log2 histogram bucketing (bucket i covers [2^i, 2^(i+1)) microseconds, clamped to 31).
    auto histAddUs = [](std::array<uint64_t, 32>& hist, uint64_t us) {
        unsigned b = 0;
        while (b < 31 && (us >> (b + 1)) != 0) {
            ++b;
        }
        ++hist[b];
    };
    // Conservative P95 estimate from a log2 histogram: upper edge of the bucket where the
    // cumulative count first reaches 95%.
    auto histP95Us = [](const std::array<uint64_t, 32>& hist) -> uint64_t {
        uint64_t total = 0;
        for (uint64_t c : hist) {
            total += c;
        }
        if (total == 0) {
            return 0;
        }
        const uint64_t target = (total * 95 + 99) / 100;  // ceil(0.95 * total)
        uint64_t cum = 0;
        for (unsigned b = 0; b < hist.size(); ++b) {
            cum += hist[b];
            if (cum >= target) {
                return (b >= 31) ? (uint64_t{1} << 31) : (uint64_t{1} << (b + 1));
            }
        }
        return uint64_t{1} << 31;
    };
    // Mark a control-plane completion event (hash/BlockSig response, manifest entry): refresh
    // the watchdog (AC-08). The 5s judgement itself is left to the acceptance driver.
    auto noteCtrlEvent = [&]() {
        lastCtrlEventAt = std::chrono::steady_clock::now();
    };
    constexpr uint8_t kMaxTransferRetries = 3;
    size_t lastEnum = 0;
    size_t lastCompared = 0;
    size_t lastUnchanged = 0;
    size_t lastFailed = 0;
    size_t lastTransferred = 0;
    size_t lastDeleted = 0;
    size_t reservedEntryCapacity = 0;
    using steady_clock = std::chrono::steady_clock;
    const auto stallWarnThreshold = std::chrono::minutes(1);
    auto lastForwardProgressAt = steady_clock::now();
    auto lastStallWarnAt = steady_clock::time_point{};
    size_t lastProgressEnumerated = 0;
    size_t lastProgressCompared = 0;
    size_t lastProgressUnchanged = 0;
    size_t lastProgressFailed = 0;
    size_t lastProgressTransferred = 0;
    size_t lastProgressFallbackResolved = 0;
    size_t lastProgressHashResponses = 0;
    size_t lastProgressCompareHandled = 0;
    size_t lastProgressDirsDone = 0;

    auto ensureEntryReserve = [&](size_t expectedEntries) {
        const size_t need = expectedEntries + (expectedEntries / 2) + 1024;
        if (need <= reservedEntryCapacity) {
            return;
        }
        // CRITICAL: grow capacity GEOMETRICALLY (doubling), not to the exact running
        // count. ensureEntryReserve() is called every ~2048 entries; reserving to a
        // target that creeps just past the current size made unordered_map::reserve()
        // REHASH every container (millions of elements x ~9 maps) every 2048 inserts,
        // i.e. O(N^2) overall -- this was the hard "wall" near 3M entries where
        // enumeration collapsed to a few thousand/sec. Doubling caps total rehashes at
        // O(log N) and makes amortised insertion O(1) again.
        size_t newCapacity = (reservedEntryCapacity == 0) ? size_t{65536} : reservedEntryCapacity;
        while (newCapacity < need) {
            newCapacity *= 2;
        }
        remoteFiles.reserve(newCapacity);
        remoteHashes.reserve(newCapacity);
        hashResolved.reserve(newCapacity);
        hashRequested.reserve(newCapacity);
        scheduledTransfers.reserve(newCapacity);
        transferRetryCounts.reserve(newCapacity);
        remoteDirs.reserve((newCapacity / 4) + 256);
        {
            // localHashes/localHashFailed are also updated by hash worker threads,
            // so reserve must hold the same mutex to avoid concurrent rehash UB.
            std::lock_guard<std::mutex> lock(hashResultMu);
            localHashes.reserve(newCapacity);
            localHashFailed.reserve(newCapacity);
        }
        reservedEntryCapacity = newCapacity;
    };

    // Incoming frames carry their originating connId so the main loop can demux transfer
    // streams per connection (design section 7.5). All lanes share one queue + worker pool.
    // bigfile-write-path-fix: the payload-budget Lease is declared FIRST so destruction
    // frees the payload before the ledger bytes return (same order on every unwind: the
    // queued frames, the manifestBatch, and the recv-thread stack). The custom move
    // assignment restores that order under reuse -- the default member-wise assign would
    // release the old lease while the old payload still holds its memory.
    struct IncomingFrame {
        fc::io::FrameBudget::Lease lease;
        uint32_t connId = 0;
        Frame frame;
        IncomingFrame() = default;
        IncomingFrame(uint32_t cid, Frame&& f, fc::io::FrameBudget::Lease&& l) noexcept
            : lease(std::move(l)), connId(cid), frame(std::move(f)) {}
        IncomingFrame(IncomingFrame&& other) noexcept
            : lease(std::move(other.lease)), connId(other.connId), frame(std::move(other.frame)) {}
        IncomingFrame& operator=(IncomingFrame&& other) noexcept {
            if (this != &other) {
                std::vector<uint8_t>().swap(frame.payload);  // free old payload FIRST
                lease = std::move(other.lease);
                connId = other.connId;
                frame = std::move(other.frame);
            }
            return *this;
        }
    };
    std::mutex incomingMu;
    std::condition_variable incomingDataCv;
    std::deque<IncomingFrame> incomingPriorityFrames;
    std::deque<IncomingFrame> incomingManifestFrames;
    uint64_t incomingQueuedBytes = 0;
    const uint64_t incomingSoftLimitBytes = std::max<uint64_t>(256ULL * 1024ULL * 1024ULL, options.queuedFileSizeBytes);
    // Upper bound on bytes buffered in flight by the async write pool (received but not
    // yet written). This is a jitter-absorbing ceiling, NOT a steady-state working set:
    // when the SSD keeps up, the workers drain faster than data arrives and this is never
    // approached, so making it generous only helps ride out transient write stalls
    // (AV scans, dir-create hiccups) without leaving the transfer pipeline idle. Tied to
    // the incoming soft limit so a single knob scales both, with a 1 GiB floor.
    const uint64_t ioInFlightLimitBytes =
        std::max<uint64_t>(1024ULL * 1024ULL * 1024ULL, incomingSoftLimitBytes / 2);
    auto frameWireBytes = [](const Frame& f) -> uint64_t {
        return 9ULL + static_cast<uint64_t>(f.payload.size());
    };
    auto isManifestFrame = [](MsgType t) -> bool {
        return t == MsgType::ManifestEntry || t == MsgType::ManifestProgress || t == MsgType::ManifestEnd;
    };
    std::atomic<bool> recvStop = false;
    std::atomic<bool> recvClosed = false;
    std::string recvError;
    // v2 (R-02 / gate H-5): main-thread-owned abort latch for the bounded idle watchdog
    // (design section 3.10). Declared INSIDE the while(reconnect session) loop, at the same
    // level as recvStop/recvClosed/recvError, so every session starts with a clean false --
    // hoisting it to RunClient scope would let a previous session's abort pollute the next
    // (healthy) session straight into the reconnect path.
    std::atomic<bool> idleAbort = false;
    // W-03/FR-08 signal: incremented (recv thread) every time recv backpressure actually sleeps, so
    // the active-cap controller can tell whether the receive side stalled during a sampling window.
    std::atomic<uint64_t> backpressureSleepCount{0};
    // bigfile-write-path-fix: hard receive-side payload ledger. Capacity = max(256 MiB,
    // configured queued-file budget), clamped by FrameBudget to its 5 GiB ceiling. Counts
    // ONLY actual payload memory of received frames (incomingQueuedBytes below keeps its
    // old wire-bytes diagnostic meaning); acquired BEFORE the body read via the two-stage
    // RecvFrameHeader/RecvFrameBody split, released by the main loop AFTER it frees the
    // payload. The blocking Acquire has its own mutex/CV (never waits under incomingMu, is
    // not the recv pressure CV). Every receiver-stop site goes through stopReceivers() so
    // each join path observes BOTH recvStop and the budget's stopped latch.
    fc::io::FrameBudget recvBudget(
        std::max<uint64_t>(fc::io::FrameBudget::kDefaultCapacityBytes, options.queuedFileSizeBytes));
    auto stopReceivers = [&]() {
        recvStop.store(true);
        recvBudget.Stop();
        incomingDataCv.notify_all();
    };
    auto applyRecvBackpressure = [&](uint64_t queuedBytesSnapshot) {
        // unbuffered-writes M3/FR-09/FR-10/D-05: throttle recv against the SINGLE budget = network
        // receive queue + write-pool buffered bytes + bytes outstanding in the driver write queue,
        // so disk-write lag (not just network backlog) reins in the receive side. With the switch
        // off driverWriteOutstandingBytes is still maintained by the batch whole-file path; the
        // extra terms only raise pressure when writes genuinely fall behind (bounded sleeps only,
        // control frames keep flowing -> FR-11 / R-03).
        // W-03/FR-09/D-07: pressure and the sleep ladder are extracted into pure functions
        // (ComposeWritePressure / NextWriteBackpressureSleepUs, unit-tested by AC-10). Behaviour is
        // byte-for-byte the previous inline formula; neither the write active cap nor the worker
        // COUNT ever enters either function, so the internal cap adapting never changes backpressure
        // for a given set of byte inputs (FR-09 decoupling).
        const uint64_t pressure = ComposeWritePressure(
            queuedBytesSnapshot, ioInFlightBytes.load(std::memory_order_relaxed),
            driverWriteOutstandingBytes.load(std::memory_order_relaxed));
        const uint32_t sleepUs = NextWriteBackpressureSleepUs(pressure, incomingSoftLimitBytes);
        if (sleepUs == 0) {
            return;
        }
        // W-03/FR-08: record that a sleep happened this window (a deterioration signal for the
        // active-cap controller). The cap / worker count never feed back into `pressure` above.
        backpressureSleepCount.fetch_add(1, std::memory_order_relaxed);
        std::this_thread::sleep_for(std::chrono::microseconds(sleepUs));
    };
    // Per-connection receiver (design section 7.5). One thread per lane, all feeding the SAME
    // shared incoming queues + worker pool. Frames are tagged with the lane's connId so
    // the main loop can demux transfer streams. On failure the lane is marked unhealthy
    // (failover is decided by the main loop); recvClosed is only set when ALL lanes die.
    auto startRecvThread = [&](ClientConnection* conn) {
        conn->recvThread = std::thread([&, conn]() {
            constexpr size_t kRecvManifestBatchFrames = 1024;
            constexpr uint64_t kRecvManifestBatchBytes = 4ULL * 1024ULL * 1024ULL;
            std::vector<IncomingFrame> manifestBatch;
            manifestBatch.reserve(kRecvManifestBatchFrames);
            uint64_t manifestBatchBytes = 0;
            // 59 §3.3 recv-exit classification state: the while loop can only leave
            // normally with recvStop already latched (loop condition), so the default
            // reason is "stop"; the catches below overwrite it for exception exits.
            const char* exitReason = "stop";
            std::string exitErr;
            try {
                auto flushManifestBatch = [&]() {
                    if (manifestBatch.empty()) {
                        return;
                    }
                    uint64_t queuedBytesSnapshot = 0;
                    {
                        std::lock_guard<std::mutex> lock(incomingMu);
                        for (IncomingFrame& mf : manifestBatch) {
                            incomingManifestFrames.push_back(std::move(mf));
                        }
                        incomingQueuedBytes += manifestBatchBytes;
                        queuedBytesSnapshot = incomingQueuedBytes;
                    }
                    incomingDataCv.notify_one();
                    manifestBatch.clear();
                    manifestBatchBytes = 0;
                    applyRecvBackpressure(queuedBytesSnapshot);
                };

                while (!recvStop.load()) {
                    // bigfile-write-path-fix (two-stage receive): decode the header BEFORE any
                    // payload allocation, then reserve the payload bytes in the ledger before
                    // reading the body. Try non-blocking first: a full ledger flushes the
                    // (possibly under-batch) manifest batch once, then blocks -- flushing on
                    // every header would destroy manifest batching throughput.
                    const FrameHeader hdr = RecvFrameHeader(conn->socket);
                    std::optional<fc::io::FrameBudget::Lease> lease =
                        recvBudget.TryAcquire(hdr.payloadLen);
                    if (!lease.has_value()) {
                        flushManifestBatch();
                        lease = recvBudget.Acquire(hdr.payloadLen);
                        if (!lease.has_value()) {
                            break;  // stopped while waiting: exit quietly, nothing allocated
                        }
                    }
                    // Declaration order: the lease BEFORE the frame, so an exception unwinding
                    // this stack frees the payload buffer before the lease returns its bytes.
                    Frame f;
                    try {
                        f = RecvFrameBody(hdr, conn->socket);
                    } catch (...) {
                        lease->Reset();
                        throw;
                    }
                    switch (f.type) {
                        case MsgType::ManifestEntry:
                        case MsgType::ManifestProgress:
                        case MsgType::ManifestEnd:
                        case MsgType::HashResponse:
                        case MsgType::FileChunk:
                        case MsgType::FileEnd:
                        case MsgType::FileError:
                        case MsgType::FileBatchOpen:
                        case MsgType::FileBatchChunk:
                        case MsgType::FileBatchEnd:
                        case MsgType::BlockSigResponse:
                        case MsgType::DeltaRangeChunk:
                        case MsgType::DeltaRangeEnd:
                        case MsgType::DeltaError:
                        case MsgType::FileRangeData:
                        case MsgType::FileRangeEnd:
                        case MsgType::FileRangeError:
                            break;  // legitimately server -> client
                        default: {
                            std::ostringstream os;
                            os << "client received wrong-direction/unknown frame: type="
                               << static_cast<int>(static_cast<uint8_t>(f.type)) << " ("
                               << MsgTypeName(static_cast<uint8_t>(f.type)) << ") streamId="
                               << f.streamId << " payloadLen=" << f.payload.size() << " "
                               << DescribeRecentFrames();
                            throw std::runtime_error(os.str());
                        }
                    }
                    if (isManifestFrame(f.type)) {
                        const bool forceFlush = (f.type == MsgType::ManifestEnd);
                        manifestBatchBytes += frameWireBytes(f);
                        manifestBatch.push_back(
                            IncomingFrame{conn->connId, std::move(f), std::move(*lease)});
                        if (forceFlush || manifestBatch.size() >= kRecvManifestBatchFrames ||
                            manifestBatchBytes >= kRecvManifestBatchBytes) {
                            flushManifestBatch();
                        }
                    } else {
                        flushManifestBatch();
                        uint64_t queuedBytesSnapshot = 0;
                        {
                            std::lock_guard<std::mutex> lock(incomingMu);
                            incomingPriorityFrames.push_back(
                                IncomingFrame{conn->connId, std::move(f), std::move(*lease)});
                            incomingQueuedBytes += frameWireBytes(incomingPriorityFrames.back().frame);
                            queuedBytesSnapshot = incomingQueuedBytes;
                        }
                        incomingDataCv.notify_one();
                        applyRecvBackpressure(queuedBytesSnapshot);
                    }
                }
            } catch (const fc::RecvEof& ex) {
                // 59 §3.3: classify the recv-thread exit. An EOF caused by the LOCAL
                // teardown (recvStop already latched + ShutdownBoth) is "stop"; a genuine
                // remote orderly close is "eof". Failover semantics unchanged from the old
                // single catch(std::exception): a real remote EOF while not stopping still
                // marks the lane down (nothing is whitewashed, 474-1480 preserved).
                exitReason = recvStop.load() ? "stop" : "eof";
                exitErr = ex.what();
                if (!recvStop.load()) {
                    conn->downReason = ex.what();
                    conn->healthy.store(false);
                    // Wake the main loop so it can run failover (requeue this lane's files
                    // to healthy lanes, or tear down if this was the last lane).
                    incomingDataCv.notify_all();
                }
            } catch (const std::exception& ex) {
                exitReason = recvStop.load() ? "stop" : "error";
                exitErr = ex.what();
                if (!recvStop.load()) {
                    conn->downReason = ex.what();
                    conn->healthy.store(false);
                    // Wake the main loop so it can run failover (requeue this lane's files
                    // to healthy lanes, or tear down if this was the last lane).
                    incomingDataCv.notify_all();
                }
            }
            // 59 §3.3: exactly ONE exit mark per lane, on every exit path (the while loop
            // only leaves normally with recvStop already true => "stop"). stderr, single
            // line, no payload/password (G-AC7); informational for diagnostics/CI logs,
            // never a test oracle by itself.
            std::cerr << "[recv] exit conn=" << conn->connId
                      << " tid=" << std::this_thread::get_id()
                      << " reason=" << exitReason
                      << " err=\"" << exitErr << "\"" << std::endl;
        });
    };
    for (auto& cptr : pool) {
        startRecvThread(cptr.get());
    }

    uint64_t smallFileBatchThreshold = 1920 * 1024;
    size_t smallBatchMaxFiles = 7680;
    size_t smallBatchMaxBytes = 320ULL * 1024ULL * 1024ULL;
    // Highest batch threshold for which the pending-regular queue has already been fully
    // promoted to batch. rebalanceTransfersTowardBatch only does its O(N) queue rescan
    // when the threshold has risen above this, instead of every single loop iteration.
    uint64_t rebalanceDoneThreshold = smallFileBatchThreshold;
    auto enqueueTransfer = [&](const std::string& rel, bool isRetry) {
        const auto it = remoteFiles.find(rel);
        const bool useBatch = (it != remoteFiles.end() && it->second.fileSize <= smallFileBatchThreshold);
        if (isRetry) {
            if (useBatch) {
                pendingRetryBatchTransfers.push_back(rel);
            } else {
                pendingRetryTransfers.push_back(rel);
            }
        } else {
            if (useBatch) {
                pendingBatchTransfers.push_back(rel);
            } else {
                pendingTransfers.push_back(rel);
            }
        }
    };

    auto scheduleTransfer = [&](const std::string& rel) {
        if (!scheduledTransfers.insert(rel).second) {
            return;
        }
        enqueueTransfer(rel, false);
    };

    // Binary delta (FC7): structured observability for every delta fallback (NFR-04).
    auto deltaFallback = [&](const std::string& rel, const char* reason,
                             uint64_t downloadBytes, uint64_t newFileBytes,
                             const delta::DeltaStats* stats = nullptr) {
        if (debugEnabled || diagnostics) {
            std::cerr << "[delta] fallback rel=" << rel << " reason=" << reason
                      << " downloadBytes=" << downloadBytes
                      << " newFileBytes=" << newFileBytes;
            // DeltaStats (client-local) for perf tuning: present on the BuildPlan-derived
            // fallback (reason=benefit), showing whether the rolling scan early-stopped and
            // how far it scanned before abandoning delta.
            if (stats != nullptr) {
                std::cerr << " early_stopped=" << (stats->earlyStopped ? 1 : 0)
                          << " scanned_bytes=" << stats->scannedBytes
                          << " matched_bytes=" << stats->matchedBytes
                          << " strong_computes=" << stats->strongComputations
                          << " weak_hits=" << stats->weakCandidateHits;
            }
            std::cerr << std::endl;
        }
    };

    // Binary delta gate (binary-delta section 6.2, FR-05~FR-08). Returns true only when the file
    // is admitted into the delta flow (a BlockSigRequest is queued); the caller falls back to
    // scheduleTransfer() on false, with zero side effects (FR-06). Conditions, all required:
    //   G2 deltaEnabled (--delta-min-size>0 and server advertised the capability)
    //   FR-25 not already abandoned this session; not already an in-flight delta
    //   G3 remote fileSize >= deltaMinSizeBytes
    //   G4 local old file exists, is readable, and size > 0 (else new/unreadable -> full path)
    auto tryEnterDelta = [&](const std::string& rel) -> bool {
        if (!deltaEnabled) {
            return false;  // G2 (also the deltaMinSize==0 zero-regression bypass)
        }
        if (deltaAbandoned.contains(rel) || deltaStates.contains(rel) ||
            deltaSigRequested.contains(rel)) {
            return false;
        }
        const auto it = remoteFiles.find(rel);
        if (it == remoteFiles.end() || it->second.fileSize < options.deltaMinSizeBytes) {
            return false;  // G3
        }
        const fs::path abs = JoinRel(options.rootDir, rel);
        std::error_code ec;
        if (!fs::exists(abs, ec) || ec) {
            return false;  // G4: brand-new file -> existing full path (FR-07), no reason log
        }
        const uint64_t localSize = static_cast<uint64_t>(fs::file_size(abs, ec));
        if (ec || localSize == 0) {
            return false;  // empty/new -> full path (FR-07)
        }
        {
            std::ifstream probe(abs, std::ios::binary);
            if (!probe) {
                deltaFallback(rel, "old_unreadable", 0, it->second.fileSize);  // FR-08 / AC-12
                return false;
            }
        }
        DeltaFileState st;
        st.newFileBytes = it->second.fileSize;
        deltaStates.emplace(rel, std::move(st));
        pendingDeltaSigRequests.push_back(rel);
        return true;
    };

    auto markTransferFailed = [&](const std::string& rel) {
        ++compared;
        ++failed;
        if (debugEnabled) {
            std::cerr << "[debug][client] transfer_failed path=" << rel << std::endl;
        }
    };

    auto retryOrFail = [&](const std::string& rel) {
        uint8_t& retries = transferRetryCounts[rel];
        if (retries < kMaxTransferRetries) {
            ++retries;
            if (debugEnabled) {
                std::cerr << "[debug][client] transfer_retry path=" << rel
                          << " attempt=" << static_cast<uint32_t>(retries)
                          << "/" << static_cast<uint32_t>(kMaxTransferRetries)
                          << std::endl;
            }
            // Observable requeue (AC-018 / design section 11): a file/batch entry put back into the
            // pending pool for redistribution to a healthy lane (the dead lane's connId is
            // reported by the adjacent "[mp] conn_down ... requeued_files=" line).
            if (debugEnabled) {
                std::cout << "[mp] requeue sessionId=" << sessionId << " path=" << rel
                          << " attempt=" << static_cast<uint32_t>(retries)
                          << "/" << static_cast<uint32_t>(kMaxTransferRetries) << std::endl;
            }
            enqueueTransfer(rel, true);
        } else {
            markTransferFailed(rel);
            transferRetryCounts.erase(rel);
        }
    };

    auto refreshSmallBatchTuning = [&]() {
        const size_t backlogBatch = pendingBatchTransfers.size() + pendingRetryBatchTransfers.size();
        const size_t backlogRegular = pendingTransfers.size() + pendingRetryTransfers.size();
        const size_t backlog = backlogBatch + backlogRegular;
        uint64_t threshold = 1920 * 1024;
        size_t maxFiles = 7680;
        size_t maxBytes = 320ULL * 1024ULL * 1024ULL;

        if (backlog > 120000) {
            threshold = 5120 * 1024;
            maxFiles = 20480;
            maxBytes = 960ULL * 1024ULL * 1024ULL;
        } else if (backlog > 60000) {
            threshold = 3840 * 1024;
            maxFiles = 15360;
            maxBytes = 640ULL * 1024ULL * 1024ULL;
        } else if (backlog > 16000) {
            threshold = 2560 * 1024;
            maxFiles = 10240;
            maxBytes = 480ULL * 1024ULL * 1024ULL;
        } else if (backlog < 1000) {
            threshold = 1280 * 1024;
            maxFiles = 5120;
            maxBytes = 200ULL * 1024ULL * 1024ULL;
        }

        // Low stream mode needs larger per-batch payload to amortize per-file
        // transaction overhead (open/end/mtime) without raising stream count.
        if (streamLimit <= 8) {
            threshold = std::max<uint64_t>(threshold, 3200 * 1024);
            maxBytes = std::max<size_t>(maxBytes, 640ULL * 1024ULL * 1024ULL);
            maxFiles = std::max<size_t>(maxFiles, 12800);
        }

        smallFileBatchThreshold = threshold;
        smallBatchMaxFiles = maxFiles;
        smallBatchMaxBytes = maxBytes;
    };

    auto rebalanceTransfersTowardBatch = [&]() {
        // Reclassify part of regular queues into batch queues based on current
        // dynamic threshold. This fixes early queueing decisions when threshold
        // increases later under heavy backlog.
        auto moveEligible = [&](std::deque<std::string>& from, std::deque<std::string>& to, size_t budget) {
            if (from.empty() || budget == 0) {
                return size_t{0};
            }
            std::deque<std::string> remain;
            size_t moved = 0;
            while (!from.empty()) {
                std::string rel = std::move(from.front());
                from.pop_front();
                bool eligible = false;
                const auto it = remoteFiles.find(rel);
                if (it != remoteFiles.end()) {
                    eligible = (it->second.fileSize <= smallFileBatchThreshold);
                }
                if (eligible && moved < budget) {
                    to.push_back(std::move(rel));
                    ++moved;
                } else {
                    remain.push_back(std::move(rel));
                }
            }
            from.swap(remain);
            return moved;
        };

        // Promotion (regular -> batch) is only needed after the threshold INCREASES:
        // entries are classified with the current threshold at enqueue time, so a stable
        // (or shrinking) threshold leaves nothing to move. Skipping the rescan otherwise
        // avoids rebuilding the entire (here ~hundreds of thousands deep) pending queue on
        // every loop iteration, which was burning the single main thread's time and
        // starving manifest ingestion / compare.
        if (smallFileBatchThreshold <= rebalanceDoneThreshold) {
            return;
        }

        // Keep per-loop reclassification bounded.
        const size_t moveBudget = std::max<size_t>(512, smallBatchMaxFiles);
        const size_t moved = moveEligible(pendingTransfers, pendingBatchTransfers, moveBudget);
        const size_t retryBudgetBase = std::max<size_t>(moveBudget / 2, size_t{256});
        const size_t retryBudget = (moved >= retryBudgetBase) ? size_t{0} : (retryBudgetBase - moved);
        const size_t retryMoved = moveEligible(pendingRetryTransfers, pendingRetryBatchTransfers, retryBudget);
        // A pass that promotes nothing means the queues hold no more entries eligible at
        // the current threshold; mark this threshold done so we stop rescanning until it
        // rises again.
        if (moved == 0 && retryMoved == 0) {
            rebalanceDoneThreshold = smallFileBatchThreshold;
        }
    };

    // Lazy directory cache (unify-probe-extra-shared §4.2): migrated verbatim into
    // fc::DirProbeCache (local_probe.cpp) - the ONE shared probe implementation both
    // this side and FastCheck use. When a compare probe first touches a directory, it
    // is enumerated once (all files' size+mtime in one sequential MFT read) and cached;
    // subsequent probes for files in the same directory hit memory. This avoids both
    // the full-tree pre-scan (too slow on huge slow disks) and the per-file random
    // metadata access (random MFT reads that collapse IOPS under concurrency).
    // Semantics preserved item by item (I-5): lazy, directory-level, shared_mutex
    // double-checked, slow path once per directory, zero-syscall cache hits.
    fc::DirProbeCache dirCache;

    // Compare workers follow logical CPU concurrency (hardware_concurrency),
    // with a small safety floor for low-core machines.
    const uint32_t compareWorkerCount = std::max<uint32_t>(4, workerCount);
    // Keep a deep in-flight window so the compare workers do not run dry while the
    // single main thread is busy ingesting a burst of manifest frames between refills.
    const size_t maxInFlightCompareTasks = std::max<size_t>(8192, static_cast<size_t>(compareWorkerCount) * 256);
    // Compare active cap: starts at full worker count (no throttle on fast disks).
    // Follows the write-cap controller's deterioration/growth signals to throttle
    // concurrent metadata-probe calls on slow disks where parallel metadata queries
    // cause IOPS collapse (observed: 4636 single-thread -> ~486 at 2 threads).
    uint32_t compareActiveCap = compareWorkerCount;
    // Shared compare pipeline (fastcheck-compare-pipeline §5): Fast mode, probe =
    // fc::ProbeLocalFile batch form via dirCache (unify-probe-extra-shared FR-01; the
    // platform mtime representation is unchanged: raw FILETIME ticks on Windows / Unix
    // ns on POSIX, D-04/AC-24), workers wake the main loop via compareResultCv. Declared
    // AFTER clientDriver (§6.4 lifetime): its destructor
    // Stop()+Join()s the workers before clientDriver is destroyed (the compare workers do not touch the
    // driver, but the ordering matches the design's teardown contract). Explicit Stop()/Join() below
    // keep the deterministic teardown order on the clean and catch paths.
    fc::ComparePipelineConfig comparePipelineCfg;
    comparePipelineCfg.mode = CompareMode::Fast;
    comparePipelineCfg.workerCount = compareWorkerCount;
    comparePipelineCfg.batchPop = 32;
    fc::ComparePipeline comparePipeline(
        comparePipelineCfg,
        [&rootDir = options.rootDir, &dirCache](const std::string& rel) {
            return fc::ProbeLocalFile(rootDir, rel, &dirCache);  // batch form (FastClone)
        },
        [&]() { compareResultCv.notify_one(); });
    comparePipeline.SetActiveCap(compareActiveCap);  // initial = full (no throttle)

    // Directory-creation worker pool (see dirTasks declaration). Each worker pops a
    // batch and runs create_directories without holding any lock; concurrent creation
    // of overlapping paths is safe (idempotent, errors swallowed via error_code).
    // create_directories() is latency-bound metadata I/O (often further serialised by an
    // AV/filter driver intercepting each CreateDirectory), so the CPU/disk sit nearly
    // idle while threads block in the kernel. Like the enumeration walk, the lever is
    // CONCURRENCY, not batch size: oversubscribe past the core count to keep many
    // metadata ops in flight at once.
    const uint32_t dirWorkerCount = std::clamp<uint32_t>(workerCount * 2, 4u, 32u);
    constexpr size_t kDirBatchPop = 64;
    std::vector<std::thread> dirWorkers;
    dirWorkers.reserve(dirWorkerCount);
    for (uint32_t i = 0; i < dirWorkerCount; ++i) {
        dirWorkers.emplace_back([&]() {
            std::vector<std::string> batch;
            batch.reserve(kDirBatchPop);
            while (true) {
                batch.clear();
                {
                    std::unique_lock<std::mutex> lock(dirTaskMu);
                    dirTaskCv.wait(lock, [&]() { return dirStop.load() || !dirTasks.empty(); });
                    if (dirStop.load() && dirTasks.empty()) {
                        return;
                    }
                    const size_t take = std::min<size_t>(kDirBatchPop, dirTasks.size());
                    for (size_t j = 0; j < take; ++j) {
                        batch.push_back(std::move(dirTasks.front()));
                        dirTasks.pop_front();
                    }
                }
                for (const std::string& rel : batch) {
                    CreateDirectoriesLong(JoinRel(options.rootDir, rel));
                }
                dirTasksDone.fetch_add(batch.size(), std::memory_order_relaxed);
            }
        });
    }

    // C8: write a whole file through the unified driver (design section 5.4). Sequential 1 MiB write ops
    // with a bounded in-flight window overlap the writes; the driver's win backend pads the final
    // sub-sector tail and restores the exact size with SetEndOfFile, and OPEN_ALWAYS + a full
    // [0,size) overwrite + SetEndOfFile is byte-identical to the former ofstream trunc+write. Blocks
    // until the file is fully written so the surrounding pool's completion accounting is unchanged.
    auto driverWriteWholeFile = [&](const std::string& path,
                                    const std::vector<uint8_t>& data, int64_t mtimeNs) -> bool {
        const uint64_t sz = data.size();
        // unbuffered-writes FR-04/FR-12: express the CLI intent (was hard-coded true) so the switch
        // controls the whole-file batch write too; off => buffered, content/size/mtime unchanged.
        const uint64_t fid =
            clientDriver.openFile(path, fc::io::OpKind::Write, unbufferedWrites, sz);
        if (fid == 0) {
            return false;
        }
        const uint32_t chunk =
            clientDriver.config().chunkBytes == 0 ? (1u << 20) : clientDriver.config().chunkBytes;
        constexpr uint32_t kWindow = 8;  // in-flight write ops per file (bounds resident buffers)
        bool ok = true;
        uint64_t off = 0;
        uint32_t inflight = 0;
        std::vector<fc::io::IoCompletion> comps;
        // Bounded, stop-aware window loop. Only REAL written bytes (Ok completions)
        // renew the clock -- an accepted submit is not write progress. recvStop
        // (session teardown) stops submitting; ioStop (normal shutdown join) does
        // NOT stop it: accepted tasks drain to completion, mirroring the pool's
        // shutdown drain that ignores the active cap.
        fc::io::WriteProgressClock clock{std::chrono::milliseconds(g_idleTimeoutMs)};
        clock.Arm();
        // Loop until every submitted op has been reaped (even after an error): closing while ops are
        // in flight would leak driverWriteOutstandingBytes (FR-09). Stop SUBMITTING new ops on error.
        while (off < sz || inflight > 0) {
            const bool sessionStopping = recvStop.load(std::memory_order_relaxed);
            while (ok && !sessionStopping && off < sz && inflight < kWindow) {
                const uint32_t len = static_cast<uint32_t>(std::min<uint64_t>(chunk, sz - off));
                std::vector<fc::io::IoRequest> one(1);
                one[0].kind = fc::io::OpKind::Write;
                one[0].fileId = fid;
                one[0].offset = off;
                one[0].length = len;
                one[0].userTag = off;
                one[0].data.assign(data.begin() + static_cast<std::ptrdiff_t>(off),
                                   data.begin() + static_cast<std::ptrdiff_t>(off + len));
                if (clientDriver.submit(one) == 0) {
                    break;  // write queue full; drain in-flight below then retry
                }
                driverWriteOutstandingBytes.fetch_add(len, std::memory_order_relaxed);
                off += len;
                ++inflight;
            }
            comps.clear();
            clientDriver.drainCompletionsForFile(fid, comps);
            if (comps.empty() && !sessionStopping) {
                clientDriver.waitForFile(fid, 1000);
                clientDriver.drainCompletionsForFile(fid, comps);
            }
            uint64_t writtenBytes = 0;
            for (const fc::io::IoCompletion& c : comps) {
                if (inflight > 0) {
                    --inflight;
                }
                writtenBytes += (c.status == fc::io::IoStatus::Ok) ? c.transferred : 0;
                driverWriteOutstandingBytes.fetch_sub(c.requested, std::memory_order_relaxed);
                if (c.status != fc::io::IoStatus::Ok || c.transferred != c.requested) {
                    ok = false;
                }
            }
            if (writtenBytes > 0) {
                clock.Observe(writtenBytes);
            }
            if (!ok && inflight == 0) {
                break;  // all submitted ops settled with a failure: settle + close below
            }
            if (sessionStopping && comps.empty()) {
                // Teardown: return WITHOUT closing -- the session catch joins the workers
                // and the driver destructor owns the open handle (cancelling in-flight OS
                // ops is a real, out-of-scope boundary). Unsettled ops additionally raise
                // writeAbort so the main ioResults drain fails the session instead of
                // retrying this path.
                if (inflight > 0) {
                    writeAbort.store(true, std::memory_order_release);
                }
                return false;
            }
            if (clock.Expired() && comps.empty()) {
                // Driver stalled and will not complete in-flight ops: same rule as stop
                // (no close; writeAbort fails the session in the main drain).
                writeAbort.store(true, std::memory_order_release);
                return false;
            }
        }
        // W-01/FR-01/FR-02/B7: on a successful content write, record the mtime so it is stamped on
        // the SAME write handle inside closeFile (no second open of the target). closeFile now
        // returns whether the finalize (SetEndOfFile + SetFileTime) and the handle close all
        // succeeded; fold that into the result so a truncate/mtime/close failure does NOT count as a
        // transferred file (it flows to retryOrFail via ioResults). On a content-write failure we
        // deliberately do NOT set the mtime but still close to release the handle (result ignored).
        if (ok) {
            clientDriver.setWriteModifyTime(fid, mtimeNs);
        }
        const bool closeOk = clientDriver.closeFile(fid);
        return ok && closeOk;
    };

    // Reap + account WRITE completions for ONE driver file handle. Advances `completed`
    // and drops the outstanding-bytes budget by each op's REQUESTED length (the budget
    // is charged on submit, so it is released on request -- original semantics, also for
    // a failed op). Returns the REAL written bytes (Ok completions only) for the callers'
    // progress clocks; a failed completion contributes zero. Latches `writeError` on any
    // non-Ok status (Error/Cancelled/Eof -- also when requested == 0) or short write.
    // Non-blocking; the per-file completion gate loops with waitForFile.
    auto reapDriverWrites = [&](uint64_t fileId, uint32_t& completed, bool& writeError) -> uint64_t {
        if (fileId == 0) {
            return 0;
        }
        std::vector<fc::io::IoCompletion> comps;
        clientDriver.drainCompletionsForFile(fileId, comps);
        uint64_t writtenBytes = 0;
        for (const fc::io::IoCompletion& c : comps) {
            ++completed;
            writtenBytes += (c.status == fc::io::IoStatus::Ok) ? c.transferred : 0;
            driverWriteOutstandingBytes.fetch_sub(c.requested, std::memory_order_relaxed);
            if (c.status != fc::io::IoStatus::Ok || c.transferred != c.requested) {
                writeError = true;
            }
        }
        return writtenBytes;
    };

    // Submit ONE write op, retrying a full write queue until accepted (reaping
    // completions to make room). On accept it charges driverWriteOutstandingBytes
    // (+len) and bumps `submitted`. false = stop, stall, or a reaped write error:
    // the caller's failure path takes over.
    auto submitDriverWrite = [&](uint64_t fileId, uint64_t offset, const uint8_t* src, uint32_t len,
                                 uint32_t& submitted, uint32_t& completed,
                                 bool& writeError) -> bool {
        fc::io::WriteProgressClock clock{std::chrono::milliseconds(g_idleTimeoutMs)};
        clock.Arm();
        std::vector<fc::io::IoRequest> one(1);
        one[0].kind = fc::io::OpKind::Write;
        one[0].fileId = fileId;
        one[0].offset = offset;
        one[0].length = len;
        one[0].userTag = offset;
        one[0].data.assign(src, src + len);
        for (;;) {
            // Stop check BEFORE every attempt: a session teardown must not spin
            // (submit + wait + submit ...) against a full queue while holding the
            // caller's buffer.
            if (ioStop.load(std::memory_order_relaxed) || recvStop.load(std::memory_order_relaxed)) {
                return false;
            }
            if (clientDriver.submit(one) == 1) {
                driverWriteOutstandingBytes.fetch_add(len, std::memory_order_relaxed);
                ++submitted;
                return true;
            }
            // Queue full: reap completions to make room. Only REAL written bytes renew
            // the clock; an accepted submit is not write progress.
            const uint64_t written = reapDriverWrites(fileId, completed, writeError);
            if (written > 0) {
                clock.Observe(written);
            }
            if (writeError) {
                return false;  // reaped write error: stop submitting immediately
            }
            if (clock.Expired()) {
                // No written bytes for the idle limit (0 disables): the driver is
                // stalled; latch the error and let the caller's failure path run.
                writeError = true;
                return false;
            }
            clientDriver.waitForFile(fileId, 20);  // 20 ms: stop/stall flags observed promptly
        }
    };

    // Per-file write completion gate: block until every submitted write for `fileId`
    // has been reaped, so finalize/verify/close never race a still-in-flight write.
    // Returns ONLY when completed >= submitted. On a session stop or a stall with ops
    // still pending it THROWS to the session catch -- a caller must not close the
    // handle or retry the same path while writes are unsettled (the catch joins the
    // workers and the driver destructor owns the still-open handle; cancelling
    // in-flight OS ops is a real, out-of-scope boundary). Main-thread call sites only.
    auto drainFileWritesToCompletion = [&](uint64_t fileId, uint32_t submitted, uint32_t& completed,
                                           bool& writeError) {
        fc::io::WriteProgressClock clock{std::chrono::milliseconds(g_idleTimeoutMs)};
        clock.Arm();
        while (completed < submitted) {
            const uint64_t written = reapDriverWrites(fileId, completed, writeError);
            if (written > 0) {
                clock.Observe(written);
            }
            if (completed >= submitted) {
                break;
            }
            if (ioStop.load(std::memory_order_relaxed) || recvStop.load(std::memory_order_relaxed)) {
                throw std::runtime_error("file writes unsettled at session stop (fileId=" +
                                         std::to_string(fileId) + ")");
            }
            if (clock.Expired()) {
                writeError = true;
                throw std::runtime_error(
                    "file write drain stalled: no written bytes for " +
                    std::to_string(g_idleTimeoutMs) + " ms (fileId=" + std::to_string(fileId) + ")");
            }
            clientDriver.waitForFile(fileId, 20);
        }
    };

    // Async file-write worker pool (see IoWriteTask declaration). W-03/FR-07/NFR-07: the pool is a
    // FIXED max-capacity pool (poolMax = clamp(hw,8,32), ResolveWriteWorkerPoolMax) that provides
    // the physical concurrency ceiling; there is NO public write-worker knob. At any instant only
    // `writeActiveCap` workers may claim a batch (park/unpark gating below); the cap is converged by
    // the internal adaptive controller sampled every 500ms in the main loop (§3.3.3/§3.3.4).
    const uint32_t ioWorkerCount = ResolveWriteWorkerPoolMax(workerCount);
    // Adaptive active cap: how many pool workers may execute a write task at the same instant.
    // Starts at min(kActiveCapInitial, poolMax) and is stored by the main-loop controller.
    std::atomic<uint32_t> writeActiveCap{std::min<uint32_t>(kActiveCapInitial, ioWorkerCount)};
    // Number of workers currently holding an active slot. Guarded by ioTaskMu; a worker may only
    // claim (++) inside the lock when writeActiveWorkers < writeActiveCap, so the cap is never
    // exceeded (D-09). Not touched on the shutdown-drain path (which ignores the cap).
    uint32_t writeActiveWorkers = 0;
    // W-03/FR-08 controller state + running signal totals (main-thread only; sampled every 500ms).
    WriteCapControllerState writeCapState;
    writeCapState.activeCap = writeActiveCap.load(std::memory_order_relaxed);
    uint64_t writeCompletedFilesTotal = 0;
    uint64_t writeCompletedBytesTotal = 0;
    uint64_t writeFailuresTotal = 0;
    double writeLatencyEwmaNs = 0.0;
    WriteCapSample lastCapSampleSnapshot;  // last sampled window signals (for --diag summary, FR-09)
    constexpr size_t kIoBatchPop = 16;
    std::vector<std::thread> ioWorkers;
    ioWorkers.reserve(ioWorkerCount);
    for (uint32_t i = 0; i < ioWorkerCount; ++i) {
        ioWorkers.emplace_back([&]() {
            std::vector<IoWriteTask> batch;
            batch.reserve(kIoBatchPop);
            std::vector<IoWriteResult> results;
            results.reserve(kIoBatchPop);
            // Change 2 (fastcheck-perf-tune, FR-09/FR-13): one per-worker directory cache, reused
            // across batches so repeated writes into the same subtree skip the parent-dir syscalls.
            PerWorkerDirCache dirCache;
            while (true) {
                batch.clear();
                bool claimedSlot = false;
                {
                    std::unique_lock<std::mutex> lock(ioTaskMu);
                    // Wake on stop, or when there is work AND a free active slot (W-03 gating).
                    ioTaskCv.wait(lock, [&]() {
                        return ioStop.load(std::memory_order_relaxed) ||
                               (!ioTasks.empty() &&
                                writeActiveWorkers < writeActiveCap.load(std::memory_order_relaxed));
                    });
                    if (ioStop.load(std::memory_order_relaxed)) {
                        if (ioTasks.empty()) {
                            return;
                        }
                        // Shutdown drain: ignore the active cap so every worker helps empty the
                        // queue and the join never starves on a low cap (do NOT touch the counter).
                    } else {
                        // Predicate guarantees a pending task and a free slot -> claim one.
                        ++writeActiveWorkers;
                        claimedSlot = true;
                    }
                    const size_t take = std::min<size_t>(kIoBatchPop, ioTasks.size());
                    for (size_t j = 0; j < take; ++j) {
                        batch.push_back(std::move(ioTasks.front()));
                        ioTasks.pop_front();
                    }
                }
                results.clear();
                for (IoWriteTask& t : batch) {
                    // C8: the file payload write is issued through the unified disk IO driver
                    // (design section 5.4) instead of an inline ofstream, so all client file-content IO
                    // shares one locus with read/write fairness + backpressure. Bytes and final size
                    // are identical to the former trunc+write path. W-01: mtime is stamped on the same
                    // write handle at close (driverWriteWholeFile takes mtimeNs), so there is no
                    // separate SetFileModifyTime open here anymore.
                    //
                    // Exception safety (mirror the hash worker at line ~1049): driverWriteWholeFile
                    // allocates 1 MiB driver chunks and the EnsureParentDir/JoinRel/PathToUtf8 helpers
                    // can throw std::bad_alloc. An uncaught exception here would std::terminate the
                    // process AND leave ioInFlightBytes/ioOutstanding unbalanced (the task was already
                    // popped but emitted no result), hanging the end-of-sync completion gate. Wrap the
                    // file-write work so an exception becomes a normal write failure (ok=false ->
                    // retryOrFail). The ioInFlightBytes debit + IoWriteResult emit below run on EVERY
                    // path (outside the try) so the budget and outstanding counts never desynchronize;
                    // `results` is reserved (kIoBatchPop) and IoWriteResult move is noexcept, so the
                    // push cannot throw.
                    const uint64_t bytes = static_cast<uint64_t>(t.data.size());
                    bool ok = false;
                    bool fastPath = false;
                    const auto writeStart = std::chrono::steady_clock::now();
                    try {
                        const fs::path abs = JoinRel(options.rootDir, t.relPath);
                        EnsureParentDir(abs, dirCache);  // B6: parent dir for both paths
                        if (ShouldUseSmallFileFastPath(t.data.size())) {
                            // W-05/FR-13: <=256KiB fully-buffered files bypass the driver scheduling /
                            // aligned-bounce / completion-gate and write synchronously, producing a
                            // byte/size/mtime-identical result. On any failure it returns false and
                            // flows to the same retryOrFail path (FR-14). The write-pool buffered-bytes
                            // budget (ioInFlightBytes) still bounds memory, keeping backpressure
                            // equivalent (design section 3.5.3).
                            fastPath = true;
                            ok = WriteSmallFileFastPath(abs, t.data.data(), t.data.size(), t.mtimeNs);
                        } else {
                            ok = driverWriteWholeFile(fc::PathToUtf8(abs), t.data, t.mtimeNs);
                        }
                    } catch (...) {
                        ok = false;  // exception -> treated as a write failure, flows to retryOrFail
                    }
                    const auto writeEnd = std::chrono::steady_clock::now();
                    const double writeSec = std::chrono::duration<double>(writeEnd - writeStart).count();
                    if (writeSec > 1.0) {
                        std::cerr << "[warn][client] slow_write path=" << t.relPath
                                  << " size_mb=" << (bytes / (1024ULL * 1024ULL))
                                  << " elapsed_s=" << std::fixed << std::setprecision(2) << writeSec
                                  << " mb_s=" << std::setprecision(1)
                                  << (writeSec > 0 ? (bytes / (1024.0 * 1024.0)) / writeSec : 0.0)
                                  << " ok=" << (ok ? 1 : 0)
                                  << std::endl;
                    }
                    // bigfile-write-path-fix: free the completed payload allocation BEFORE
                    // returning the bytes to the in-flight budget, so ioInFlightBytes never
                    // under-counts live memory (the old code kept every completed payload
                    // alive in the worker's task object until slot release).
                    std::vector<uint8_t>().swap(t.data);
                    ioInFlightBytes.fetch_sub(bytes, std::memory_order_relaxed);
                    // W-03/FR-08: enqueue->complete latency for the controller (0 enqueue == unset).
                    const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count();
                    const int64_t latencyNs =
                        (t.enqueueSteadyNs != 0) ? (nowNs - t.enqueueSteadyNs) : 0;
                    IoWriteResult r;
                    r.relPath = std::move(t.relPath);
                    r.ok = ok;
                    r.fastPath = fastPath;
                    r.bytes = bytes;
                    r.latencyNs = latencyNs;
                    results.push_back(std::move(r));
                }
                // Release the active slot (normal path only) and wake one parked worker so it can
                // re-check for a free slot; a raised cap / new work is also woken by the controller
                // and dispatchBatchWrite respectively (D-09).
                if (claimedSlot) {
                    std::lock_guard<std::mutex> lock(ioTaskMu);
                    --writeActiveWorkers;
                }
                ioTaskCv.notify_one();
                {
                    std::lock_guard<std::mutex> lock(ioResultMu);
                    for (IoWriteResult& r : results) {
                        ioResults.push_back(std::move(r));
                    }
                }
            }
        });
    }

    auto handleCompareResult = [&](const std::string& relPath, CompareAction action) {
        if (action == CompareAction::TransferNow) {
            // Size-different changed file (e.g. append/insert). delta gate G4 admits it only
            // when a readable local old version exists; brand-new files fall through to full.
            // Large-file block gate (T-largefile-block-multinic §3.2) is tried next: admitted
            // files never enter regularQueue (they fan out as blocks after the H1 hash).
            if (!tryEnterDelta(relPath) && !tryEnterFileRange(relPath)) {
                scheduleTransfer(relPath);
            }
        } else if (action == CompareAction::Skip) {
            ++compared;
            ++unchanged;
        } else {
            if (!hashRequested.contains(relPath)) {
                hashRequested.insert(relPath);
                ++fallbackCount;
                pendingHashRequests.push_back(relPath);
                pendingHashRequestsAt.push_back(std::chrono::steady_clock::now());
            }
        }
        PrintClientCounters(enumerated, compared, unchanged, failed, transferred, deleted, pool.size(), lastEnum, lastCompared, lastUnchanged, lastFailed, lastTransferred, lastDeleted);
    };

    // A SYNCHRONOUS send failure (peer reset mid-sync, e.g. WSA 10054) is just another way
    // a lane dies; treat it exactly like a recvThread failure so failoverScan() requeues its
    // in-flight work to healthy lanes (FR-015) or, once EVERY lane is down, trips recvClosed
    // -> the incomplete-manifest abort path (FR-016 / AC-012). Previously such a send threw
    // out of the main loop and aborted the whole sync fatally instead of going through the
    // reconnect/exit-3 contract. exchange() guarantees only the first writer records the
    // reason, matching the "set once on failure" contract the recvThread uses.
    auto markConnDown = [&](ClientConnection* c, const std::string& reason) {
        if (c->healthy.exchange(false)) {
            c->downReason = reason;
        }
    };

    // Control-plane lane for hash/manifest traffic: the primary if healthy, otherwise the
    // first healthy lane. Each per-connection server session answers HashRequests
    // independently (D-02), so any healthy lane is correct; the response's connId is
    // irrelevant to HashResponse handling.
    auto controlConn = [&]() -> ClientConnection* {
        if (pool[0]->healthy.load()) {
            return pool[0].get();
        }
        for (auto& cptr : pool) {
            if (cptr->healthy.load()) {
                return cptr.get();
            }
        }
        return pool[0].get();
    };

    auto dispatchHashRequests = [&]() {
        ClientConnection* ctrl = controlConn();
        std::vector<Frame> outboundFrames;
        outboundFrames.reserve(256);
        // A failed control-lane send must not be fatal: mark the lane down (FR-016) and stop
        // for this pass. If a healthy lane remains it becomes the new controlConn() next pass;
        // if every lane is down, failoverScan() trips recvClosed and the loop aborts to exit 3.
        auto flushOutbound = [&]() -> bool {
            try {
                SendFrameBatch(ctrl->socket, outboundFrames);
                outboundFrames.clear();
                return true;
            } catch (const std::exception& ex) {
                outboundFrames.clear();
                markConnDown(ctrl, ex.what());
                return false;
            }
        };
        while (!pendingHashRequests.empty() && (hashRequestsSent - hashResponsesReceived) < maxInFlightHashRequests) {
            const std::string rel = pendingHashRequests.front();
            pendingHashRequests.pop_front();
            // Control-plane enqueue->send latency sample (AC-07 / section 3.5).
            if (!pendingHashRequestsAt.empty()) {
                const auto waited = std::chrono::steady_clock::now() - pendingHashRequestsAt.front();
                pendingHashRequestsAt.pop_front();
                histAddUs(ctrlLatencyHistUs, static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(waited).count()));
            }
            ++hashRequestsSent;
            outboundFrames.push_back(Frame{MsgType::HashRequest, 0, EncodeHashRequest(rel)});
            if (!fileRangePendingHash.contains(rel)) {
                // A fallback-hash request also needs the LOCAL hash for comparison. A block-mode
                // H1 prefetch (T-largefile-block-multinic §3.8) needs only the REMOTE hash (the
                // file is downloaded wholesale), so it must NOT enqueue a local hash task: the
                // worker's completion would push rel into fallbackReadyQueue and the fallback
                // machinery would double-schedule a file already managed by fileRangeStates
                // (R-07 isolation).
                std::lock_guard<std::mutex> lock(hashTaskMu);
                hashTaskQueue.push_back(ClientHashTask{rel, JoinRel(options.rootDir, rel)});
                hashTaskCv.notify_one();
            }
            if (outboundFrames.size() >= 256) {
                if (!flushOutbound()) {
                    return;
                }
            }
        }
        if (!outboundFrames.empty()) {
            flushOutbound();
        }
    };

    auto healthyConnCount = [&]() -> size_t {
        size_t n = 0;
        for (auto& cptr : pool) {
            if (cptr->healthy.load()) {
                ++n;
            }
        }
        return n;
    };

    // File-range reserved slots (T-block-lane-quota-and-h1-hash FR-1, design section 3.1.6).
    // The reservation is ONLY live while block mode can actually fan out (user intent allows
    // it + server kCapFileRange + >=2 healthy lanes); otherwise it is 0 and every caller sees
    // the full activeStreamLimit, keeping the block-off / single-NIC behavior byte-for-byte
    // identical to before (AC-08). Lazy evaluation: activeStreamLimit can be halved by the WAN
    // failure-rate backoff (main loop, same thread as every pickConnection call), so the
    // reserved count is recomputed from the CURRENT limit on every pick instead of being
    // snapshotted.
    auto blockModeActive = [&]() -> bool {
        // T-largefile-block-auto-default: the static intent predicate largeFileBlockAllowed()
        // (three-state mode + Auto-with-lane fold, D-03) replaces the old opt-in flag; the
        // objective conditions (server capability + >=2 healthy lanes) are unchanged.
        return options.largeFileBlockAllowed() && serverCapFileRange && (healthyConnCount() >= 2);
    };
    auto reservedSlots = [&]() -> uint32_t {
        if (!blockModeActive()) {
            return 0;
        }
        return ComputeFileRangeReservedSlots(activeStreamLimit);
    };

    // Adaptive connection selection (design section 8): shortest-queue / least-outstanding-requests.
    // Among healthy lanes below the caller's stream cap, pick the one with the fewest in-flight
    // streams (SelectLeastLoadedLane). This is self-correcting on lane speed -- a slow lane holds
    // its streams longer so its inFlight stays high and it stops drawing new work, while a fast
    // lane drains and is refilled -- with no throughput measurement or feedback loop (FR-013 /
    // FR-014). forcePrimary (large files, FR-012) hard-pins to the primary lane.
    //
    // reserveFileRange (T-block-lane-quota-and-h1-hash FR-1, design section 3.1.2): the DEFAULT
    // (true) is for NORMAL streams (batch/regular/delta miss-range) and saturates them at
    // activeStreamLimit - reservedSlots(), leaving the top [limit-reserved, limit) band of each
    // lane unreachable to them. File-range block streams pass reserveFileRange=false and are
    // capped at the full activeStreamLimit, so they can always land in that reserved band even
    // when batch traffic has filled every normal slot (FR-1.4). inFlight stays the single shared
    // per-lane counter -- the reservation only differentiates the admission cap, so failover /
    // release bookkeeping is unchanged (FR-1.3).
    auto pickConnection = [&](bool forcePrimary, bool reserveFileRange = true) -> ClientConnection* {
        const uint32_t laneCap = reserveFileRange
            ? (activeStreamLimit - reservedSlots())
            : activeStreamLimit;
        std::vector<LaneLoad> lanes;
        lanes.reserve(pool.size());
        for (auto& cptr : pool) {
            LaneLoad ld;
            ld.healthy = cptr->healthy.load();
            ld.inFlight = static_cast<uint32_t>(cptr->inFlight);
            // Weighted shortest-queue (aux-weight FR-04): primary stays 1.0, aux lanes share
            // the CLI auxWeight. With the default auxWeight=1.0 every lane is 1.0 -> identical
            // to the legacy least-inFlight policy (FR-06).
            ld.weight = cptr->isPrimary ? 1.0 : options.auxWeight;
            // Manifest bias (aux-weight FR-07/FR-08): while the manifest is still downloading,
            // nudge the primary down by +1 so a little file work can flow to aux first; once
            // manifestDone the bias is gone and ordering returns to pure weighted load.
            uint32_t laneBias = (!manifestDone && cptr->isPrimary) ? 1u : 0u;
            // WAN control-lane soft reservation (design section 3.5, FR-09/10/11): bias the primary up
            // by a full stream count so bulk data prefers aux lanes, leaving pool[0]'s send
            // window for hash/BlockSig control traffic. Bias only reorders -- it never relaxes
            // the streamLimit cap -- so the primary is still used once aux lanes saturate and no
            // bandwidth is wasted. Gated on WAN + >=2 lanes, so LAN ordering is unchanged.
            if (wanControlReserve && cptr->isPrimary) {
                laneBias = std::max<uint32_t>(laneBias, activeStreamLimit);
            }
            ld.bias = laneBias;
            lanes.push_back(ld);
        }
        const int idx = SelectLeastLoadedLane(lanes, laneCap, forcePrimary);
        return (idx >= 0) ? pool[static_cast<size_t>(idx)].get() : nullptr;
    };

    // Large-file block mode admission gate (T-largefile-block-multinic §3.2,
    // AC-01/04/05/07/08). Mirrors the tryEnterDelta layering: admitted files never enter
    // regularQueue; they fan out as blocks via tryStartFileRanges. All conditions required:
    //   block mode allowed by the user's CLI intent (T-largefile-block-auto-default:
    //   three-state largeFileBlockAllowed(), i.e. On, or Auto without --large-file-lane) AND
    //   server advertised kCapFileRange (AC-08)                 AND
    //   remote fileSize >= largeFileThresholdBytes (AC-01/04)   AND
    //   >= 2 healthy lanes (AC-01/05)                           AND
    //   not already abandoned/managed this session (anti-loop).
    // T-block-lane-quota-and-h1-hash FR-2: admission no longer waits for an H1 verify hash
    // (the H1 prefetch forced the server to read every block-admitted large file whole just to
    // hash it). A file whose remote hash is already on hand for free (same-size content change
    // resolved through compare) still gets a content verify at finalize; any other file keeps
    // the all-zero sentinel and finalize falls back to structural validation (write-completion
    // gate + size finalize + atomic rename) -- the same integrity model as the master
    // single-stream path, which never content-verifies either.
    tryEnterFileRange = [&](const std::string& rel) -> bool {
        // Same shared intent predicate as blockModeActive (D-03): largeFileBlockAllowed()
        // folds Auto+lane to not-allowed here, so the two gates can never drift apart.
        if (!options.largeFileBlockAllowed() || !serverCapFileRange) {
            return false;
        }
        if (fileRangeAbandoned.contains(rel) || fileRangeStates.contains(rel) ||
            fileRangePendingHash.contains(rel)) {
            return false;
        }
        const auto it = remoteFiles.find(rel);
        if (it == remoteFiles.end() || it->second.fileSize < options.largeFileThresholdBytes) {
            return false;  // not large -> legacy path (AC-04)
        }
        if (healthyConnCount() < 2) {
            return false;  // single lane -> legacy single-stream path (AC-05)
        }
        FileRangeFileState st;
        st.fileSize = it->second.fileSize;
        auto [itState, inserted] = fileRangeStates.emplace(rel, std::move(st));
        (void)inserted;
        // FR-2: adopt the remote hash only when it is already available for free (compare filled
        // remoteHashes); otherwise verifyHash stays the all-zero sentinel (structural validation
        // at finalize). NO HashRequest prefetch is issued and fan-out is never gated on a hash
        // (fileRangePendingHash is never written any more).
        bool hashReady = false;
        {
            std::lock_guard<std::mutex> lock(hashResultMu);
            const auto hit = remoteHashes.find(rel);
            if (hit != remoteHashes.end()) {
                itState->second.verifyHash = hit->second;
                hashReady = true;
            }
        }
        pendingFileRangePlans.push_back(rel);  // block plan on the next main-loop pass
        if (debugEnabled) {
            std::cout << "[file_range] admit rel=" << rel << " sessionId=" << sessionId
                      << " bytes=" << itState->second.fileSize
                      << " hash_ready=" << (hashReady ? 1 : 0) << std::endl;
        }
        return true;
    };

    // Change 2 (fastcheck-perf-tune, FR-13): directory cache for the two EnsureParentDir call sites
    // that run on the MAIN loop thread only -- tryStartTransfers (single-file download open) and
    // processIncomingFrame (batch zero-byte finalize). Both run exclusively on this thread, so a
    // single shared instance is thread-private (FR-14: no cross-worker sharing, no global lock).
    PerWorkerDirCache mainThreadDirCache;

    auto tryStartTransfers = [&]() {
        auto totalActiveSlots = [&]() -> size_t {
            return activeDownloads.size() + activeBatchDownloads.size();
        };
        auto hasBatchBacklog = [&]() -> bool {
            return !pendingBatchTransfers.empty() || !pendingRetryBatchTransfers.empty();
        };
        // Global in-flight bound = streamLimit per healthy lane (design section 8.3); with the
        // <=8 pool cap this is the R-05 safeguard against fan-out exploding server fds.
        const size_t healthy = std::max<size_t>(1, healthyConnCount());
        const size_t globalSlotCap = static_cast<size_t>(activeStreamLimit) * healthy;
        while (totalActiveSlots() < globalSlotCap) {
            if (ioInFlightBytes.load(std::memory_order_relaxed) > ioInFlightLimitBytes) {
                break;
            }
            bool started = false;
            std::deque<std::string>* batchQueue = nullptr;
            std::deque<std::string>* regularQueue = nullptr;
            if (!pendingBatchTransfers.empty()) {
                batchQueue = &pendingBatchTransfers;
            } else if (!pendingTransfers.empty()) {
                regularQueue = &pendingTransfers;
            } else if (!pendingRetryBatchTransfers.empty()) {
                batchQueue = &pendingRetryBatchTransfers;
            } else if (!pendingRetryTransfers.empty()) {
                regularQueue = &pendingRetryTransfers;
            }

            if (batchQueue != nullptr) {
                // Small-file batches are never "large", so they are distributed across all
                // healthy lanes by throughput weight.
                ClientConnection* conn = pickConnection(false);
                if (conn == nullptr) {
                    break;  // all lanes saturated
                }
                std::vector<std::string> batchPaths;
                batchPaths.reserve(smallBatchMaxFiles);
                size_t batchBytes = 0;
                while (!batchQueue->empty() && batchPaths.size() < smallBatchMaxFiles && batchBytes < smallBatchMaxBytes) {
                    const std::string rel = batchQueue->front();
                    batchQueue->pop_front();
                    batchPaths.push_back(rel);
                    const auto it = remoteFiles.find(rel);
                    if (it != remoteFiles.end()) {
                        batchBytes += static_cast<size_t>(it->second.fileSize);
                    }
                    if (batchBytes >= smallBatchMaxBytes) {
                        break;
                    }
                }
                if (!batchPaths.empty()) {
                    const uint32_t sid = conn->nextStreamId++;
                    const uint64_t key = streamKey(conn->connId, sid);
                    BatchDownloadState batchState;
                    activeBatchDownloads.emplace(key, std::move(batchState));
                    streamToPath.emplace(key, std::string());  // marks lane ownership for failover
                    try {
                        SendFrame(conn->socket, Frame{MsgType::FileBatchOpen, sid, EncodeFileBatchRequest(batchPaths)});
                    } catch (const std::exception& ex) {
                        // The batch header never reached the wire, so this stream holds no
                        // server-acknowledged entries yet and failoverScan() cannot recover
                        // batchPaths from it. Undo the speculative bookkeeping and requeue the
                        // files explicitly (FR-015), then mark the lane down so failoverScan /
                        // the session abort take it from here (FR-016).
                        activeBatchDownloads.erase(key);
                        streamToPath.erase(key);
                        markConnDown(conn, ex.what());
                        for (const std::string& bp : batchPaths) {
                            retryOrFail(bp);
                        }
                        break;
                    }
                    ++conn->inFlight;
                    // Observable link-task allocation (AC-018 / design section 11): which lane a
                    // small-file batch was assigned to, with size and primary flag.
                    if (debugEnabled) {
                        std::cout << "[mp] alloc kind=batch connId=" << conn->connId
                                  << " sessionId=" << sessionId << " stream=" << sid
                                  << " files=" << batchPaths.size() << " bytes=" << batchBytes
                                  << " primary=" << (conn->isPrimary ? 1 : 0) << std::endl;
                    }
                    started = true;
                }
            } else if (regularQueue != nullptr) {
                // Reserve one slot for batch work when batch backlog exists, mirroring the
                // single-link behavior but against the pool-wide cap.
                const size_t reservedBatchSlots = (globalSlotCap > 1 && hasBatchBacklog()) ? 1 : 0;
                if (activeDownloads.size() >= (globalSlotCap - reservedBatchSlots)) {
                    break;
                }
                const std::string rel = regularQueue->front();
                // Route by size: files >= largeFileThreshold may be pinned to the primary link
                // (legacy FR-012); others go to the best-weighted healthy lane (FR-013).
                const auto itMeta = remoteFiles.find(rel);
                const bool isLarge = (itMeta != remoteFiles.end() &&
                                      itMeta->second.fileSize >= options.largeFileThresholdBytes);
                // Large-file lane policy (aux-weight FR-13~FR-16). largeFilePrefersAux is a
                // PREFERENCE only: when true the large file uses normal weighted selection
                // (forcePrimary=false), letting aux be favored via weight without bypassing
                // candidate filtering or the streamLimit cap (FR-17). It never forces aux, so
                // with no surviving aux it naturally falls back to the primary.
                bool largeFilePrefersAux = false;
                switch (options.largeFileLane) {
                    case LargeFileLane::Primary: largeFilePrefersAux = false; break;
                    case LargeFileLane::Aux:     largeFilePrefersAux = true; break;
                    case LargeFileLane::Auto:    largeFilePrefersAux = (options.auxWeight >= 2.0); break;
                }
                const bool forcePrimary = isLarge && !largeFilePrefersAux;  // FR-16
                ClientConnection* conn = pickConnection(forcePrimary);
                if (conn == nullptr) {
                    break;  // no eligible lane right now; leave file queued and retry later
                }
                regularQueue->pop_front();
                const fs::path abs = JoinRel(options.rootDir, rel);
                EnsureParentDir(abs, mainThreadDirCache);
                const uint64_t fileBytes =
                    (itMeta != remoteFiles.end()) ? itMeta->second.fileSize : 0;
                DownloadState d;
                d.relPath = rel;
                // unbuffered-writes FR-05: open the target on the unified driver instead of an
                // ofstream. expectedSize=fileBytes lets the backend truncate to the exact size at
                // close (ofstream-trunc-equivalent); fileId==0 is the former "!d.output" failure.
                d.fileId = clientDriver.openFile(fc::PathToUtf8(abs), fc::io::OpKind::Write,
                                                 unbufferedWrites, fileBytes);
                if (d.fileId == 0) {
                    retryOrFail(rel);
                    PrintClientCounters(enumerated, compared, unchanged, failed, transferred, deleted, pool.size(), lastEnum, lastCompared, lastUnchanged, lastFailed, lastTransferred, lastDeleted);
                } else {
                    const uint32_t sid = conn->nextStreamId++;
                    const uint64_t key = streamKey(conn->connId, sid);
                    d.streamBuf = fc::io::StreamWriteBuffer(
                        clientDriver.config().chunkBytes == 0
                            ? (1u << 20)
                            : clientDriver.config().chunkBytes,
                        /*maxFrameBytes=*/ 64ULL * 1024ULL * 1024ULL);  // server chunk clamp <= 64 MiB
                    activeDownloads.emplace(key, std::move(d));
                    streamToPath.emplace(key, rel);
                    try {
                        SendFrame(conn->socket, Frame{MsgType::FileOpen, sid, EncodeFileOpen(rel)});
                    } catch (const std::exception& ex) {
                        // The activeDownloads/streamToPath entry just added carries rel, so
                        // failoverScan() will requeue it once the lane is marked down
                        // (FR-015 / FR-016). Stop dispatching onto this dead lane.
                        markConnDown(conn, ex.what());
                        break;
                    }
                    ++conn->inFlight;
                    // Observable link-task allocation (AC-018 / design section 11): which lane a
                    // file was assigned to, incl. large-file primary-pin routing (FR-012).
                    if (debugEnabled) {
                        std::cout << "[mp] alloc kind=file connId=" << conn->connId
                                  << " sessionId=" << sessionId << " stream=" << sid
                                  << " path=" << rel << " bytes=" << fileBytes
                                  << " large=" << (isLarge ? 1 : 0)
                                  << " primary=" << (conn->isPrimary ? 1 : 0) << std::endl;
                    }
                }
                started = true;
            }
            if (!started) {
                break;
            }
        }
    };

    // unbuffered-writes FR-05: submit buffered single-file bytes to the driver. Full sector-aligned
    // driver-chunks go first (unbuffered fast path); on FileEnd (`flushTail`) the final sub-chunk
    // tail is flushed too, waiting until accepted. Full chunks are always submitted
    // through the blocking sink; only the sub-chunk tail stays buffered for FileEnd.
    auto pumpDownloadWrites = [&](DownloadState& d, bool flushTail) {
        if (d.fileId == 0) {
            return;
        }
        // Reap PRIOR submits first: a rejected chunk needs reclaimed completions or a
        // full driver queue never frees up. This was the unbounded-buffer failure mode
        // (full chunks stayed buffered while FileChunks kept appending).
        reapDriverWrites(d.fileId, d.completedWrites, d.writeError);
        // Queue-full is retried INSIDE the sink (submitDriverWrite: reap + 20 ms wait +
        // stop check), so a full chunk is never left in the buffer when Pump returns.
        // false = hard error (stop / stall / reaped write error): d.writeError latches
        // and the FileEnd path skips close/retry on this path.
        auto sink = [&](const uint8_t* data, uint32_t len) -> bool {
            const bool accepted =
                submitDriverWrite(d.fileId, d.nextWriteOffset, data, len,
                                  d.submittedWrites, d.completedWrites, d.writeError);
            if (accepted) {
                d.nextWriteOffset += len;
            }
            return accepted;
        };
        if (!d.streamBuf.Pump(sink, flushTail)) {
            d.writeError = true;
        }
    };

    auto finalizeBatchEntry = [&](BatchDownloadEntry& entry) {
        if (entry.finalized) {
            return;
        }
        // W-04/FR-10/FR-12: successful writes (incl. zero-byte files) never reach here anymore -- they
        // are dispatched to the async write pool via completeBatchEntry/dispatchBatchWrite and their
        // compared/transferred counts converge only through the ioResults drain. finalizeBatchEntry
        // is now purely the failure / not-to-write definer, so the main thread performs NO synchronous
        // file create and NO SetFileModifyTime for files that need writing (removes the former
        // zero-byte main-thread finalize).
        if (entry.output.is_open()) {
            entry.output.close();
        }
        if (!entry.serverOk) {
            // Server explicitly reported this entry as unavailable; retrying won't help.
            markTransferFailed(entry.relPath);
            transferRetryCounts.erase(entry.relPath);
        } else {
            retryOrFail(entry.relPath);
        }
        entry.finalized = true;
        PrintClientCounters(enumerated, compared, unchanged, failed, transferred, deleted, pool.size(), lastEnum, lastCompared, lastUnchanged, lastFailed, lastTransferred, lastDeleted);
    };

    // Hand a fully-received file off to the async I/O pool instead of writing it on the
    // main thread. The counters are bumped later, on the main thread, when the worker's
    // result is drained (see the ioResults handling in the main loop).
    auto dispatchBatchWrite = [&](BatchDownloadEntry& entry) {
        IoWriteTask task;
        task.relPath = entry.relPath;
        task.mtimeNs = entry.mtimeNs;
        task.data = std::move(entry.buffer);
        // W-03/FR-08: stamp the dispatch time so the worker reports write completion latency.
        task.enqueueSteadyNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count();
        ioInFlightBytes.fetch_add(task.data.size(), std::memory_order_relaxed);
        ++ioOutstanding;
        {
            std::lock_guard<std::mutex> lock(ioTaskMu);
            ioTasks.push_back(std::move(task));
        }
        ioTaskCv.notify_one();
        entry.finalized = true;
    };

    // Complete a batch entry: ALL successful writes -- including zero-byte files -- go to the async
    // pool (W-04/FR-10). A zero-byte entry has an empty buffer; the worker's write path creates and
    // truncates it to 0 and stamps mtime at close, and the count converges only through ioResults
    // drain (FR-11). Only failures / not-to-write entries take the synchronous finalize path.
    auto completeBatchEntry = [&](BatchDownloadEntry& entry) {
        if (entry.finalized) {
            return;
        }
        // Pure routing (write_path_accounting.h): a server-ok entry -- INCLUDING a zero-byte one --
        // is Dispatched to the async write pool (the only file-creating path), never taken through a
        // synchronous main-thread create (W-04/FR-12/AC-13). Failure / incomplete -> SyncFail.
        switch (RouteBatchEntry(entry.shouldWrite)) {
            case BatchWriteRoute::Dispatch:
                dispatchBatchWrite(entry);
                break;
            case BatchWriteRoute::SyncFail:
                finalizeBatchEntry(entry);
                break;
        }
    };

    auto resolveFallbackIfReady = [&]() {
        std::deque<std::string> readyCandidates;
        {
            std::lock_guard<std::mutex> lock(fallbackReadyMu);
            readyCandidates.swap(fallbackReadyQueue);
        }
        for (const std::string& rel : readyCandidates) {
            if (hashResolved.contains(rel)) {
                continue;
            }
            Hash256 localHash{};
            Hash256 remoteHash{};
            bool remoteHashReady = false;
            bool localHashReady = false;
            bool localFailed = false;
            {
                std::lock_guard<std::mutex> lock(hashResultMu);
                remoteHashReady = remoteHashes.contains(rel);
                if (remoteHashReady) {
                    remoteHash = remoteHashes.at(rel);
                }
                localHashReady = localHashes.contains(rel);
                localFailed = localHashFailed.contains(rel);
                if (localHashReady) {
                    localHash = localHashes.at(rel);
                }
            }
            if (!remoteHashReady || (!localHashReady && !localFailed)) {
                continue;
            }
            // fastcheck pure refactor: diff/same finalization all goes through compare_phase::ClassifyByHash. Here :2157 has
            // already gated out (!localHashReady && !localFailed), so localHashReady must be true; for readability this is
            // equivalent to !localFailed. Semantics match the old (localFailed || !localHashReady || !HashEquals(...)).
            if (ClassifyByHash(!localFailed, localHash, remoteHash) == CompareCategory::Diff) {
                // Same size, content differs: try block-level delta, then large-file block
                // mode (remote hash already on hand from this fallback resolution, so the H1
                // prefetch is free), before a full single-stream download.
                if (!tryEnterDelta(rel) && !tryEnterFileRange(rel)) {
                    scheduleTransfer(rel);
                }
            } else {
                const FileEntry& meta = remoteFiles.at(rel);
                SetFileModifyTime(JoinRel(options.rootDir, rel), meta.mtimeNs);
                ++compared;
                ++unchanged;
            }
            hashResolved.insert(rel);
            ++fallbackResolved;
            PrintClientCounters(enumerated, compared, unchanged, failed, transferred, deleted, pool.size(), lastEnum, lastCompared, lastUnchanged, lastFailed, lastTransferred, lastDeleted);
        }
    };

    auto sweepUnresolvedFallbackIfQuiescent = [&]() {
        if (fallbackResolved >= fallbackCount) {
            return;
        }
        if (!pendingHashRequests.empty()) {
            return;
        }
        if (hashRequestsSent != hashResponsesReceived) {
            return;
        }
        if (localHashInFlight.load(std::memory_order_relaxed) != 0) {
            return;
        }
        std::vector<std::string> unresolved;
        unresolved.reserve(hashRequested.size());
        for (const std::string& rel : hashRequested) {
            if (!hashResolved.contains(rel)) {
                unresolved.push_back(rel);
            }
        }
        if (unresolved.empty()) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(fallbackReadyMu);
            for (const std::string& rel : unresolved) {
                fallbackReadyQueue.push_back(rel);
            }
        }
        resolveFallbackIfReady();

        std::vector<std::string> stillUnresolved;
        stillUnresolved.reserve(unresolved.size());
        for (const std::string& rel : unresolved) {
            if (!hashResolved.contains(rel)) {
                stillUnresolved.push_back(rel);
            }
        }
        if (stillUnresolved.empty()) {
            return;
        }

        for (const std::string& rel : stillUnresolved) {
            if (hashResolved.contains(rel)) {
                continue;
            }
            // Fail-safe: if fallback cannot make progress in a fully quiescent state,
            // force transfer to guarantee forward progress and avoid infinite stall.
            scheduleTransfer(rel);
            hashResolved.insert(rel);
            ++fallbackResolved;
            std::cerr << "[warn][client] fallback_force_transfer path=" << rel << std::endl;
            PrintClientCounters(enumerated, compared, unchanged, failed, transferred, deleted, pool.size(),
                                lastEnum, lastCompared, lastUnchanged, lastFailed, lastTransferred, lastDeleted);
        }
    };

    // Block-mode H1 hash backstop (T-largefile-block-multinic §3.8, R-08): when every
    // dispatched HashRequest has been answered (fully quiescent control plane) yet a rel is
    // still hash-pending, its request/response was LOST (e.g. a send-side frame drop), so it
    // will never resolve. Never wait forever: abandon block mode and fall back to the
    // single-stream path. A merely SLOW server-side hash keeps the request in flight
    // (sent != received) and does NOT trip this sweep; a lane-down mid-wait is covered by
    // the failoverScan re-request hook (mirrors the delta-sig requeue).
    // FR-2 (T-block-lane-quota-and-h1-hash, design D-04): fileRangePendingHash is never
    // written any more, so this sweeper returns at the first check and is unreachable dead
    // code. Kept deliberately (minimal diff / clean revert); removal is a separate follow-up.
    auto sweepFileRangePendingHashIfQuiescent = [&]() {
        if (fileRangePendingHash.empty()) {
            return;
        }
        if (!pendingHashRequests.empty()) {
            return;
        }
        if (hashRequestsSent != hashResponsesReceived) {
            return;
        }
        const std::vector<std::string> lost(fileRangePendingHash.begin(),
                                            fileRangePendingHash.end());
        for (const std::string& rel : lost) {
            fileRangePendingHash.erase(rel);
            auto itS = fileRangeStates.find(rel);
            if (itS != fileRangeStates.end()) {
                // No temp was opened and no block was fanned out yet (the plan runs only
                // after the hash lands), so there is nothing to clean up.
                fileRangeStates.erase(itS);
            }
            fileRangeAbandoned.insert(rel);
            std::cerr << "[warn][client] file_range_hash_lost path=" << rel
                      << " -> single-stream fallback" << std::endl;
            scheduleTransfer(rel);
        }
    };

    // Compare-task hand-off is now the pipeline's Enqueue (single-producer buffer, no lock) + Flush
    // (one lock + notify_all for the whole drained batch). enqueueCompareTask/flushCompareDispatch are
    // thin wrappers so the existing call sites stay readable (fastcheck-compare-pipeline §8 extraction).
    auto enqueueCompareTask = [&](const FileEntry& e) { comparePipeline.Enqueue(e); };
    auto flushCompareDispatch = [&]() { comparePipeline.Flush(); };

    // --- Binary delta (FC7) client orchestration (design section 6.1/section 6.7) ---
    auto makeDeltaTempPath = [&](const fs::path& target) -> fs::path {
        static std::atomic<uint64_t> ctr{0};
        const uint64_t n = ctr.fetch_add(1, std::memory_order_relaxed);
#ifdef _WIN32
        const unsigned long pid = static_cast<unsigned long>(GetCurrentProcessId());
#else
        const unsigned long pid = static_cast<unsigned long>(getpid());
#endif
        fs::path p = target;
        p += ".fcdelta." + std::to_string(pid) + "." + std::to_string(n) + ".tmp";
        return p;
    };

    // Shared temp-file finalize tail (T-largefile-block-multinic §3.4 FinalizeTempFile):
    // gate every submitted write to completion, close + size-finalize the temp handle,
    // fsync, run the whole-file XXH3-128 verify read against verifyHash, atomic-rename into
    // place and stamp the manifest mtime. Extracted VERBATIM from finalizeDelta so the delta
    // and large-file block paths share the one verify/rename implementation (§7 regression
    // minimisation). On any failure the temp is removed here and the caller runs its own
    // fallback bookkeeping (reason split: IoFailure vs VerifyFailure).
    //
    // FR-2 sentinel (T-block-lane-quota-and-h1-hash §3.2.3 / D-03): an all-zero verifyHash
    // means "no free server-side hash was on hand at admission" -> the content-hash verify
    // read is skipped entirely and integrity rests on the structural validation (write-
    // completion gate + close-with-size-finalize + fsync + atomic rename + mtime stamp),
    // which is exactly the master single-stream path's integrity model (that path never
    // content-verifies either). CONVENTION (must not be broken by future edits): a real
    // XXH3-128 of any file is never all zero (probability 2^-128), so all-zero unambiguously
    // encodes "no hash available"; no legitimate path may ever store an all-zero hash as a
    // real reference value. Delta callers always pass the real BlockSigResponse hash, so
    // their verify behavior is unchanged.
    auto isZeroFileHash = [](const Hash256& h) -> bool {
        for (uint8_t b : h) {
            if (b != 0) {
                return false;
            }
        }
        return true;
    };
    enum class TempFinalizeResult { Ok, IoFailure, VerifyFailure };
    auto finalizeTempVerifyRename = [&](const std::string& rel, uint64_t& tempFileId,
                                        const fs::path& tempPath, uint32_t submittedWrites,
                                        uint32_t& completedWrites, bool& writeError,
                                        const Hash256& verifyHash) -> TempFinalizeResult {
        // unbuffered-writes FR-08/D-06: gate on every copy + range write completing before the
        // verify read / rename, so the verify never races a still-in-flight write. Then close the
        // temp handle (SetEndOfFile/ftruncate -> exact size, trimming any tail beyond the file).
        drainFileWritesToCompletion(tempFileId, submittedWrites, completedWrites, writeError);
        // W-01: closeFile now returns whether the finalize (ftruncate/SetEndOfFile) + close
        // succeeded; fold it into the temp-write success so a finalize failure falls back to a full
        // download instead of proceeding to verify a truncated/short temp (FR-02/B7). The temp
        // has no recorded mtime (mtime is stamped on the renamed target below), so close does size
        // finalize + handle close only.
        bool closeOk = true;
        if (tempFileId != 0) {
            closeOk = clientDriver.closeFile(tempFileId);
            tempFileId = 0;
        }
        const bool tempWriteOk = !writeError && closeOk;
        if (!tempWriteOk) {
            // A copy/range write failed: discard (the caller falls back to a full download).
            std::error_code rec;
            fs::remove(tempPath, rec);
            return TempFinalizeResult::IoFailure;
        }
        if (!tempPath.empty() && !SyncFileToDisk(tempPath)) {
            std::error_code rec;
            fs::remove(tempPath, rec);
            return TempFinalizeResult::IoFailure;
        }
        const fs::path target = JoinRel(options.rootDir, rel);
        bool verifyOk = false;
        // FR-2 sentinel (see isZeroFileHash above): no free hash -> skip the whole-file verify
        // read and accept on the structural validation alone (write gate + size finalize +
        // rename), the same guarantee the master single-stream path gives.
        const bool hasVerifyHash = !isZeroFileHash(verifyHash);
        if (!hasVerifyHash) {
            verifyOk = true;
        } else
        // C10: stream the reconstructed temp through the unified driver into XXH3 for the verify
        // read, instead of ComputeFileHash's inline read. Same bytes -> identical Hash256, so the
        // verify decision is bit-identical (AC-25).
        try {
            std::error_code szEc;
            const uint64_t verifySize =
                static_cast<uint64_t>(fs::file_size(tempPath, szEc));
            if (szEc) {
                verifyOk = false;
            } else {
                // Change 3d (fastcheck-redundant-syscall-elim, FR-23): reuse the verifySize just
                // read above as the read-open expectedSize so the backend skips the redundant
                // Windows FileSizeOnDisk query. The verify read bytes/decision are unchanged.
                const uint64_t fid = clientDriver.openFile(
                    fc::PathToUtf8(tempPath), fc::io::OpKind::Read, /*unbuffered=*/true, verifySize);
                if (fid == 0) {
                    verifyOk = false;
                } else {
                    bool rerr = false;
                    fc::io::SequentialReader reader(clientDriver, fid, verifySize,
                                                    clientDriver.config().chunkBytes, 4);
                    std::vector<uint8_t> cbuf;
                    size_t cpos = 0;
                    auto src = [&](uint8_t* dst, size_t maxLen) -> size_t {
                        size_t written = 0;
                        while (written < maxLen) {
                            if (cpos < cbuf.size()) {
                                const size_t take =
                                    std::min<size_t>(cbuf.size() - cpos, maxLen - written);
                                std::memcpy(dst + written, cbuf.data() + cpos, take);
                                cpos += take;
                                written += take;
                                continue;
                            }
                            bool okr = true;
                            cbuf.clear();
                            cpos = 0;
                            const uint32_t n = reader.next(cbuf, okr);
                            if (!okr) {
                                rerr = true;
                                break;
                            }
                            if (n == 0) {
                                break;
                            }
                        }
                        return written;
                    };
                    const Hash256 got = ComputeHashFromSource(src);
                    clientDriver.closeFile(fid);
                    verifyOk = !rerr && HashEquals(got, verifyHash);
                }
            }
        } catch (...) {
            verifyOk = false;
        }
        std::error_code rec;
        if (!verifyOk) {
            fs::remove(tempPath, rec);
            return TempFinalizeResult::VerifyFailure;
        }
        bool renamed = false;
#ifdef _WIN32
        renamed = (MoveFileExW(tempPath.wstring().c_str(), target.wstring().c_str(),
                               MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0);
#else
        fs::rename(tempPath, target, rec);
        renamed = !rec;
#endif
        if (!renamed) {
            fs::remove(tempPath, rec);
            return TempFinalizeResult::IoFailure;
        }
        const auto metaIt = remoteFiles.find(rel);
        if (metaIt != remoteFiles.end()) {
            SetFileModifyTime(target, metaIt->second.mtimeNs);
        }
        return TempFinalizeResult::Ok;
    };

    // Reconstruction complete: verify the temp file against the manifest XXH3-128 (FR-23) and
    // either atomic-rename it into place (NFR-05) or discard + abandon delta + full fallback.
    auto finalizeDelta = [&](const std::string& rel) {
        auto it = deltaStates.find(rel);
        if (it == deltaStates.end()) {
            return;
        }
        DeltaFileState& st = it->second;
        const TempFinalizeResult fin =
            finalizeTempVerifyRename(rel, st.tempFileId, st.tempPath, st.submittedWrites,
                                     st.completedWrites, st.writeError, st.verifyHash);
        if (fin == TempFinalizeResult::Ok) {
            ++compared;
            ++transferred;
            ++deltaReconstructed;
            ++driverPathFiles;  // FR-15: delta temp was written via the driver path
            transferRetryCounts.erase(rel);
            // Capture before erase(): `st` is a reference into deltaStates and is dangling
            // after the erase, so the log line must not read it post-erase.
            const uint64_t reconstructedBytes = st.newFileBytes;
            deltaStates.erase(it);
            if (debugEnabled) {
                std::cout << "[delta] reconstructed rel=" << rel << " sessionId=" << sessionId
                          << " bytes=" << reconstructedBytes << std::endl;
            }
        } else {
            // Write/close/fsync/rename failure -> "reconstruct_io" (FR-16); whole-file hash
            // mismatch -> "verify_fail" (FR-24 / AC-08). Both discard + abandon + full fallback.
            deltaFallback(rel,
                          fin == TempFinalizeResult::VerifyFailure ? "verify_fail" : "reconstruct_io",
                          st.newFileBytes, st.newFileBytes);
            deltaAbandoned.insert(rel);
            deltaStates.erase(it);
            // T-largefile-block-multinic follow-up: a delta that reconstructed but failed final
            // verify/rename used to fall back to a single-stream full transfer. Route it through
            // block mode instead when opt-in block is available, so the full retransfer fans out
            // across all NICs.
            if (!tryEnterFileRange(rel)) {
                scheduleTransfer(rel);
            }
        }
        PrintClientCounters(enumerated, compared, unchanged, failed, transferred, deleted, pool.size(),
                            lastEnum, lastCompared, lastUnchanged, lastFailed, lastTransferred, lastDeleted);
    };

    // Large-file block finalize (T-largefile-block-multinic §3.4): all blocks landed (the
    // pendingRanges barrier reached 0) -> drain writes, verify the whole temp against
    // verifyHash when one was on hand for free at admission (FR-2: all-zero sentinel ->
    // structural validation only), atomic-rename + mtime stamp. Any failure abandons block
    // mode for this file this session and falls back to the legacy single-stream whole-file
    // download (the single-stream path's own integrity story guarantees bit-exactness; no
    // per-block retry).
    auto finalizeFileRange = [&](const std::string& rel) {
        auto it = fileRangeStates.find(rel);
        if (it == fileRangeStates.end()) {
            return;
        }
        FileRangeFileState& st = it->second;
        const TempFinalizeResult fin =
            finalizeTempVerifyRename(rel, st.tempFileId, st.tempPath, st.submittedWrites,
                                     st.completedWrites, st.writeError, st.verifyHash);
        if (fin == TempFinalizeResult::Ok) {
            ++compared;
            ++transferred;
            ++driverPathFiles;  // the block temp was written via the driver path
            transferRetryCounts.erase(rel);
            const uint64_t doneBytes = st.fileSize;
            fileRangeStates.erase(it);
            if (debugEnabled) {
                std::cout << "[file_range] done rel=" << rel << " sessionId=" << sessionId
                          << " bytes=" << doneBytes << std::endl;
            }
        } else {
            std::cerr << "[warn][client] file_range_finalize_failed rel=" << rel
                      << " reason="
                      << (fin == TempFinalizeResult::VerifyFailure ? "verify_fail" : "io")
                      << " -> single-stream fallback" << std::endl;
            fileRangeAbandoned.insert(rel);
            fileRangeStates.erase(it);
            scheduleTransfer(rel);
        }
        PrintClientCounters(enumerated, compared, unchanged, failed, transferred, deleted, pool.size(),
                            lastEnum, lastCompared, lastUnchanged, lastFailed, lastTransferred, lastDeleted);
    };

    // Worker-side heavy reconstruct for one BlockSigResponse (runs OFF the main loop, design
    // section 3.4): read the local old file, build the plan, apply the benefit gate (FR-17), pre-write
    // all copy ops to a temp file, and slice the miss ranges. Touches NO shared state -- it
    // only fills a DeltaPlanResult the main loop later applies. Pure plan inputs/outputs are
    // identical to the former synchronous path (FR-08 / NFR-05).
    // Change 2 (fastcheck-perf-tune, FR-13): dirCache is the calling plan worker's per-worker
    // directory cache, threaded in so the delta reconstruction temp-file open reuses it across the
    // many files one worker rebuilds (thread-private; each deltaPlanWorker owns its own instance).
    auto buildDeltaPlanOffloaded = [&](DeltaPlanTask&& task, PerWorkerDirCache& dirCache) -> DeltaPlanResult {
        DeltaPlanResult res;
        res.rel = task.rel;
        res.verifyHash = task.fileHash;
        res.newFileBytes = task.sig.fileSize;
        const fs::path abs = JoinRel(options.rootDir, task.rel);

        // Old-file size is metadata (not driver IO, design section 6) and bounds the streaming window so
        // it never allocates a whole-file buffer (AC-04).
        std::error_code sizeEc;
        const uint64_t oldLen = static_cast<uint64_t>(fs::file_size(abs, sizeEc));
        if (sizeEc) {
            res.ok = false;
            res.fallbackReason = "old_unreadable";
            res.downloadBytes = 0;
            return res;
        }
        // C7: read the old file sequentially through the unified driver instead of ReadWholeFile
        // (AC-01). Driver read-ahead overlaps disk IO with the rolling scan; no whole-file buffer.
        // Change 3d (fastcheck-redundant-syscall-elim, FR-24): reuse oldLen (read above) as the
        // read-open expectedSize so the backend skips the redundant Windows FileSizeOnDisk query.
        const uint64_t oldFileId =
            clientDriver.openFile(fc::PathToUtf8(abs), fc::io::OpKind::Read, /*unbuffered=*/true, oldLen);
        if (oldFileId == 0) {
            res.ok = false;
            res.fallbackReason = "old_unreadable";
            res.downloadBytes = 0;
            return res;
        }

        // unbuffered-writes FR-06/M2: open the reconstruction temp on the unified driver so copy
        // captures ("capture on match", design D-01 A) write straight into it during the SAME scan pass.
        // No manual preallocation: out-of-order copy/range writes land at their exact offsets and
        // closeFile truncates to expectedSize=fileSize (trimming any temp tail beyond the new file,
        // FR-14). copySubmitted/copyCompleted feed the plan worker's own copy-write gate below.
        //
        EnsureParentDir(abs, dirCache);
        const fs::path tmp = makeDeltaTempPath(abs);
        const uint64_t tempFileId = clientDriver.openFile(
            fc::PathToUtf8(tmp), fc::io::OpKind::Write, unbufferedWrites, task.sig.fileSize);
        bool ioOk = (tempFileId != 0);
        uint32_t copySubmitted = 0;
        uint32_t copyCompleted = 0;
        bool copyWriteError = false;

        bool readErr = false;
        fc::io::SequentialReader reader(clientDriver, oldFileId, oldLen,
                                        clientDriver.config().chunkBytes, 8);
        std::vector<uint8_t> chunkBuf;
        size_t chunkPos = 0;
        delta::ByteSource src = [&](uint8_t* dst, size_t maxLen) -> size_t {
            size_t written = 0;
            while (written < maxLen) {
                if (chunkPos < chunkBuf.size()) {
                    const size_t take =
                        std::min<size_t>(chunkBuf.size() - chunkPos, maxLen - written);
                    std::memcpy(dst + written, chunkBuf.data() + chunkPos, take);
                    chunkPos += take;
                    written += take;
                    continue;
                }
                bool ok = true;
                chunkBuf.clear();
                chunkPos = 0;
                const uint32_t n = reader.next(chunkBuf, ok);
                if (!ok) {
                    readErr = true;  // genuine read error -> treat as unreadable (bit-identical to
                    break;           // the old ReadWholeFile==false path)
                }
                if (n == 0) {
                    break;  // clean EOF
                }
            }
            return written;
        };
        // Capture each matched full block's live window bytes and write the copy straight to temp
        // (design D-01 A). The bytes are identical to oldData[srcOffsetOld .. +len), so the temp
        // content stays bit-identical to the former ReadWholeFile+BuildPlan path.
        delta::CopyCapturedFn onCopy = [&](uint64_t /*srcOffsetOld*/, uint64_t destOffsetNew,
                                           uint32_t len, const uint8_t* windowBytes) {
            if (!ioOk || len == 0) {
                return;
            }
            // Submit the copy bytes to the temp at their dest offset (blocking so no copy is lost).
            // Unaligned middle fragments fall back to a buffered exact-length write in the backend
            // (D-03) -- adjacent bytes are never clobbered, so the temp stays bit-identical.
            submitDriverWrite(tempFileId, destOffsetNew, windowBytes, len,
                              copySubmitted, copyCompleted, copyWriteError);
        };

        const delta::DeltaPlan plan =
            delta::BuildPlanStreaming(task.sig, oldLen, src, {}, onCopy);
        res.stats = plan.stats;
        res.downloadBytes = plan.downloadBytes;
        res.newFileBytes = plan.newFileBytes;
        clientDriver.closeFile(oldFileId);

        // Reap every copy write before handing the temp to the main loop (section 3.5): the copy phase is
        // fully drained here so finalize only has to gate the range writes. A copy write error is a
        // reconstruct_io fallback (FR-16), same as the former ofstream write-failure path.
        if (tempFileId != 0) {
            drainFileWritesToCompletion(tempFileId, copySubmitted, copyCompleted, copyWriteError);
        }
        if (copyWriteError) {
            ioOk = false;
        }

        auto discardTemp = [&]() {
            if (tempFileId != 0) {
                clientDriver.closeFile(tempFileId);
            }
            std::error_code rec;
            fs::remove(tmp, rec);
        };
        if (readErr) {
            discardTemp();
            res.ok = false;
            res.fallbackReason = "old_unreadable";
            res.downloadBytes = 0;
            return res;
        }
        if (delta::BenefitRejected(plan.downloadBytes, plan.newFileBytes)) {
            discardTemp();
            res.ok = false;
            res.fallbackReason = "benefit";  // FR-19 / AC-07
            res.benefitRejected = true;
            return res;
        }
        if (!ioOk) {
            discardTemp();
            res.ok = false;
            res.fallbackReason = "reconstruct_io";
            return res;
        }
        // Slice large misses so multiple lanes can fetch one file's regions in parallel.
        const uint64_t sliceLen = std::min<uint64_t>(
            static_cast<uint64_t>(effectiveChunkSize) * 8, 0xFFFFFFFFull);
        for (const delta::MissOp& m : plan.misses) {
            uint64_t off = m.destOffsetNew;
            uint64_t remaining = m.len;
            while (remaining > 0) {
                const uint32_t take = static_cast<uint32_t>(std::min<uint64_t>(remaining, sliceLen));
                res.ranges.push_back(DeltaRangeTask{task.rel, off, take});
                off += take;
                remaining -= take;
            }
        }
        res.tempPath = tmp;
        res.tempFileId = tempFileId;
        res.submittedWrites = copySubmitted;
        res.completedWrites = copyCompleted;
        res.writeError = copyWriteError;
        res.ok = true;
        return res;
    };

    // Main-thread application of one finished plan (design section 3.4): mutate deltaStates, hand the
    // pre-written temp + ranges to the transfer machinery, or fall back. Mirrors the former
    // synchronous tail of beginDeltaReconstruct exactly.
    auto applyDeltaPlanResult = [&](DeltaPlanResult& res) {
        auto itState = deltaStates.find(res.rel);
        if (itState == deltaStates.end()) {
            // File abandoned (e.g. DeltaError) while the plan was building: close the temp handle
            // (the worker already drained its copy writes) and discard the temp file.
            if (res.tempFileId != 0) {
                clientDriver.closeFile(res.tempFileId);
                res.tempFileId = 0;
            }
            if (!res.tempPath.empty()) {
                std::error_code rec;
                fs::remove(res.tempPath, rec);
            }
            return;
        }
        if (!res.ok) {
            // On fallback the worker's temp handle (if opened) is closed by buildDeltaPlanOffloaded's
            // discardTemp for its own error paths; a not-ok result that still carries a live handle
            // (shouldn't normally happen) is closed here to avoid a driver handle leak.
            if (res.tempFileId != 0) {
                clientDriver.closeFile(res.tempFileId);
                res.tempFileId = 0;
            }
            deltaFallback(res.rel, res.fallbackReason.c_str(), res.downloadBytes, res.newFileBytes,
                          res.benefitRejected ? &res.stats : nullptr);
            deltaAbandoned.insert(res.rel);
            deltaStates.erase(itState);
            // T-largefile-block-multinic follow-up: a delta that cannot help (too-different /
            // early-stop / IO error) used to fall back to a single-stream full transfer. Route it
            // through block mode instead when opt-in block is available (>=2 lanes +
            // --large-file-block + server capability), so the full retransfer still fans out across
            // all NICs instead of being pinned to one lane.
            if (!tryEnterFileRange(res.rel)) {
                scheduleTransfer(res.rel);
            }
            return;
        }
        DeltaFileState& st = itState->second;
        st.verifyHash = res.verifyHash;
        st.newFileBytes = res.newFileBytes;
        st.tempPath = res.tempPath;
        // Adopt the worker's still-open temp handle + copy-write counts; range writes continue on
        // the same handle (FR-07). submitted==completed here (copy phase drained by the worker).
        st.tempFileId = res.tempFileId;
        st.submittedWrites = res.submittedWrites;
        st.completedWrites = res.completedWrites;
        st.writeError = res.writeError;
        res.tempFileId = 0;  // ownership moved to the delta state
        const uint32_t rangeCount = static_cast<uint32_t>(res.ranges.size());
        for (DeltaRangeTask& r : res.ranges) {
            pendingDeltaRanges.push_back(std::move(r));
        }
        st.pendingRanges = rangeCount;
        if (debugEnabled) {
            std::cout << "[delta] plan rel=" << res.rel << " sessionId=" << sessionId
                      << " newBytes=" << res.newFileBytes << " downloadBytes=" << res.downloadBytes
                      << " ranges=" << rangeCount
                      << " scanned_bytes=" << res.stats.scannedBytes
                      << " matched_bytes=" << res.stats.matchedBytes
                      << " strong_computes=" << res.stats.strongComputations
                      << " weak_hits=" << res.stats.weakCandidateHits
                      << " early_stopped=" << (res.stats.earlyStopped ? 1 : 0) << std::endl;
        }
        if (rangeCount == 0) {
            finalizeDelta(res.rel);  // 100% match: copies already cover the whole file (AC-03)
        }
    };

    // Send queued BlockSigRequests on the control lane (binary-delta section 6.1). On send failure
    // the lane is marked down and the requests are requeued for a healthy control lane.
    // WAN (design section 3.4, FR-05/06): cap the in-flight BlockSig pipeline at maxInFlightDeltaSig
    // so a single file's RTT is amortized across a deep batch of concurrent files rather than
    // being a per-file fixed wait. maxInFlightDeltaSig == 0 (LAN) keeps the legacy "send the
    // whole queue every pass" behavior, so metro/LAN is unchanged (HC-04). Requests that do not
    // fit this pass stay queued (no correctness loss, FR-08).
    auto pumpDeltaSignatures = [&]() {
        if (pendingDeltaSigRequests.empty()) {
            return;
        }
        ClientConnection* ctrl = controlConn();
        std::vector<Frame> frames;
        std::vector<std::string> batch;
        while (!pendingDeltaSigRequests.empty()) {
            if (maxInFlightDeltaSig != 0 &&
                (deltaSigInFlight + batch.size()) >= maxInFlightDeltaSig) {
                break;  // pipeline full this pass
            }
            std::string rel = pendingDeltaSigRequests.front();
            pendingDeltaSigRequests.pop_front();
            if (!deltaStates.contains(rel)) {
                continue;
            }
            frames.push_back(Frame{MsgType::BlockSigRequest, 0, EncodeBlockSigRequest(rel)});
            batch.push_back(std::move(rel));
        }
        if (frames.empty()) {
            return;
        }
        try {
            SendFrameBatch(ctrl->socket, frames);
            const auto sigSentAt = std::chrono::steady_clock::now();
            for (const std::string& r : batch) {
                deltaSigRequested.insert(r);
                deltaSigSentAt[r] = sigSentAt;  // per-file BlockSig wait start (AC-04)
            }
            deltaSigInFlight += batch.size();
            deltaSigInflightPeak = std::max<size_t>(deltaSigInflightPeak, deltaSigInFlight);
        } catch (const std::exception& ex) {
            markConnDown(ctrl, ex.what());
            for (auto rit = batch.rbegin(); rit != batch.rend(); ++rit) {
                pendingDeltaSigRequests.push_front(*rit);
            }
        }
    };

    // Assign queued miss ranges to healthy lanes (reuses pickConnection weighting; AC-15). The
    // per-lane streamLimit bounds fan-out (pickConnection returns null when all are saturated).
    auto tryStartDeltaRanges = [&]() {
        while (!pendingDeltaRanges.empty()) {
            const DeltaRangeTask& peek = pendingDeltaRanges.front();
            if (!deltaStates.contains(peek.rel)) {
                pendingDeltaRanges.pop_front();  // file abandoned by a sibling range
                continue;
            }
            ClientConnection* conn = pickConnection(false);
            if (conn == nullptr) {
                break;  // all lanes saturated; retry next pass
            }
            DeltaRangeTask task = pendingDeltaRanges.front();
            pendingDeltaRanges.pop_front();
            const uint32_t sid = conn->nextStreamId++;
            const uint64_t k = streamKey(conn->connId, sid);
            DeltaRangeRequest req;
            req.relPath = task.rel;
            req.offset = task.offset;
            req.length = task.length;
            try {
                SendFrame(conn->socket, Frame{MsgType::DeltaRangeOpen, sid, EncodeDeltaRangeOpen(req)});
            } catch (const std::exception& ex) {
                markConnDown(conn, ex.what());
                pendingDeltaRanges.push_front(task);  // re-route to a healthy lane
                break;
            }
            activeDeltaRanges.emplace(k, ActiveDeltaRange{task.rel, task.offset, task.length, 0});
            ++conn->inFlight;
            if (debugEnabled) {
                std::cout << "[mp] alloc kind=delta_range connId=" << conn->connId
                          << " sessionId=" << sessionId << " stream=" << sid
                          << " path=" << task.rel << " offset=" << task.offset
                          << " len=" << task.length
                          << " primary=" << (conn->isPrimary ? 1 : 0) << std::endl;
            }
        }
    };

    // --- Large-file block (file-range) fan-out (T-largefile-block-multinic §3.3) ---

    // H1 hash ready -> open the temp and slice the block plan. The tail block is clamped to
    // fileSize (AC-10); a 0-byte file gets an empty plan and finalizes immediately (AC-11,
    // defensive: the isLarge gate already excludes empty files). closeFile's expectedSize
    // truncates any tail overhang, so a non-multiple tail block never writes out of bounds.
    auto beginFileRangePlan = [&](const std::string& rel) {
        auto itS = fileRangeStates.find(rel);
        if (itS == fileRangeStates.end()) {
            return;  // abandoned/errored while queued
        }
        FileRangeFileState& st = itS->second;
        if (st.tempFileId != 0) {
            return;  // plan already built (duplicate queue entry)
        }
        const fs::path abs = JoinRel(options.rootDir, rel);
        EnsureParentDir(abs, mainThreadDirCache);
        const fs::path tmp = makeDeltaTempPath(abs);  // reuse the delta temp naming convention
        const uint64_t tempFileId = clientDriver.openFile(
            fc::PathToUtf8(tmp), fc::io::OpKind::Write, unbufferedWrites, st.fileSize);
        if (tempFileId == 0) {
            // Temp open failed: abandon block mode, fall back to the single-stream path.
            fileRangeAbandoned.insert(rel);
            fileRangeStates.erase(itS);
            scheduleTransfer(rel);
            return;
        }
        st.tempFileId = tempFileId;
        st.tempPath = tmp;
        const uint64_t blockSize = std::min<uint64_t>(options.largeFileBlockBytes, st.fileSize);
        uint32_t blockCount = 0;
        uint64_t off = 0;
        while (off < st.fileSize) {
            const uint64_t len = std::min<uint64_t>(blockSize, st.fileSize - off);
            pendingFileRanges.push_back(FileRangeTask{rel, off, len});
            off += len;
            ++blockCount;
        }
        st.pendingRanges = blockCount;
        if (debugEnabled) {
            std::cout << "[file_range] plan rel=" << rel << " sessionId=" << sessionId
                      << " bytes=" << st.fileSize << " block=" << blockSize
                      << " blocks=" << blockCount << std::endl;
        }
        if (blockCount == 0) {
            finalizeFileRange(rel);  // empty file: nothing to fetch (AC-11)
        }
    };

    auto pumpFileRangePlans = [&]() {
        while (!pendingFileRangePlans.empty()) {
            const std::string rel = pendingFileRangePlans.front();
            pendingFileRangePlans.pop_front();
            if (!fileRangeStates.contains(rel)) {
                continue;  // abandoned/errored meanwhile
            }
            if (fileRangePendingHash.contains(rel)) {
                continue;  // FR-2: set is never written any more; defensive no-op (design D-04)
            }
            beginFileRangePlan(rel);
        }
    };

    // Assign queued blocks to healthy lanes (mirrors tryStartDeltaRanges; weighted least-load
    // so the blocks spread across ALL healthy lanes -- the multi-NIC aggregation point, AC-01).
    // FR-1 (T-block-lane-quota-and-h1-hash): reserveFileRange=false lets block streams use the
    // FULL activeStreamLimit per lane, so they still get slots from the reserved band
    // [limit-reserved, limit) even when batch traffic has saturated every normal slot
    // (alloc kind=file_range can no longer be starved to 0, FR-1.4/AC-09).
    auto tryStartFileRanges = [&]() {
        while (!pendingFileRanges.empty()) {
            const FileRangeTask& peek = pendingFileRanges.front();
            if (!fileRangeStates.contains(peek.rel)) {
                pendingFileRanges.pop_front();  // file abandoned by a sibling block
                continue;
            }
            if (fileRangePendingHash.contains(peek.rel)) {
                // FR-2: fileRangePendingHash is never written any more, so this is always
                // false; kept as a defensive no-op (design D-04, do not extend).
                break;
            }
            ClientConnection* conn = pickConnection(false, /*reserveFileRange=*/false);
            if (conn == nullptr) {
                break;  // all lanes saturated; retry next pass
            }
            FileRangeTask task = pendingFileRanges.front();
            pendingFileRanges.pop_front();
            const uint32_t sid = conn->nextStreamId++;
            const uint64_t k = streamKey(conn->connId, sid);
            FileRangeOpenReq req;
            req.relPath = task.rel;
            req.offset = task.offset;
            req.length = task.length;
            try {
                SendFrame(conn->socket, Frame{MsgType::FileRangeOpen, sid, EncodeFileRangeOpen(req)});
            } catch (const std::exception& ex) {
                markConnDown(conn, ex.what());
                pendingFileRanges.push_front(task);  // re-route to a healthy lane (AC-03)
                break;
            }
            activeFileRanges.emplace(k, ActiveFileRange{task.rel, task.offset, task.length, 0});
            ++conn->inFlight;
            if (debugEnabled) {
                std::cout << "[mp] alloc kind=file_range connId=" << conn->connId
                          << " sessionId=" << sessionId << " stream=" << sid
                          << " path=" << task.rel << " offset=" << task.offset
                          << " bytes=" << task.length
                          << " primary=" << (conn->isPrimary ? 1 : 0) << std::endl;
            }
        }
    };

    auto processIncomingFrame = [&](uint32_t connId, Frame& frame) {
        // Resolve the originating lane (connId == pool index; pool never reorders). Used
        // for per-connection (connId,streamId) demux and in-flight accounting.
        ClientConnection* conn = (connId < pool.size()) ? pool[connId].get() : nullptr;
        const uint64_t key = streamKey(connId, frame.streamId);
        auto releaseSlot = [&]() {
            if (conn != nullptr && conn->inFlight > 0) {
                --conn->inFlight;
            }
        };
        // A file frame for an unknown (connId,streamId) is a hard desync on a HEALTHY lane,
        // but during failover the lane's recvThread can have queued chunks that arrive after
        // failoverScan() already erased + requeued that lane's streams (FR-015). Those stale
        // frames must be dropped, not treated as a protocol error that aborts the session
        // (FR-016 / AC-011 / AC-012).
        auto staleFromDeadLane = [&]() -> bool {
            return conn == nullptr || !conn->healthy.load();
        };
        if (frame.type == MsgType::ManifestEntry) {
            FileEntry e = DecodeManifestEntry(frame.payload);
            if (e.isDirectory) {
                // Only record the directory during streaming. Physical creation is
                // deferred to the end and limited to file-less ("empty subtree")
                // directories: any directory that contains files is either already
                // present (unchanged files) or created by EnsureParentDir during
                // transfer, so creating every manifest directory here is almost
                // entirely wasted syscalls on a re-sync (and previously throttled
                // enumeration via directory backpressure).
                remoteDirs.insert(e.relativePath);
                return;
            }
            remoteFiles[e.relativePath] = e;
            // enumerated = max(enumerated, receivedFileCount). A late ManifestProgress frame can set
            // enumerated to the server's running total (which already counts files the client has not
            // yet processed); a per-entry ++ on top of that would double-count those files, inflating
            // Enumerated beyond the real file count by however many entries arrive after the last
            // progress frame. Using max against remoteFiles.size() (the received file count) keeps
            // enumerated = max(client received, server estimate) and converges to the true total.
            if (remoteFiles.size() > enumerated) {
                enumerated = remoteFiles.size();
            }
            // AC-12 acceptance metrics: total bytes + small-file size distribution.
            manifestTotalBytes += e.fileSize;
            {
                const uint64_t sz = e.fileSize;
                size_t bucket;
                if (sz < 4ull * 1024) bucket = 0;
                else if (sz < 16ull * 1024) bucket = 1;
                else if (sz < 64ull * 1024) bucket = 2;
                else if (sz < 256ull * 1024) bucket = 3;
                else if (sz < 1024ull * 1024) bucket = 4;
                else bucket = 5;
                ++smallFileSizeHist[bucket];
            }
            // Manifest streaming is a control-plane completion event (AC-08 watchdog).
            noteCtrlEvent();
            if ((enumerated % 2048) == 0) {
                ensureEntryReserve(enumerated + 2048);
            }
            if (comparePipeline.InFlight() >= maxInFlightCompareTasks) {
                delayedCompareEntries.push_back(e);
            } else {
                enqueueCompareTask(e);
            }
            // NOTE: progress is printed once per drained batch in the main loop, not
            // per entry, to keep the manifest hot path free of clock() calls.
        } else if (frame.type == MsgType::ManifestProgress) {
            size_t cursor = 0;
            const uint64_t serverEnumerated = ReadU64(frame.payload, cursor);
            ensureEntryReserve(static_cast<size_t>(serverEnumerated));
            if (serverEnumerated > enumerated) {
                enumerated = static_cast<size_t>(serverEnumerated);
            }
        } else if (frame.type == MsgType::ManifestEnd) {
            manifestDone = true;
            // Phase marker (task ci-integration-test-timeout, design section 3.8.3). This
            // branch runs in processIncomingFrame, which is only ever invoked from the main
            // loop (:4618) -- main thread, so hb.SetStage stays main-thread-only (gate H-7).
            hb.SetStage("manifest_end");
            EmitPhase("manifest_end");
        } else if (frame.type == MsgType::HashResponse) {
            auto value = DecodeHashResponse(frame.payload);
            {
                std::lock_guard<std::mutex> lock(hashResultMu);
                remoteHashes[value.first] = value.second;
            }
            if (fileRangePendingHash.erase(value.first) > 0) {
                // Block-mode H1 prefetch resolved (§3.8): adopt the hash and queue the block
                // plan; deliberately NOT pushed into fallbackReadyQueue (R-07 isolation).
                auto itS = fileRangeStates.find(value.first);
                if (itS != fileRangeStates.end()) {
                    itS->second.verifyHash = value.second;
                    pendingFileRangePlans.push_back(value.first);
                }
            } else if (fileRangeStates.contains(value.first) &&
                       !hashRequested.contains(value.first)) {
                // Late/duplicate H1 response for a pure block-mode file (e.g. the failoverScan
                // re-request after a lane drop): already resolved, keep it out of the fallback
                // machinery (R-07). A file that went through fallback-hash admission has
                // hashRequested set and falls through to the normal fallback queue below.
            } else {
                std::lock_guard<std::mutex> lock(fallbackReadyMu);
                fallbackReadyQueue.push_back(value.first);
            }
            ++hashResponsesReceived;
            noteCtrlEvent();  // HashResponse is a control-plane completion event (AC-08)
        } else if (frame.type == MsgType::FileBatchOpen) {
            auto itBatch = activeBatchDownloads.find(key);
            if (itBatch == activeBatchDownloads.end()) {
                if (staleFromDeadLane()) { return; }
                throw std::runtime_error("Received batch open for unknown stream");
            }
            BatchDownloadState& batch = itBatch->second;
            batch.entries.clear();
            batch.currentIndex = 0;
            std::vector<BatchFileRecord> response = DecodeFileBatchOpenResponse(frame.payload);
            batch.entries.reserve(response.size());
            for (auto& rec : response) {
                BatchDownloadEntry entry;
                entry.relPath = rec.relativePath;
                entry.fileSize = rec.fileSize;
                entry.mtimeNs = rec.mtimeNs;
                entry.serverOk = rec.ok;
                entry.shouldWrite = entry.serverOk;
                // W-04/FR-10/FR-12: the main thread no longer synchronously creates zero-byte files
                // or sets their mtime. A server-unavailable entry is defined now on the failure path
                // (no write); a server-ok zero-byte entry is dispatched to the async write pool
                // (worker creates + truncates to 0 + stamps mtime, count converges via ioResults).
                // Non-zero entries wait for their FileBatchChunk payload.
                if (!entry.serverOk) {
                    finalizeBatchEntry(entry);
                } else if (entry.fileSize == 0) {
                    completeBatchEntry(entry);
                }
                batch.entries.push_back(std::move(entry));
            }
            while (batch.currentIndex < batch.entries.size() &&
                   (batch.entries[batch.currentIndex].finalized || batch.entries[batch.currentIndex].fileSize == 0)) {
                ++batch.currentIndex;
            }
            batch.headerReady = true;
        } else if (frame.type == MsgType::FileBatchChunk) {
            auto itBatch = activeBatchDownloads.find(key);
            if (itBatch == activeBatchDownloads.end()) {
                if (staleFromDeadLane()) { return; }
                throw std::runtime_error("Received batch chunk for unknown stream");
            }
            BatchDownloadState& batch = itBatch->second;
            if (!batch.headerReady) {
                throw std::runtime_error("Received batch chunk before batch open");
            }
            size_t offset = 0;
            while (offset < frame.payload.size()) {
                while (batch.currentIndex < batch.entries.size() &&
                       (batch.entries[batch.currentIndex].finalized || batch.entries[batch.currentIndex].fileSize == 0 ||
                        batch.entries[batch.currentIndex].received >= batch.entries[batch.currentIndex].fileSize)) {
                    if (batch.currentIndex < batch.entries.size() &&
                        !batch.entries[batch.currentIndex].finalized &&
                        batch.entries[batch.currentIndex].received >= batch.entries[batch.currentIndex].fileSize) {
                        completeBatchEntry(batch.entries[batch.currentIndex]);
                    }
                    ++batch.currentIndex;
                }
                if (batch.currentIndex >= batch.entries.size()) {
                    break;
                }
                BatchDownloadEntry& entry = batch.entries[batch.currentIndex];
                const uint64_t remainingForEntry = entry.fileSize - entry.received;
                const size_t available = frame.payload.size() - offset;
                const size_t take = static_cast<size_t>(std::min<uint64_t>(remainingForEntry, static_cast<uint64_t>(available)));
                // Buffer the bytes in memory; the actual disk write happens off-thread in
                // the I/O pool once the file is complete (see dispatchBatchWrite).
                if (entry.shouldWrite) {
                    if (entry.buffer.capacity() == 0 && entry.fileSize > 0) {
                        entry.buffer.reserve(static_cast<size_t>(entry.fileSize));
                    }
                    entry.buffer.insert(entry.buffer.end(),
                                        frame.payload.data() + offset,
                                        frame.payload.data() + offset + take);
                }
                entry.received += take;
                offset += take;
                if (entry.received >= entry.fileSize) {
                    completeBatchEntry(entry);
                    ++batch.currentIndex;
                }
            }
        } else if (frame.type == MsgType::FileBatchEnd) {
            auto itBatch = activeBatchDownloads.find(key);
            if (itBatch == activeBatchDownloads.end()) {
                if (staleFromDeadLane()) { return; }
                throw std::runtime_error("Received batch end for unknown stream");
            }
            BatchDownloadState& batch = itBatch->second;
            for (auto& entry : batch.entries) {
                if (!entry.finalized) {
                    if (entry.received < entry.fileSize) {
                        entry.shouldWrite = false;
                    }
                    // completeBatchEntry routes complete writes through the async pool and
                    // incomplete/failed ones through the synchronous fail path.
                    completeBatchEntry(entry);
                }
            }
            activeBatchDownloads.erase(itBatch);
            streamToPath.erase(key);
            releaseSlot();
        } else if (frame.type == MsgType::FileChunk) {
            auto it = activeDownloads.find(key);
            if (it == activeDownloads.end()) {
                if (staleFromDeadLane()) { return; }
                throw std::runtime_error("Received chunk for unknown stream");
            }
            DownloadState& d = it->second;
            d.streamBuf.Append(frame.payload);
            // Submit full aligned driver-chunks as they accumulate; keep the sub-chunk remainder
            // buffered for the FileEnd tail flush (unbuffered-writes FR-05).
            pumpDownloadWrites(d, /*flushTail=*/false);
        } else if (frame.type == MsgType::FileEnd) {
            auto it = activeDownloads.find(key);
            if (it == activeDownloads.end()) {
                if (staleFromDeadLane()) { return; }
                throw std::runtime_error("Received end for unknown stream");
            }
            DownloadState& d = it->second;
            const std::string rel = d.relPath;
            // Flush the final tail, then gate on every write completing before close/mtime/counter.
            // closeFile truncates to the exact size (ofstream-trunc-equivalent). The drain
            // returns only when every write settled; on stop/stall with writes in flight it
            // throws to the session catch (no close, no same-path retry while unsettled).
            pumpDownloadWrites(d, /*flushTail=*/true);
            drainFileWritesToCompletion(d.fileId, d.submittedWrites, d.completedWrites, d.writeError);
            const bool writeOk = !d.writeError;
            // W-01/FR-01/FR-03: stamp mtime on the still-open write handle (only when content wrote
            // cleanly), then close; closeFile's return folds the SetEndOfFile + SetFileTime + close
            // result into the success decision (FR-02/B7) so a finalize failure does not count.
            if (writeOk) {
                const FileEntry& meta = remoteFiles.at(rel);
                clientDriver.setWriteModifyTime(d.fileId, meta.mtimeNs);
            }
            const bool closeOk = clientDriver.closeFile(d.fileId);
            const bool ok = writeOk && closeOk;
            d.fileId = 0;
            activeDownloads.erase(it);
            streamToPath.erase(key);
            releaseSlot();
            if (ok) {
                ++compared;
                ++transferred;
                ++driverPathFiles;  // FR-15: single-file streaming write completed via the driver
                transferRetryCounts.erase(rel);
            } else {
                // A driver write / finalize failed: do NOT count success; route through the existing
                // retry / delta-fallback machinery (FR-16 / AC-14).
                retryOrFail(rel);
            }
            PrintClientCounters(enumerated, compared, unchanged, failed, transferred, deleted, pool.size(), lastEnum, lastCompared, lastUnchanged, lastFailed, lastTransferred, lastDeleted);
        } else if (frame.type == MsgType::FileError) {
            auto itBatch = activeBatchDownloads.find(key);
            if (itBatch != activeBatchDownloads.end()) {
                for (auto& entry : itBatch->second.entries) {
                    if (!entry.finalized) {
                        entry.shouldWrite = false;
                        finalizeBatchEntry(entry);
                    }
                }
                activeBatchDownloads.erase(itBatch);
                streamToPath.erase(key);
                releaseSlot();
                return;
            }
            auto itPath = streamToPath.find(key);
            auto itDl = activeDownloads.find(key);
            if (itDl != activeDownloads.end()) {
                DownloadState& d = itDl->second;
                d.streamBuf.Clear();
                // Reap any in-flight writes so driverWriteOutstandingBytes balances, then
                // discard. Unsettled-at-stop/stall throws inside the drain (same rule as
                // FileEnd): no close, no same-path retry while ops are in flight.
                drainFileWritesToCompletion(d.fileId, d.submittedWrites, d.completedWrites,
                                            d.writeError);
                clientDriver.closeFile(d.fileId);
                d.fileId = 0;
                activeDownloads.erase(itDl);
            }
            releaseSlot();
            std::string relPath;
            bool hasRelPath = false;
            if (itPath != streamToPath.end()) {
                relPath = itPath->second;
                hasRelPath = true;
                streamToPath.erase(itPath);
            }
            if (hasRelPath && !relPath.empty()) {
                retryOrFail(relPath);
            } else {
                ++compared;
                ++failed;
                if (debugEnabled) {
                    std::cerr << "[debug][client] transfer_failed path=<unknown> stream=" << frame.streamId << std::endl;
                }
            }
            PrintClientCounters(enumerated, compared, unchanged, failed, transferred, deleted, pool.size(), lastEnum, lastCompared, lastUnchanged, lastFailed, lastTransferred, lastDeleted);
        } else if (frame.type == MsgType::BlockSigResponse) {
            BlockSigResponseInfo info = DecodeBlockSigResponse(frame.payload);
            // Account the control-plane round trip (WAN pipeline depth + observability).
            if (deltaSigInFlight > 0) {
                --deltaSigInFlight;
            }
            noteCtrlEvent();  // BlockSigResponse is a control-plane completion event (AC-08)
            // Per-file BlockSig wait accumulation (AC-04 blocksig_wait_us).
            {
                auto itSent = deltaSigSentAt.find(info.relPath);
                if (itSent != deltaSigSentAt.end()) {
                    const auto waited = std::chrono::steady_clock::now() - itSent->second;
                    blockSigWaitTotalUs += static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::microseconds>(waited).count());
                    ++blockSigWaitCount;
                    deltaSigSentAt.erase(itSent);
                }
            }
            // Offload the heavy reconstruct to the worker pool (design section 3.4). Set sigReceived
            // on the main thread so a duplicate response (failover re-request) is ignored and
            // the failover re-request scan never re-queues a file already being planned.
            auto itSt = deltaStates.find(info.relPath);
            if (itSt != deltaStates.end() && !itSt->second.sigReceived) {
                itSt->second.sigReceived = true;
                {
                    std::lock_guard<std::mutex> lock(deltaPlanTaskMu);
                    deltaPlanTaskQueue.push_back(
                        DeltaPlanTask{info.relPath, info.fileHash, std::move(info.sig)});
                }
                deltaPlanInFlight.fetch_add(1, std::memory_order_relaxed);
                deltaPlanTaskCv.notify_one();
            }
        } else if (frame.type == MsgType::DeltaRangeChunk) {
            auto itR = activeDeltaRanges.find(key);
            if (itR == activeDeltaRanges.end()) {
                if (staleFromDeadLane()) { return; }
                throw std::runtime_error("Received delta range chunk for unknown stream");
            }
            ActiveDeltaRange& r = itR->second;
            auto itS = deltaStates.find(r.rel);
            if (itS != deltaStates.end() && itS->second.tempFileId != 0 && !frame.payload.empty()) {
                DeltaFileState& dst = itS->second;
                // unbuffered-writes FR-07: range bytes go to the temp at their dest offset through
                // the driver (blocking submit so none are dropped), then reap to keep the budget
                // tight. Unaligned fragments fall back to a buffered exact-length write (D-03).
                submitDriverWrite(dst.tempFileId, r.destOffset + r.received, frame.payload.data(),
                                  static_cast<uint32_t>(frame.payload.size()),
                                  dst.submittedWrites, dst.completedWrites, dst.writeError);
                reapDriverWrites(dst.tempFileId, dst.completedWrites, dst.writeError);
            }
            r.received += static_cast<uint32_t>(frame.payload.size());
        } else if (frame.type == MsgType::DeltaRangeEnd) {
            auto itR = activeDeltaRanges.find(key);
            if (itR == activeDeltaRanges.end()) {
                if (staleFromDeadLane()) { return; }
                throw std::runtime_error("Received delta range end for unknown stream");
            }
            const std::string rel = itR->second.rel;
            activeDeltaRanges.erase(itR);
            releaseSlot();
            auto itS = deltaStates.find(rel);
            if (itS != deltaStates.end()) {
                if (itS->second.pendingRanges > 0) {
                    --itS->second.pendingRanges;
                }
                if (itS->second.pendingRanges == 0) {
                    finalizeDelta(rel);
                }
            }
        } else if (frame.type == MsgType::DeltaError) {
            // Signature generation or range read failed server-side -> abandon delta and fall
            // back to a single full download (FR-25). The frame may be range-tagged (streamId)
            // or sig-level (streamId 0); resolve rel from either source.
            std::string rel = DecodeDeltaError(frame.payload);
            auto itR = activeDeltaRanges.find(key);
            const bool rangeTagged = (itR != activeDeltaRanges.end());
            if (rangeTagged) {
                rel = itR->second.rel;
                activeDeltaRanges.erase(itR);
                releaseSlot();
            }
            noteCtrlEvent();  // any DeltaError is a control-plane completion event (AC-08, S-11)
            auto itS = deltaStates.find(rel);
            const bool wasManaged = (itS != deltaStates.end()) || deltaSigRequested.contains(rel);
            // B-01: a sig-level DeltaError (no matching active range) is the server's terminal
            // answer to a BlockSigRequest that will NEVER yield a BlockSigResponse, so release
            // its WAN pipeline slot + per-file wait marker exactly like BlockSigResponse would.
            // Without this, deltaSigInFlight leaks once per sig failure; on WAN it climbs to
            // maxInFlightDeltaSig, pumpDeltaSignatures then breaks every pass and the sync wedges
            // (deltaStates never drains -> main loop never exits). Range-tagged errors arrive
            // AFTER the response already settled the count, so only the sig-level path adjusts
            // it; the !sigReceived + erase() guards make a failover-requeued or already-answered
            // signature safe from a double release.
            const bool sigReceived = (itS != deltaStates.end()) && itS->second.sigReceived;
            if (DeltaErrorReleasesSigSlot(rangeTagged, itS != deltaStates.end(), sigReceived) &&
                deltaSigRequested.erase(rel) > 0) {
                if (deltaSigInFlight > 0) {
                    --deltaSigInFlight;
                }
                deltaSigSentAt.erase(rel);
            }
            if (itS != deltaStates.end()) {
                DeltaFileState& dst = itS->second;
                // Reap any in-flight temp writes to balance the budget, then close + remove.
                drainFileWritesToCompletion(dst.tempFileId, dst.submittedWrites, dst.completedWrites,
                                            dst.writeError);
                if (dst.tempFileId != 0) {
                    clientDriver.closeFile(dst.tempFileId);
                    dst.tempFileId = 0;
                }
                std::error_code rec;
                if (!dst.tempPath.empty()) {
                    fs::remove(dst.tempPath, rec);
                }
                deltaStates.erase(itS);
            }
            if (wasManaged && !deltaAbandoned.contains(rel)) {
                deltaAbandoned.insert(rel);
                deltaFallback(rel, "sig_error", 0, 0);
                scheduleTransfer(rel);
            }
        } else if (frame.type == MsgType::FileRangeData) {
            // Large-file block data (T-largefile-block-multinic §3.4): land the bytes at
            // destOffset+received in the temp via the driver (blocking submit so none are
            // dropped), then reap to keep the budget tight. Mirrors DeltaRangeChunk.
            auto itR = activeFileRanges.find(key);
            if (itR == activeFileRanges.end()) {
                if (staleFromDeadLane()) { return; }
                throw std::runtime_error("Received file range data for unknown stream");
            }
            ActiveFileRange& r = itR->second;
            auto itS = fileRangeStates.find(r.rel);
            if (itS != fileRangeStates.end() && itS->second.tempFileId != 0 && !frame.payload.empty()) {
                FileRangeFileState& fst = itS->second;
                submitDriverWrite(fst.tempFileId, r.destOffset + r.received, frame.payload.data(),
                                  static_cast<uint32_t>(frame.payload.size()),
                                  fst.submittedWrites, fst.completedWrites, fst.writeError);
                reapDriverWrites(fst.tempFileId, fst.completedWrites, fst.writeError);
            }
            r.received += static_cast<uint64_t>(frame.payload.size());
        } else if (frame.type == MsgType::FileRangeEnd) {
            auto itR = activeFileRanges.find(key);
            if (itR == activeFileRanges.end()) {
                if (staleFromDeadLane()) { return; }
                throw std::runtime_error("Received file range end for unknown stream");
            }
            const std::string rel = itR->second.rel;
            activeFileRanges.erase(itR);
            releaseSlot();
            auto itS = fileRangeStates.find(rel);
            if (itS != fileRangeStates.end()) {
                // Completion barrier (§3.4): decremented ONLY here (never on Data), so a
                // lane-down block re-send never corrupts the count (AC-03 idempotency).
                if (itS->second.pendingRanges > 0) {
                    --itS->second.pendingRanges;
                }
                if (itS->second.pendingRanges == 0) {
                    finalizeFileRange(rel);
                }
            }
        } else if (frame.type == MsgType::FileRangeError) {
            // Range open/read failed server-side -> abandon block mode for this file this
            // session and fall back to the single-stream whole-file path (§3.2/§3.4). The
            // frame may be range-tagged (streamId) or open-level; resolve rel from either.
            std::string rel = DecodeFileRangeError(frame.payload);
            auto itR = activeFileRanges.find(key);
            if (itR != activeFileRanges.end()) {
                rel = itR->second.rel;
                activeFileRanges.erase(itR);
                releaseSlot();
            }
            noteCtrlEvent();
            fileRangePendingHash.erase(rel);  // defensive: no block-mode hash stays pending
            auto itS = fileRangeStates.find(rel);
            if (itS != fileRangeStates.end()) {
                FileRangeFileState& fst = itS->second;
                // Reap any in-flight temp writes to balance the budget, then close + remove.
                drainFileWritesToCompletion(fst.tempFileId, fst.submittedWrites,
                                            fst.completedWrites, fst.writeError);
                if (fst.tempFileId != 0) {
                    clientDriver.closeFile(fst.tempFileId);
                    fst.tempFileId = 0;
                }
                std::error_code rec;
                if (!fst.tempPath.empty()) {
                    fs::remove(fst.tempPath, rec);
                }
                fileRangeStates.erase(itS);
            }
            // Sibling blocks of the same file still in flight land on dead state and are
            // dropped by the guards above; queued siblings are skipped by tryStartFileRanges'
            // fileRangeStates check. fileRangeAbandoned blocks a block-mode re-entry loop.
            if (!fileRangeAbandoned.contains(rel)) {
                fileRangeAbandoned.insert(rel);
                if (debugEnabled || diagnostics) {
                    std::cerr << "[file_range] error rel=" << rel
                              << " -> single-stream fallback" << std::endl;
                }
                scheduleTransfer(rel);
            }
        } else {
            {
                std::ostringstream os;
                os << "Unexpected frame in client stream loop: type="
                   << static_cast<int>(static_cast<uint8_t>(frame.type)) << " ("
                   << MsgTypeName(static_cast<uint8_t>(frame.type)) << ") streamId="
                   << frame.streamId << " payloadLen=" << frame.payload.size();
                throw std::runtime_error(os.str());
            }
        }
    };

    auto updateStallWatchdog = [&](bool loopHadForwardProgress) {
        const size_t compareHandledNow = compareResultsHandled;
        const size_t dirsDoneNow = dirTasksDone.load(std::memory_order_relaxed);
        const bool countersAdvanced = loopHadForwardProgress ||
                                      (enumerated != lastProgressEnumerated) ||
                                      (compared != lastProgressCompared) ||
                                      (unchanged != lastProgressUnchanged) ||
                                      (failed != lastProgressFailed) ||
                                      (transferred != lastProgressTransferred) ||
                                      (fallbackResolved != lastProgressFallbackResolved) ||
                                      (hashResponsesReceived != lastProgressHashResponses) ||
                                      (compareHandledNow != lastProgressCompareHandled) ||
                                      (dirsDoneNow != lastProgressDirsDone);
        const auto now = steady_clock::now();
        if (countersAdvanced) {
            lastForwardProgressAt = now;
            lastProgressEnumerated = enumerated;
            lastProgressCompared = compared;
            lastProgressUnchanged = unchanged;
            lastProgressFailed = failed;
            lastProgressTransferred = transferred;
            lastProgressFallbackResolved = fallbackResolved;
            lastProgressHashResponses = hashResponsesReceived;
            lastProgressCompareHandled = compareHandledNow;
            lastProgressDirsDone = dirsDoneNow;
            lastStallWarnAt = steady_clock::time_point{};
            return;
        }
        const bool enoughToWarn = (now - lastForwardProgressAt) >= stallWarnThreshold;
        const bool warnCooldownPassed =
            (lastStallWarnAt == steady_clock::time_point{}) || ((now - lastStallWarnAt) >= stallWarnThreshold);
        if (!enoughToWarn || !warnCooldownPassed) {
            return;
        }
        size_t queuedIncomingPriorityFrames = 0;
        size_t queuedIncomingManifestFrames = 0;
        uint64_t queuedIncomingBytes = 0;
        {
            std::lock_guard<std::mutex> lock(incomingMu);
            queuedIncomingPriorityFrames = incomingPriorityFrames.size();
            queuedIncomingManifestFrames = incomingManifestFrames.size();
            queuedIncomingBytes = incomingQueuedBytes;
        }
        const size_t queuedCompareTasks = comparePipeline.QueuedTasks();
        size_t queuedHashTasks = 0;
        {
            std::lock_guard<std::mutex> lock(hashTaskMu);
            queuedHashTasks = hashTaskQueue.size();
        }
        const size_t hashLocalInflight = localHashInFlight.load(std::memory_order_relaxed);
        const size_t compareInflight = comparePipeline.InFlight();
        const size_t hashInflight = hashRequestsSent - hashResponsesReceived;
        const size_t pendingTransfersTotal = pendingTransfers.size() + pendingBatchTransfers.size() +
                                             pendingRetryTransfers.size() + pendingRetryBatchTransfers.size();
        std::string stallClass;
        auto addStallTag = [&](const char* tag) {
            if (!stallClass.empty()) {
                stallClass.push_back('|');
            }
            stallClass += tag;
        };
        const size_t fallbackOpen = fallbackCount - fallbackResolved;
        if (pendingTransfersTotal > 0 || !activeDownloads.empty() || !activeBatchDownloads.empty()) {
            addStallTag("transfer_backlog");
        }
        if (compareInflight > 0 || queuedCompareTasks > 0 || !delayedCompareEntries.empty()) {
            addStallTag("compare_backlog");
        }
        if (fallbackOpen > 0 || hashInflight > 0 || queuedHashTasks > 0 || hashLocalInflight > 0 || !pendingHashRequests.empty()) {
            addStallTag("hash_wait");
        }
        if (hashLocalInflight > 0) {
            addStallTag("hash_local_compute");
        }
        if (!manifestDone || queuedIncomingManifestFrames > 0) {
            addStallTag("manifest_wait");
        }
        // io_write_wait: a file write dispatched to the async I/O pool hasn't completed
        // (slow SSD / large file). This is a completion-gate term NOT previously surfaced.
        if (ioOutstanding > 0) {
            addStallTag("io_write_wait");
        }
        // delta_wait: binary-delta state machine is not idle (BlockSig in flight, ranges
        // pending, or BuildPlan offload running). Also a completion-gate term NOT previously surfaced.
        const size_t deltaStatesSize = deltaStates.size();
        const size_t pendingDeltaSigSize = pendingDeltaSigRequests.size();
        const size_t pendingDeltaRangesSize = pendingDeltaRanges.size();
        const size_t activeDeltaRangesSize = activeDeltaRanges.size();
        const size_t deltaPlanInFlightNow = deltaPlanInFlight.load(std::memory_order_relaxed);
        const bool deltaBusy = (deltaStatesSize > 0 || pendingDeltaSigSize > 0 ||
                                pendingDeltaRangesSize > 0 || activeDeltaRangesSize > 0 ||
                                deltaPlanInFlightNow > 0);
        if (deltaBusy) {
            addStallTag("delta_wait");
        }
        // file_range_wait: large-file block state machine is not idle (T-largefile-block-multinic
        // §3.6): hash pending, plan queued, blocks queued/in flight, or finalize outstanding.
        const bool fileRangeBusy =
            !fileRangeStates.empty() || !pendingFileRanges.empty() ||
            !activeFileRanges.empty() || !fileRangePendingHash.empty() ||
            !pendingFileRangePlans.empty();
        if (fileRangeBusy) {
            addStallTag("file_range_wait");
        }
        const bool waitingForNetwork = (!manifestDone) || !activeDownloads.empty() || !activeBatchDownloads.empty() ||
                                       (hashResponsesReceived < hashRequestsSent);
        const bool incomingEmpty = (queuedIncomingPriorityFrames == 0 && queuedIncomingManifestFrames == 0);
        if (waitingForNetwork && incomingEmpty) {
            addStallTag("network_idle");
        }
        if (stallClass.empty()) {
            addStallTag("unknown");
        }
        std::cerr << "[warn][client] suspected_stall stall_s="
                  << std::chrono::duration_cast<std::chrono::seconds>(now - lastForwardProgressAt).count()
                  << " stall_class=" << stallClass
                  << " enum=" << enumerated
                  << " compared=" << compared
                  << " unchanged=" << unchanged
                  << " failed=" << failed
                  << " transferred=" << transferred
                  << " manifest_done=" << (manifestDone ? 1 : 0)
                  << " compare_inflight=" << compareInflight
                  << " compare_queued=" << queuedCompareTasks
                  << " hash_inflight=" << hashInflight
                  << " hash_local_queued=" << queuedHashTasks
                  << " hash_local_inflight=" << hashLocalInflight
                  << " hash_pending_req=" << pendingHashRequests.size()
                  << " fallback_open=" << fallbackOpen
                  << " pending_transfers=" << pendingTransfersTotal
                  << " active_downloads=" << activeDownloads.size()
                  << " active_batches=" << activeBatchDownloads.size()
                  << " queued_incoming_prio=" << queuedIncomingPriorityFrames
                  << " queued_incoming_manifest=" << queuedIncomingManifestFrames
                  << " queued_incoming_mb=" << (queuedIncomingBytes / (1024ULL * 1024ULL))
                  << " io_outstanding=" << ioOutstanding
                  << " delayed_compare=" << delayedCompareEntries.size()
                  << " delta_states=" << deltaStatesSize
                  << " pending_delta_sig=" << pendingDeltaSigSize
                  << " pending_delta_ranges=" << pendingDeltaRangesSize
                  << " active_delta_ranges=" << activeDeltaRangesSize
                  << " delta_plan_inflight=" << deltaPlanInFlightNow
                  << " write_active_cap=" << writeActiveCap.load(std::memory_order_relaxed)
                  << " write_active_workers=" << writeActiveWorkers
                  << " io_tasks_queued=" << [&]{ std::lock_guard<std::mutex> lk(ioTaskMu); return ioTasks.size(); }()
                  << std::endl;
        lastStallWarnAt = now;
    };

    // Compare-buffer backpressure (hysteresis). The single main thread time-shares
    // between ingesting manifest (-> delayedCompareEntries) and servicing compare
    // (drain results + refill workers). Letting ingestion run flat out buries the
    // thread, starves the workers, and balloons delayedCompareEntries in RAM. So once
    // the buffer is comfortably deep we pause manifest ingestion and hand the thread
    // to compare until the buffer drains below the low-water mark.
    const size_t kDelayedHighWater = 512 * 1024;
    const size_t kDelayedLowWater = 256 * 1024;
    bool ingestPaused = false;

    // Per-connection failover (design section 10). A lane whose recvThread failed is drained:
    // its in-flight files are requeued to healthy lanes (FR-015), reusing the existing
    // retry budget (FR-019). Only when EVERY lane is down do we set recvClosed to trigger
    // the session-level reconnect path (FR-016 / AC-012).
    auto failoverScan = [&]() {
        bool newlyDown = false;
        for (auto& cptr : pool) {
            ClientConnection* c = cptr.get();
            if (c->healthy.load() || c->drained) {
                continue;
            }
            const uint32_t connId = c->connId;
            newlyDown = true;
            size_t requeued = 0;
            // Regular downloads on this lane.
            std::vector<uint64_t> regularKeys;
            for (auto& kv : activeDownloads) {
                if (static_cast<uint32_t>(kv.first >> 32) == connId) {
                    regularKeys.push_back(kv.first);
                }
            }
            for (uint64_t k : regularKeys) {
                auto it = activeDownloads.find(k);
                if (it != activeDownloads.end()) {
                    DownloadState& d = it->second;
                    const std::string rel = d.relPath;
                    // unbuffered-writes: reap in-flight writes to balance the budget, then close +
                    // discard the driver handle before requeueing the file to a healthy lane.
                    drainFileWritesToCompletion(d.fileId, d.submittedWrites, d.completedWrites,
                                                d.writeError);
                    if (d.fileId != 0) {
                        clientDriver.closeFile(d.fileId);
                        d.fileId = 0;
                    }
                    activeDownloads.erase(it);
                    streamToPath.erase(k);
                    if (!rel.empty()) {
                        retryOrFail(rel);
                        ++requeued;
                    }
                }
            }
            // Batch downloads on this lane: requeue not-yet-finalized entries.
            std::vector<uint64_t> batchKeys;
            for (auto& kv : activeBatchDownloads) {
                if (static_cast<uint32_t>(kv.first >> 32) == connId) {
                    batchKeys.push_back(kv.first);
                }
            }
            for (uint64_t k : batchKeys) {
                auto it = activeBatchDownloads.find(k);
                if (it != activeBatchDownloads.end()) {
                    for (auto& entry : it->second.entries) {
                        if (!entry.finalized) {
                            if (entry.output.is_open()) {
                                entry.output.close();
                            }
                            retryOrFail(entry.relPath);
                            ++requeued;
                        }
                    }
                    activeBatchDownloads.erase(it);
                    streamToPath.erase(k);
                }
            }
            // Binary delta (FC7): requeue this lane's in-flight ranges. Each range carries its
            // own offset/length and writes at a fixed dest offset, so re-downloading on a
            // healthy lane is idempotent (pendingRanges is only decremented on DeltaRangeEnd,
            // so the deltaState's outstanding count stays correct across the re-route).
            std::vector<uint64_t> rangeKeys;
            for (auto& kv : activeDeltaRanges) {
                if (static_cast<uint32_t>(kv.first >> 32) == connId) {
                    rangeKeys.push_back(kv.first);
                }
            }
            for (uint64_t k : rangeKeys) {
                auto it = activeDeltaRanges.find(k);
                if (it != activeDeltaRanges.end()) {
                    if (deltaStates.contains(it->second.rel)) {
                        pendingDeltaRanges.push_back(
                            DeltaRangeTask{it->second.rel, it->second.destOffset, it->second.length});
                        ++requeued;
                    }
                    activeDeltaRanges.erase(it);
                }
            }
            // Large-file block (T-largefile-block-multinic §3.5): requeue this lane's in-flight
            // blocks. Each block carries its own [offset,length) and writes at a fixed
            // destOffset, so re-fetching the WHOLE block on a healthy lane is idempotent;
            // pendingRanges is only decremented on FileRangeEnd, so the barrier count stays
            // correct across the re-route. Worst case one full block is re-sent (AC-03).
            std::vector<uint64_t> fileRangeKeys;
            for (auto& kv : activeFileRanges) {
                if (static_cast<uint32_t>(kv.first >> 32) == connId) {
                    fileRangeKeys.push_back(kv.first);
                }
            }
            for (uint64_t k : fileRangeKeys) {
                auto it = activeFileRanges.find(k);
                if (it != activeFileRanges.end()) {
                    if (fileRangeStates.contains(it->second.rel)) {
                        pendingFileRanges.push_back(
                            FileRangeTask{it->second.rel, it->second.destOffset, it->second.length});
                        ++requeued;
                    }
                    activeFileRanges.erase(it);
                }
            }
            c->inFlight = 0;
            c->drained = true;
            ShutdownBoth(c->socket);
            if (debugEnabled) {
                std::cout << "[mp] conn_down connId=" << connId << " reason=\"" << c->downReason
                          << "\" requeued_files=" << requeued << std::endl;
            }
        }
        // Binary delta (FC7): a BlockSigResponse is lost when its control lane dies. If a lane
        // just went down and a healthy lane remains, re-queue the still-unanswered signature
        // requests; the BlockSigResponse handler ignores duplicate responses (sigReceived
        // guard), so re-requesting is safe and prevents a stuck deltaState from hanging the sync.
        if (newlyDown && healthyConnCount() > 0) {
            for (auto& kv : deltaStates) {
                if (!kv.second.sigReceived && deltaSigRequested.contains(kv.first)) {
                    deltaSigRequested.erase(kv.first);
                    deltaSigSentAt.erase(kv.first);  // re-measure wait on the re-send (AC-04)
                    pendingDeltaSigRequests.push_back(kv.first);
                    // These were counted in flight; they will be re-sent (re-counted) by
                    // pumpDeltaSignatures, so release the count here to keep the WAN pipeline
                    // gate balanced.
                    if (deltaSigInFlight > 0) {
                        --deltaSigInFlight;
                    }
                }
            }
            // Block-mode H1 prefetch re-request (T-largefile-block-multinic §3.8, mirrors the
            // delta-sig requeue above): a HashResponse lost with the dead lane would otherwise
            // leave fileRangePendingHash stuck. Re-requesting is idempotent -- the first
            // response resolves the pending entry, late duplicates are ignored by the
            // HashResponse branch's fileRange guard.
            // FR-2 (T-block-lane-quota-and-h1-hash): the set is never written any more, so
            // this loop never iterates; kept as a harmless no-op (design D-04).
            for (const std::string& rel : fileRangePendingHash) {
                pendingHashRequests.push_back(rel);
                pendingHashRequestsAt.push_back(std::chrono::steady_clock::now());
            }
        }
        if (healthyConnCount() == 0 && !recvClosed.load()) {
            // All lanes dead: hand off to the session-level reconnect path.
            for (auto& cptr : pool) {
                if (!cptr->downReason.empty()) {
                    recvError = cptr->downReason;
                    break;
                }
            }
            if (recvError.empty()) {
                recvError = "all connections closed";
            }
            recvClosed.store(true);
        }
    };

    // BuildPlan offload pool (design section 3.4). Spawned here, after every reconstruct helper is in
    // scope; same task-queue + result-deque pattern as the hash workers above.
    std::vector<std::thread> deltaPlanWorkers;
    deltaPlanWorkers.reserve(workerCount);
    for (uint32_t i = 0; i < workerCount; ++i) {
        deltaPlanWorkers.emplace_back([&]() {
            // Change 2 (fastcheck-perf-tune, FR-09/FR-13/FR-14): each plan worker owns its own
            // directory cache, reused across every file it reconstructs; never shared across workers.
            PerWorkerDirCache dirCache;
            while (true) {
                DeltaPlanTask task;
                {
                    std::unique_lock<std::mutex> lock(deltaPlanTaskMu);
                    deltaPlanTaskCv.wait(lock, [&]() {
                        return deltaPlanStop.load() || !deltaPlanTaskQueue.empty();
                    });
                    if (deltaPlanStop.load() && deltaPlanTaskQueue.empty()) {
                        return;
                    }
                    task = std::move(deltaPlanTaskQueue.front());
                    deltaPlanTaskQueue.pop_front();
                }
                const auto planStart = std::chrono::steady_clock::now();
                DeltaPlanResult res = buildDeltaPlanOffloaded(std::move(task), dirCache);
                const auto planEnd = std::chrono::steady_clock::now();
                const double planSec = std::chrono::duration<double>(
                    planEnd - planStart).count();
                if (planSec > 5.0) {
                    std::cerr << "[warn][client] slow_delta_plan path=" << res.rel
                              << " elapsed_s=" << std::fixed << std::setprecision(2) << planSec
                              << " ok=" << (res.ok ? 1 : 0)
                              << " download_mb=" << (res.downloadBytes / (1024ULL * 1024ULL))
                              << " new_mb=" << (res.newFileBytes / (1024ULL * 1024ULL))
                              << std::endl;
                }
                {
                    std::lock_guard<std::mutex> lock(deltaPlanResultMu);
                    deltaPlanResults.push_back(std::move(res));
                }
            }
        });
    }

    try {
        auto lastDebugPrint = std::chrono::steady_clock::now();
        // W-03/FR-08 active-cap sampling window baselines (main-thread only).
        auto lastCapSampleAt = std::chrono::steady_clock::now();
        uint64_t lastSampleCompletedFiles = 0;
        uint64_t lastSampleFailures = 0;
        uint64_t lastSampleBackpressure = 0;
        while (true) {
            bool loopHadForwardProgress = false;
            failoverScan();
            resolveFallbackIfReady();
            dispatchHashRequests();
            refreshSmallBatchTuning();
            rebalanceTransfersTowardBatch();
            tryStartTransfers();
            pumpDeltaSignatures();
            {
                // Apply finished BuildPlan offload results (design section 3.4): enqueue their miss
                // ranges before tryStartDeltaRanges so data starts the same iteration.
                std::deque<DeltaPlanResult> plansReady;
                {
                    std::lock_guard<std::mutex> lock(deltaPlanResultMu);
                    plansReady.swap(deltaPlanResults);
                }
                for (DeltaPlanResult& pr : plansReady) {
                    applyDeltaPlanResult(pr);
                    deltaPlanInFlight.fetch_sub(1, std::memory_order_relaxed);
                }
                if (!plansReady.empty()) {
                    loopHadForwardProgress = true;
                }
            }
            tryStartDeltaRanges();
            // Large-file block (T-largefile-block-multinic): build block plans for hash-ready
            // files, then fan blocks out across all healthy lanes.
            pumpFileRangePlans();
            tryStartFileRanges();
            {
                // Drain compare results from the shared pipeline and map each outcome to the client's
                // CompareAction via the single outcome->action truth table (CompareActionFromOutcome),
                // then feed the unchanged handleCompareResult state machine. Diagnostics-only mtime
                // delta samples (size-equal files) are accumulated here now that probing runs in the
                // pipeline workers (fastcheck-compare-pipeline §5.2).
                std::vector<fc::ComparedItem> ready;
                comparePipeline.Drain(ready);
                for (const fc::ComparedItem& item : ready) {
                    if (diagnostics && item.local.has_value() &&
                        item.local->fileSize == item.remote.fileSize) {
                        mtimeDeltas.push_back(std::llabs(
                            static_cast<long long>(item.local->mtimeNs - item.remote.mtimeNs)));
                    }
                    handleCompareResult(item.remote.relativePath,
                                        CompareActionFromOutcome(item.outcome));
                }
                compareResultsHandled += ready.size();
                if (!ready.empty()) {
                    loopHadForwardProgress = true;
                }
            }
            {
                // Drain results from the async file-write pool. Counters and retry
                // bookkeeping stay on the main thread, so no atomics are needed for them.
                std::deque<IoWriteResult> ioDone;
                {
                    std::lock_guard<std::mutex> lock(ioResultMu);
                    ioDone.swap(ioResults);
                }
                if (writeAbort.load(std::memory_order_acquire)) {
                    // A whole-file write worker bailed with ops still in flight (session
                    // stop / driver stall): fail the session instead of retrying the same
                    // wedged path -- the catch runs the orderly teardown.
                    throw std::runtime_error("whole-file write aborted with in-flight ops unsettled");
                }
                for (auto& r : ioDone) {
                    --ioOutstanding;
                    // Pure accounting (write_path_accounting.h): a finished file bumps
                    // compared/transferred exactly once and is attributed to exactly one FR-15
                    // diagnostic (AC-12/AC-17); a failed write (content OR close/finalize failure)
                    // counts nothing and routes to retryOrFail (AC-02).
                    const WriteResultAccounting acc = AccountWriteResult(r.ok, r.fastPath);
                    compared += acc.comparedDelta;
                    transferred += acc.transferredDelta;
                    driverPathFiles += acc.driverPathDelta;
                    fastPathFiles += acc.fastPathDelta;
                    // W-03/FR-08 controller signals (main-thread running totals sampled every 500ms):
                    // a successful completion feeds the throughput + latency EWMA; a failure feeds
                    // the write-failure signal that halves the active cap.
                    if (acc.countedSuccess) {
                        ++writeCompletedFilesTotal;
                        writeCompletedBytesTotal += r.bytes;
                        if (r.latencyNs > 0) {
                            writeLatencyEwmaNs = UpdateEwma(writeLatencyEwmaNs,
                                                            static_cast<double>(r.latencyNs),
                                                            kWriteLatencyEwmaAlpha);
                        }
                        transferRetryCounts.erase(r.relPath);
                    } else {
                        ++writeFailuresTotal;
                        if (ioStop.load(std::memory_order_relaxed) ||
                            recvStop.load(std::memory_order_relaxed)) {
                            // bigfile-write-path-fix: a write that failed BECAUSE the session
                            // is stopping must not requeue the SAME path (the reconnect would
                            // reopen/truncate it while ops may be unsettled); mark failed.
                            markTransferFailed(r.relPath);
                            transferRetryCounts.erase(r.relPath);
                        } else {
                            retryOrFail(r.relPath);
                        }
                    }
                    PrintClientCounters(enumerated, compared, unchanged, failed, transferred, deleted, pool.size(),
                                        lastEnum, lastCompared, lastUnchanged, lastFailed, lastTransferred, lastDeleted);
                }
                if (!ioDone.empty()) {
                    loopHadForwardProgress = true;
                }
            }
            {
                // W-03/FR-08/FR-09: sample the write signals once per ~500ms window and advance the
                // internal adaptive active-cap controller (pure NextWriteActiveCap). No per-file
                // logging (NFR-08): this runs at most every 500ms on the main thread and reads a
                // handful of atomics plus one ioTasks.size() snapshot.
                const auto nowCap = std::chrono::steady_clock::now();
                if ((nowCap - lastCapSampleAt) >=
                    std::chrono::milliseconds(kWriteCapSampleIntervalMs)) {
                    const double windowSec = std::max<double>(
                        1e-9, std::chrono::duration<double>(nowCap - lastCapSampleAt).count());
                    uint64_t backlog = 0;
                    {
                        std::lock_guard<std::mutex> lock(ioTaskMu);
                        backlog = ioTasks.size();
                    }
                    const uint64_t completedNow = writeCompletedFilesTotal;
                    const uint64_t failuresNow = writeFailuresTotal;
                    const uint64_t bpNow = backpressureSleepCount.load(std::memory_order_relaxed);

                    WriteCapSample sample;
                    sample.backlog = backlog;
                    sample.ioInFlightBytes = ioInFlightBytes.load(std::memory_order_relaxed);
                    sample.driverWriteOutstandingBytes =
                        driverWriteOutstandingBytes.load(std::memory_order_relaxed);
                    sample.recvSoftBudgetBytes = incomingSoftLimitBytes;
                    sample.completionRate =
                        static_cast<double>(completedNow - lastSampleCompletedFiles) / windowSec;
                    sample.latencyEwmaNs = writeLatencyEwmaNs;
                    sample.backpressureSleep = (bpNow - lastSampleBackpressure) > 0;
                    sample.writeFailures = failuresNow - lastSampleFailures;

                    writeCapState = NextWriteActiveCap(writeCapState, sample, ioWorkerCount);
                    // 59 §3.1 (D-01): the io workers' wait predicate reads writeActiveCap
                    // while holding ioTaskMu, so the cap store must happen under the SAME
                    // mutex (the ioTasks.size() lock above is already released); a bare
                    // store+notify could land between a worker's predicate check and its
                    // parked wait and be lost. SetCapFlagged does store-under-lock +
                    // notify (D-09 wake-on-raise preserved).
                    fc::SetCapFlagged(ioTaskMu, ioTaskCv, writeActiveCap, writeCapState.activeCap);
                    lastCapSampleSnapshot = sample;

                    // Sync compare active cap to the write controller's direction. Compare's
                    // metadata probes compete with writes for disk IOPS; when the write
                    // controller detects deterioration, compare must throttle too.
                    // Floor is 4: a single compare-probe worker is too slow on any disk
                    // (observed 38 files/s at cap=1 vs 1412 at cap=10 on a slow RAID SSD).
                    constexpr uint32_t kCompareCapMin = 4;
                    switch (writeCapState.lastReason) {
                        case fc::WriteCapAdjustReason::HalveBackpressure:
                        case fc::WriteCapAdjustReason::HalveBudget:
                        case fc::WriteCapAdjustReason::HalveRateDrop:
                        case fc::WriteCapAdjustReason::HalveLatency:
                        case fc::WriteCapAdjustReason::HalveFailure:
                            compareActiveCap = std::max<uint32_t>(kCompareCapMin, compareActiveCap / 2);
                            comparePipeline.SetActiveCap(compareActiveCap);
                            break;
                        case fc::WriteCapAdjustReason::Grow:
                            if (compareActiveCap < compareWorkerCount) {
                                ++compareActiveCap;
                                comparePipeline.SetActiveCap(compareActiveCap);
                            }
                            break;
                        default:
                            break;
                    }

                    if (debugEnabled) {
                        std::cerr << "[write-cap] cap=" << writeCapState.activeCap
                                  << " min=" << fc::kActiveCapMin
                                  << " max=" << std::min<uint32_t>(fc::kActiveCapMax, ioWorkerCount)
                                  << " reason=" << fc::WriteCapAdjustReasonName(writeCapState.lastReason)
                                  << " backlog=" << sample.backlog
                                  << " io_inflight=" << sample.ioInFlightBytes
                                  << " drv_out=" << sample.driverWriteOutstandingBytes
                                  << " rate=" << sample.completionRate
                                  << " lat_ewma_us=" << (sample.latencyEwmaNs / 1000.0)
                                  << " bp=" << (sample.backpressureSleep ? 1 : 0)
                                  << " pw=" << (writeCapState.windowsSinceLastChange < fc::kWriteCapProtectAfterChangeWindows ? 1 : 0)
                                  << " wslc=" << writeCapState.windowsSinceLastChange
                                  << " compare_cap=" << compareActiveCap << std::endl;
                    }

                    lastCapSampleAt = nowCap;
                    lastSampleCompletedFiles = completedNow;
                    lastSampleFailures = failuresNow;
                    lastSampleBackpressure = bpNow;
                }
            }
            while (!delayedCompareEntries.empty() &&
                   comparePipeline.InFlight() < maxInFlightCompareTasks) {
                FileEntry e = std::move(delayedCompareEntries.front());
                delayedCompareEntries.pop_front();
                enqueueCompareTask(e);
            }
            flushCompareDispatch();
            dispatchHashRequests();

            // Track the hash in-flight peak (NFR-07 / AC-02 / AC-12): the WAN cap lets this
            // climb past the legacy 8192 on massive small-file sets.
            {
                const size_t hin = hashRequestsSent - hashResponsesReceived;
                if (hin > hashInflightPeak) {
                    hashInflightPeak = hin;
                }
            }

            // AC-08 watchdog: the longest stall with control-plane work outstanding but no
            // control-plane completion event (hash/BlockSig response, manifest entry). While
            // no control work is pending the gap is not meaningful, so the clock is refreshed.
            {
                const bool deltaBusy =
                    !deltaStates.empty() || !pendingDeltaSigRequests.empty() ||
                    !pendingDeltaRanges.empty() || !activeDeltaRanges.empty() ||
                    deltaPlanInFlight.load(std::memory_order_relaxed) != 0;
                const bool fileRangeBusy =
                    !fileRangeStates.empty() || !pendingFileRanges.empty() ||
                    !activeFileRanges.empty() || !fileRangePendingHash.empty() ||
                    !pendingFileRangePlans.empty();
                const bool ctrlWorkOutstanding =
                    !manifestDone || (hashRequestsSent != hashResponsesReceived) ||
                    !pendingHashRequests.empty() || deltaBusy || fileRangeBusy;
                if (ctrlWorkOutstanding) {
                    const double gap = std::chrono::duration<double>(
                        std::chrono::steady_clock::now() - lastCtrlEventAt).count();
                    if (gap > maxCtrlGapSec) {
                        maxCtrlGapSec = gap;
                    }
                } else {
                    lastCtrlEventAt = std::chrono::steady_clock::now();
                }
            }

            // [RC-5b/c] Bounded idle watchdog (task ci-integration-test-timeout, design
            // section 3.10, v2 R-02/R-03 / gate H-4: inserted AFTER the ctrlWorkOutstanding
            // block, at main-loop top level).
            // Progress clock = lastForwardProgressAt, which is maintained by the EXISTING
            // updateStallWatchdog() (originally :3765). That lambda runs EXACTLY ONCE per
            // main-loop iteration -- its 4 call sites cover every path that does not break --
            // so this clock is genuinely per-iteration and its notion of "progress" is BROADER
            // than anything we would write here (it also counts fallbackResolved /
            // hashResponsesReceived / compareResultsHandled / dirTasksDone /
            // loopHadForwardProgress).
            // The main loop wakes at least every 2ms (sleep_for(1ms)/wait_for(1ms)/wait_for(2ms)),
            // so this check cannot stall itself. 0 disables (FASTCLONE_IDLE_TIMEOUT_MS=0).
            if (g_idleTimeoutMs > 0) {
                const auto idleMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - lastForwardProgressAt).count();
                if (idleMs > g_idleTimeoutMs) {
                    std::cerr << "[wd] idle_detected idle_ms=" << idleMs
                              << " manifest_done=" << (manifestDone ? 1 : 0)
                              << " enum=" << enumerated << " transferred=" << transferred
                              << " hash_inflight=" << (hashRequestsSent - hashResponsesReceived)
                              << " active_downloads=" << activeDownloads.size() << std::endl;
                    hb.SetStage("idle_abort");
                    EmitPhase("idle_abort");
                    // v2 (R-02 / gate H-6/H-7): latch the abort BEFORE breaking. Both writes
                    // are MAIN-THREAD-ONLY (same ownership as failoverScan()'s recvError
                    // writes), so there is no race with the recv threads. Relying on the
                    // recv-thread latch (recvClosed/recvError) instead would race with the
                    // immediate manifestComplete evaluation AND would not flip it when
                    // manifestDone==true -- that path falls into RemoveLocalExtras and deletes
                    // local files against a remote view we know is not final (worse than
                    // hanging). idleAbort is folded into manifestComplete so the abort always
                    // lands in the existing reconnect gate.
                    recvError = "idle_watchdog_abort";   // becomes the reconnect reason below
                    idleAbort.store(true);
                    // 59 §3.1: dirStop under dirTaskMu (the dir workers' predicate reads it
                    // under that mutex); a bare store+notify can lose the wakeup.
                    fc::ShutdownFlagged(dirTaskMu, dirTaskCv, dirStop);
                    // recvStop stays a bare store: recv threads block in RecvFrame(), never
                    // on a cv predicate reading recvStop; they are woken by ShutdownBoth
                    // below (59 D-03). Do NOT take incomingMu here (errc 36 hazard, 4786-4811).
                    // bigfile-write-path-fix: stopReceivers() also latches the receive
                    // budget, waking any lane blocked in budget Acquire().
                    stopReceivers();
                    for (auto& cptr : pool) {
                        const int rc = ShutdownBothRc(cptr->socket);
                        std::cerr << "[recv] shutdown conn=" << cptr->connId << " rc=" << rc << std::endl;
                    }
                    break;
                }
            }

            // WAN parallelism failure-rate backoff (design section 3.3, FR-13 / NFR-04 / B8): on a
            // weak SSD/controller failure spike, halve the effective stream count (floor 4) so
            // the session self-heals without the user manually downgrading (NFR-06). No-op on LAN and
            // unless the WAN auto-tune actually raised the count above 4.
            if (wanMode && options.streamAutoTune && activeStreamLimit > 4) {
                const auto nowBk = std::chrono::steady_clock::now();
                if ((nowBk - lastBackoffCheck) >= std::chrono::seconds(2)) {
                    const size_t windowDone = (failed + transferred) - lastBackoffCompleted;
                    const size_t windowFailed = failed - lastBackoffFailed;
                    if (windowDone >= 200) {  // enough samples to judge the rate
                        const double rate =
                            static_cast<double>(windowFailed) / static_cast<double>(windowDone);
                        if (rate > kStreamBackoffErrRate) {
                            activeStreamLimit = std::max<uint32_t>(4, activeStreamLimit / 2);
                            if (debugEnabled || diagnostics) {
                                std::cerr << "[wan] stream_backoff rate=" << rate
                                          << " streams=" << activeStreamLimit << std::endl;
                            }
                        }
                        lastBackoffFailed = failed;
                        lastBackoffCompleted = failed + transferred;
                        lastBackoffCheck = nowBk;
                    } else {
                        lastBackoffCheck = nowBk;
                    }
                }
            }

            if (debugEnabled) {
                const auto now = std::chrono::steady_clock::now();
                if ((now - lastDebugPrint) >= std::chrono::seconds(1)) {
                    const size_t readyCompareResults = comparePipeline.PendingResults();
                    const size_t queuedCompareTasks = comparePipeline.QueuedTasks();
                    size_t queuedIncomingFrames = 0;
                    size_t queuedIncomingPriorityFrames = 0;
                    size_t queuedIncomingManifestFrames = 0;
                    uint64_t queuedIncomingBytes = 0;
                    {
                        std::lock_guard<std::mutex> lock(incomingMu);
                        queuedIncomingPriorityFrames = incomingPriorityFrames.size();
                        queuedIncomingManifestFrames = incomingManifestFrames.size();
                        queuedIncomingFrames = queuedIncomingPriorityFrames + queuedIncomingManifestFrames;
                        queuedIncomingBytes = incomingQueuedBytes;
                    }
                    size_t queuedHashTasks = 0;
                    {
                        std::lock_guard<std::mutex> lock(hashTaskMu);
                        queuedHashTasks = hashTaskQueue.size();
                    }
                    const size_t compareInflight = comparePipeline.InFlight();
                    const size_t hashInflight = hashRequestsSent - hashResponsesReceived;
                    const size_t hashLocalInflight = localHashInFlight.load(std::memory_order_relaxed);
                    std::cerr << "[debug][client] enum=" << enumerated
                              << " compared=" << compared
                              << " unchanged=" << unchanged
                              << " failed=" << failed
                              << " transferred=" << transferred
                              << " in_flight_hash=" << hashInflight
                              << " pending_hash_req=" << pendingHashRequests.size()
                              << " pending_hash_local=" << queuedHashTasks
                              << " in_flight_hash_local=" << hashLocalInflight
                              << " in_flight_compare=" << compareInflight
                              << " queued_compare_tasks=" << queuedCompareTasks
                              << " ready_compare_results=" << readyCompareResults
                              << " delayed_compare_entries=" << delayedCompareEntries.size()
                              << " dirs_created=" << dirTasksDone.load(std::memory_order_relaxed)
                              << " dirs_queued=" << (dirTasksIssued.load(std::memory_order_relaxed) -
                                                     dirTasksDone.load(std::memory_order_relaxed))
                              << " queued_incoming_frames=" << queuedIncomingFrames
                              << " queued_incoming_prio=" << queuedIncomingPriorityFrames
                              << " queued_incoming_manifest=" << queuedIncomingManifestFrames
                              << " queued_incoming_mb=" << (queuedIncomingBytes / (1024ULL * 1024ULL))
                              << " queued_limit_mb=" << (incomingSoftLimitBytes / (1024ULL * 1024ULL))
                              << " pending_transfers=" << (pendingTransfers.size() + pendingBatchTransfers.size() +
                                                           pendingRetryTransfers.size() + pendingRetryBatchTransfers.size())
                              << " active_downloads=" << activeDownloads.size()
                              << " active_batches=" << activeBatchDownloads.size()
                              << " batch_thr_kb=" << (smallFileBatchThreshold / 1024)
                              << " batch_max_files=" << smallBatchMaxFiles
                              << " batch_max_kb=" << (smallBatchMaxBytes / 1024)
                              << " fallback_open=" << (fallbackCount - fallbackResolved)
                              << " session_rtt_ms=" << sessionRttMs
                              << " wan_mode=" << (wanMode ? 1 : 0)
                              << " active_streams=" << activeStreamLimit
                              << " hash_inflight_cap=" << maxInFlightHashRequests
                              << " hash_inflight_peak=" << hashInflightPeak
                              << " delta_sig_inflight=" << deltaSigInFlight
                              << " delta_sig_inflight_peak=" << deltaSigInflightPeak
                              << " blocksig_wait_us=" << blockSigWaitTotalUs
                              << " blocksig_files=" << blockSigWaitCount
                              << " ctrl_p95_us=" << histP95Us(ctrlLatencyHistUs)
                              << " seconds_since_ctrl_event="
                              << std::chrono::duration<double>(now - lastCtrlEventAt).count()
                              << " max_ctrl_gap_sec=" << maxCtrlGapSec
                              << std::endl;
                    // Per-lane kernel TCP state (design wan-single-tcp section 3.2): cwnd sawtooth +
                    // rising retrans is the smoking gun for loss-driven AIMD on a single TCP.
                    // retrans unit differs by platform (Linux: segments, Windows: bytes), so it
                    // is labelled explicitly to avoid cross-platform misreads (reviewer S-02).
#ifdef _WIN32
                    const char* kRetransUnit = "bytes";
#else
                    const char* kRetransUnit = "seg";
#endif
                    for (auto& cptr : pool) {
                        const TcpDiag td = QueryTcpDiag(cptr->socket.Get());
                        if (!td.valid) {
                            continue;
                        }
                        std::cerr << "[debug][tcp] lane=" << cptr->connId
                                  << " primary=" << (cptr->isPrimary ? 1 : 0)
                                  << " healthy=" << (cptr->healthy.load() ? 1 : 0)
                                  << " cwnd_kb=" << (td.cwndBytes / 1024)
                                  << " inflight_kb=" << (td.bytesInFlight / 1024)
                                  << " rtt_ms=" << (td.rttUs / 1000.0)
                                  << " retrans=" << td.retrans
                                  << " retrans_unit=" << kRetransUnit
                                  << " mss=" << td.mss
                                  << std::endl;
                    }
                    lastDebugPrint = now;
                }
            }

            const bool allHashDone = (fallbackResolved == fallbackCount);
            const bool allCompareDone = (comparePipeline.InFlight() == 0);
            const bool deltaIdle = deltaStates.empty() && pendingDeltaSigRequests.empty() &&
                                   pendingDeltaRanges.empty() && activeDeltaRanges.empty() &&
                                   deltaPlanInFlight.load(std::memory_order_relaxed) == 0;
            // T-largefile-block-multinic §3.6: the main loop must not exit (or stop waiting
            // on the network) while any block-mode file is mid-flight, else the transfer
            // would be cut off before finalize.
            const bool fileRangeIdle = fileRangeStates.empty() && pendingFileRanges.empty() &&
                                       activeFileRanges.empty() && fileRangePendingHash.empty() &&
                                       pendingFileRangePlans.empty();
            if (manifestDone && allCompareDone &&
                pendingTransfers.empty() && pendingBatchTransfers.empty() &&
                pendingRetryTransfers.empty() && pendingRetryBatchTransfers.empty() &&
                activeDownloads.empty() && activeBatchDownloads.empty() && allHashDone &&
                ioOutstanding == 0 && deltaIdle && fileRangeIdle) {
                // Phase marker (task ci-integration-test-timeout, design section 3.8.3): the
                // completion-condition exit is the NORMAL end of a healthy session.
                hb.SetStage("transfer_end");
                EmitPhase("transfer_end");
                break;
            }
            const bool needNetworkFrame = !manifestDone || !activeDownloads.empty() || !activeBatchDownloads.empty() ||
                                          (hashResponsesReceived < hashRequestsSent) || !deltaIdle ||
                                          !fileRangeIdle;
            sweepUnresolvedFallbackIfQuiescent();
            sweepFileRangePendingHashIfQuiescent();
            // recvClosed means EVERY lane is down (failoverScan). When a send-side failure
            // requeued the last lane's work, there may be no in-flight network state left, so
            // needNetworkFrame is false even though the session is gone. Don't spin here: fall
            // through to the drain path, which observes recvClosed and breaks into the
            // incomplete-manifest gate (FR-016 / AC-012, IT-3 exit 3).
            if (!needNetworkFrame && !recvClosed.load()) {
                updateStallWatchdog(loopHadForwardProgress);
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            // Update the ingest pause state (hysteresis) from the current compare
            // buffer depth before deciding how much manifest to pull this iteration.
            const size_t delayedBacklog = delayedCompareEntries.size();
            if (ingestPaused) {
                if (delayedBacklog <= kDelayedLowWater) {
                    ingestPaused = false;
                }
            } else if (delayedBacklog >= kDelayedHighWater) {
                ingestPaused = true;
            }

            std::deque<IncomingFrame> readyFrames;
            {
                std::lock_guard<std::mutex> lock(incomingMu);
                size_t kDrainBudget = 512;
                if (incomingQueuedBytes > incomingSoftLimitBytes * 3) {
                    kDrainBudget = 4096;
                } else if (incomingQueuedBytes > incomingSoftLimitBytes * 2) {
                    kDrainBudget = 3072;
                } else if (incomingQueuedBytes > incomingSoftLimitBytes) {
                    kDrainBudget = 2048;
                } else if (incomingQueuedBytes > (incomingSoftLimitBytes / 2)) {
                    kDrainBudget = 1024;
                }
                // Manifest frames are tiny, so the byte thresholds above badly
                // under-count a huge frame backlog. Scale the budget by queued FRAME
                // COUNT too, but keep the per-iteration manifest chunk MODERATE so the
                // loop cycles back to service compare (drain results + refill workers)
                // frequently instead of burying the thread in one giant decode burst.
                const size_t queuedFrames = incomingPriorityFrames.size() + incomingManifestFrames.size();
                size_t frameBudget = 512;
                if (queuedFrames > 50000) {
                    frameBudget = 8192;
                } else if (queuedFrames > 8000) {
                    frameBudget = 4096;
                } else if (queuedFrames > 2000) {
                    frameBudget = 2048;
                }
                kDrainBudget = std::max<size_t>(kDrainBudget, frameBudget);
                const size_t kPriorityBudget = (kDrainBudget * 3) / 4;
                const size_t prioCount = std::min<size_t>(incomingPriorityFrames.size(), kPriorityBudget);
                // bigfile-write-path-fix: byte cap on the drained batch (16 MiB/round) so a
                // flood of large priority frames cannot bury the loop's other duties; the
                // FIRST huge frame of a round is always allowed through, so a single large
                // chunk never head-of-line-blocks behind the cap.
                constexpr uint64_t kReadyFrameBytesCap = 16ULL * 1024ULL * 1024ULL;
                uint64_t drainedBytes = 0;
                for (size_t i = 0; i < prioCount; ++i) {
                    const uint64_t sz = frameWireBytes(incomingPriorityFrames.front().frame);
                    if (drainedBytes > 0 && drainedBytes + sz > kReadyFrameBytesCap) {
                        break;
                    }
                    IncomingFrame frame = std::move(incomingPriorityFrames.front());
                    incomingPriorityFrames.pop_front();
                    incomingQueuedBytes = (incomingQueuedBytes >= sz) ? (incomingQueuedBytes - sz) : 0;
                    drainedBytes += sz;
                    readyFrames.push_back(std::move(frame));
                }
                // While ingest is paused, only priority frames (file/hash) are pulled;
                // manifest stays buffered so the thread can drain the compare backlog.
                if (!ingestPaused) {
                    const size_t remaining = kDrainBudget - readyFrames.size();
                    const size_t manifestCount = std::min<size_t>(incomingManifestFrames.size(), remaining);
                    for (size_t i = 0; i < manifestCount; ++i) {
                        const uint64_t sz = frameWireBytes(incomingManifestFrames.front().frame);
                        if (drainedBytes > 0 && drainedBytes + sz > kReadyFrameBytesCap) {
                            break;
                        }
                        IncomingFrame frame = std::move(incomingManifestFrames.front());
                        incomingManifestFrames.pop_front();
                        incomingQueuedBytes = (incomingQueuedBytes >= sz) ? (incomingQueuedBytes - sz) : 0;
                        drainedBytes += sz;
                        readyFrames.push_back(std::move(frame));
                    }
                }
            }
            if (readyFrames.empty()) {
                // Two distinct idle reasons:
                //  (a) compare work still in flight (or ingest deliberately paused to
                //      drain the buffer): wait briefly on compare results so we refill
                //      the workers promptly instead of sleeping on incoming frames.
                //  (b) genuinely nothing to do: wait on incoming frames.
                const bool compareWorkPending =
                    (comparePipeline.InFlight() > 0) || !delayedCompareEntries.empty();
                if (ingestPaused || compareWorkPending) {
                    {
                        std::unique_lock<std::mutex> lock(compareWaitMu);
                        compareResultCv.wait_for(lock, std::chrono::milliseconds(1), [&]() {
                            return comparePipeline.HasResults();
                        });
                    }
                    // updateStallWatchdog() takes its own locks (incomingMu/hashTaskMu) on the warn
                    // path, so it MUST run with no loop mutex held.
                    updateStallWatchdog(loopHadForwardProgress);
                    continue;
                }
                bool recvDrainedAndClosed = false;
                {
                    std::unique_lock<std::mutex> lock(incomingMu);
                    incomingDataCv.wait_for(lock, std::chrono::milliseconds(2), [&]() {
                        return recvClosed.load() || !incomingPriorityFrames.empty() || !incomingManifestFrames.empty();
                    });
                    recvDrainedAndClosed = recvClosed.load() && incomingPriorityFrames.empty() &&
                                           incomingManifestFrames.empty();
                }
                if (recvDrainedAndClosed) {
                    hb.SetStage("transfer_end");
                    EmitPhase("transfer_end");
                    break;
                }
                // MUST be outside the incomingMu scope above: updateStallWatchdog()'s warn
                // path re-acquires incomingMu, and re-locking a std::mutex already held by
                // this thread throws std::system_error{resource_deadlock_would_occur} on
                // MSVC (errc 36). That was the "resource deadlock would occur" crash hit
                // after ~1 min of a network stall, the only window where this branch runs
                // every iteration and the watchdog finally crosses its warn threshold.
                updateStallWatchdog(loopHadForwardProgress);
                continue;
            }
            for (auto& rf : readyFrames) {
                processIncomingFrame(rf.connId, rf.frame);
            }
            // bigfile-write-path-fix: single release point for EVERY drained frame type
            // (manifest, priority, dropped/unknown all pass through here): genuinely free
            // the payload, THEN return the bytes to the receive ledger (lease declared
            // before `frame`, same order). If processIncomingFrame threw, the remaining
            // frames unwind through ~IncomingFrame in the same order.
            for (auto& rf : readyFrames) {
                std::vector<uint8_t>().swap(rf.frame.payload);
                rf.lease.Reset();
            }
            // Single lock + notify_all for the whole drained batch (see comment at
            // compareDispatchBuffer): replaces the former per-entry lock/notify.
            flushCompareDispatch();
            if (!readyFrames.empty()) {
                loopHadForwardProgress = true;
                // Manifest hot path no longer prints per entry; emit one throttled
                // progress line per drained batch instead.
                PrintClientCounters(enumerated, compared, unchanged, failed, transferred, deleted, pool.size(),
                                    lastEnum, lastCompared, lastUnchanged, lastFailed, lastTransferred, lastDeleted);
            }
            updateStallWatchdog(loopHadForwardProgress);
        }
    } catch (...) {
        // 59 §3.1: all four worker-pool stop flags go through the locked helpers (their
        // wait predicates read the flags under the matching task mutexes; bare
        // store+notify lost the wakeup between predicate check and parked wait).
        // recvStop is deliberately NOT in that family (D-03 whitelist): recv threads
        // block inside RecvFrame(), no cv predicate reads recvStop, and their wakeup is
        // the ShutdownBothRc loop right below.
        // bigfile-write-path-fix: stopReceivers() also latches the receive budget, waking
        // any lane blocked in budget Acquire().
        stopReceivers();
        for (auto& cptr : pool) {
            const int rc = ShutdownBothRc(cptr->socket);
            std::cerr << "[recv] shutdown conn=" << cptr->connId << " rc=" << rc << std::endl;
        }
        comparePipeline.Stop();
        fc::ShutdownFlagged(hashTaskMu, hashTaskCv, hashStop);
        fc::ShutdownFlagged(deltaPlanTaskMu, deltaPlanTaskCv, deltaPlanStop);
        fc::ShutdownFlagged(dirTaskMu, dirTaskCv, dirStop);
        fc::ShutdownFlagged(ioTaskMu, ioTaskCv, ioStop);
        for (auto& cptr : pool) {
            JoinDiag(cptr->recvThread, "client-catch-recv");
        }
        comparePipeline.Join();
        for (auto& w : hashWorkers) {
            JoinDiag(w, "client-catch-hash");
        }
        for (auto& w : deltaPlanWorkers) {
            JoinDiag(w, "client-catch-delta-plan");
        }
        for (auto& w : dirWorkers) {
            JoinDiag(w, "client-catch-dir");
        }
        for (auto& w : ioWorkers) {
            JoinDiag(w, "client-catch-io");
        }
        throw;
    }

    comparePipeline.Stop();
    // 59 §3.1: locked stop writes (same one-mutex rule as the catch path above).
    fc::ShutdownFlagged(hashTaskMu, hashTaskCv, hashStop);
    fc::ShutdownFlagged(deltaPlanTaskMu, deltaPlanTaskCv, deltaPlanStop);
    fc::ShutdownFlagged(ioTaskMu, ioTaskCv, ioStop);
    comparePipeline.Join();
    // Phase markers (task ci-integration-test-timeout, design section 3.8.3): join-site
    // markers, so a stall in the teardown joins is immediately attributable (D-06 keeps
    // the join semantics unchanged -- markers only).
    hb.SetStage("join_hash");
    EmitPhase("join_hash");
    for (auto& w : hashWorkers) {
        JoinDiag(w, "client-hash");
    }
    hb.SetStage("join_delta");
    EmitPhase("join_delta");
    for (auto& w : deltaPlanWorkers) {
        JoinDiag(w, "client-delta-plan");
    }
    hb.SetStage("join_io");
    EmitPhase("join_io");
    for (auto& w : ioWorkers) {
        JoinDiag(w, "client-io");
    }

    // Manifest completeness gate (used both for the deferred directory creation below
    // and the deletion guard further down). A partial manifest (dropped connection /
    // no ManifestEnd) must neither create nor delete against an incomplete remote view.
    // v2 (R-02 / gate H-6): idleAbort is folded in EXPLICITLY. Without it, the watchdog's
    // `break` on a manifestDone==true session -- the primary stall shape (e.g.
    // hashRequestsSent != hashResponsesReceived never resolving) -- would evaluate
    // manifestComplete==true and fall through to RemoveLocalExtras below, i.e. it would
    // DELETE local files against a remote view we know is not final. That is worse than
    // hanging. With idleAbort folded in, the abort always lands in the existing reconnect
    // gate. Same-thread read (main loop wrote it before break) -- no cross-thread timing.
    const bool manifestComplete =
        manifestDone && recvError.empty() && !recvClosed.load() && !idleAbort.load();

    if (diagnostics) {
        int64_t mtimeDeltaP50 = 0, mtimeDeltaP95 = 0, mtimeDeltaP99 = 0, mtimeDeltaMax = 0;
        if (!mtimeDeltas.empty()) {
            std::sort(mtimeDeltas.begin(), mtimeDeltas.end());
            mtimeDeltaP50 = PercentileNearestRank(mtimeDeltas, 0.50);
            mtimeDeltaP95 = PercentileNearestRank(mtimeDeltas, 0.95);
            mtimeDeltaP99 = PercentileNearestRank(mtimeDeltas, 0.99);
            mtimeDeltaMax = mtimeDeltas.back();
        }
        // AC-A3 requires these exact field names to be directly readable in the log.
        // snake_case aliases are kept for backward compatibility with existing tooling.
        std::cout << "[diag] fallbackCount=" << fallbackCount
                  << " fallbackResolved=" << fallbackResolved
                  << " hashRequestsSent=" << hashRequestsSent
                  << " hashResponsesReceived=" << hashResponsesReceived
                  << " mtime_delta_samples=" << mtimeDeltas.size()
                  << " mtime_delta_p50=" << mtimeDeltaP50
                  << " mtime_delta_p95=" << mtimeDeltaP95
                  << " mtime_delta_p99=" << mtimeDeltaP99
                  << " mtime_delta_max=" << mtimeDeltaMax
                  << " fallback_count=" << fallbackCount
                  << " fallback_resolved=" << fallbackResolved
                  << " hash_req_sent=" << hashRequestsSent
                  << " hash_resp_recv=" << hashResponsesReceived
                  << std::endl;

        // --- AC-12 / NFR-07 acceptance report fields (reviewer B-02 / B-03) ---
        const double elapsedSec = std::max<double>(1e-9,
            std::chrono::duration<double>(std::chrono::steady_clock::now() - syncStartTime).count());
        const double throughputMbps =
            (static_cast<double>(manifestTotalBytes) * 8.0) / elapsedSec / 1.0e6;
        const uint64_t blocksigWaitMeanUs =
            (blockSigWaitCount > 0) ? (blockSigWaitTotalUs / blockSigWaitCount) : 0;
        std::cout << "[diag][wan] session_rtt_ms=" << sessionRttMs
                  << " wan_mode=" << (wanMode ? 1 : 0)
                  << " active_streams=" << activeStreamLimit
                  << " hash_inflight_cap=" << maxInFlightHashRequests
                  << " hash_inflight_peak=" << hashInflightPeak
                  << " delta_sig_inflight_peak=" << deltaSigInflightPeak
                  << " blocksig_wait_us=" << blockSigWaitTotalUs
                  << " blocksig_files=" << blockSigWaitCount
                  << " blocksig_wait_mean_us=" << blocksigWaitMeanUs
                  << " ctrl_p95_us=" << histP95Us(ctrlLatencyHistUs)
                  << " max_ctrl_gap_sec=" << maxCtrlGapSec
                  << " file_count=" << enumerated
                  << " total_bytes=" << manifestTotalBytes
                  << " elapsed_sec=" << elapsedSec
                  << " throughput_mbps=" << throughputMbps
                  << " size_dist_lt4k=" << smallFileSizeHist[0]
                  << " size_dist_4k_16k=" << smallFileSizeHist[1]
                  << " size_dist_16k_64k=" << smallFileSizeHist[2]
                  << " size_dist_64k_256k=" << smallFileSizeHist[3]
                  << " size_dist_256k_1m=" << smallFileSizeHist[4]
                  << " size_dist_ge1m=" << smallFileSizeHist[5]
                  << std::endl;

        // FR-15/AC-17: files finished per write path. Phase-1-only builds (W-05 fast path disabled)
        // would show fast_path_files=0; with the W-05 fast path active, <=256KiB whole files are
        // counted there and everything else under driver_path_files.
        std::cout << "[diag][write-path] driver_path_files=" << driverPathFiles
                  << " fast_path_files=" << fastPathFiles << std::endl;

        // W-03/FR-09: internal adaptive write active-cap state + last sampled window signals. The
        // active cap / worker count are diagnostic-only here; they never enter the backpressure
        // pressure (that stays queue + io-inflight + driver-outstanding bytes, FR-09 decoupling).
        std::cout << "[diag][write-cap] cap=" << writeCapState.activeCap
                  << " min=" << fc::kActiveCapMin
                  << " max=" << std::min<uint32_t>(fc::kActiveCapMax, ioWorkerCount)
                  << " pool_max=" << ioWorkerCount
                  << " reason=" << fc::WriteCapAdjustReasonName(writeCapState.lastReason)
                  << " backlog=" << lastCapSampleSnapshot.backlog
                  << " io_inflight=" << lastCapSampleSnapshot.ioInFlightBytes
                  << " drv_out=" << lastCapSampleSnapshot.driverWriteOutstandingBytes
                  << " rate=" << lastCapSampleSnapshot.completionRate
                  << " lat_ewma_us=" << (lastCapSampleSnapshot.latencyEwmaNs / 1000.0)
                  << " bp=" << (lastCapSampleSnapshot.backpressureSleep ? 1 : 0)
                  << " completed_files=" << writeCompletedFilesTotal
                  << " completed_bytes=" << writeCompletedBytesTotal
                  << " write_failures=" << writeFailuresTotal << std::endl;
    }

    // SAFETY: only delete local "extras" if the manifest was received in full (see
    // manifestComplete above). If the loop exited because the connection dropped
    // (recvClosed/recvError) or ManifestEnd was never seen, remoteFiles/remoteDirs hold
    // only a PARTIAL view of the server, and deleting against it would wipe out every
    // local file the server hadn't sent yet. Abort instead of destroying data.
    if (!manifestComplete) {
        std::cerr << "[error][client] manifest incomplete (manifest_end="
                  << (manifestDone ? 1 : 0) << " recv_closed=" << (recvClosed.load() ? 1 : 0)
                  << " recv_error=\"" << recvError << "\" enumerated=" << enumerated
                  << "); SKIPPING deletion to avoid destroying local files not yet received."
                  << std::endl;
        // 59 §3.1: dirStop under dirTaskMu (locked helper; bare store+notify lost wakeups).
        fc::ShutdownFlagged(dirTaskMu, dirTaskCv, dirStop);
        for (auto& w : dirWorkers) {
            JoinDiag(w, "client-dir-abort");
        }
        // recvStop: D-03 whitelist (bare store; woken by the ShutdownBothRc loop below).
        // bigfile-write-path-fix: stopReceivers() also latches the receive budget.
        stopReceivers();
        for (auto& cptr : pool) {
            const int rc = ShutdownBothRc(cptr->socket);
            std::cerr << "[recv] shutdown conn=" << cptr->connId << " rc=" << rc << std::endl;
        }
        for (auto& cptr : pool) {
            JoinDiag(cptr->recvThread, "client-recv-incomplete");
        }
        std::cout << "Sync aborted (incomplete manifest). changed_files=" << transferred
                  << " failed_files=" << failed << " enumerated=" << enumerated
                  << " elapsed=" << formatElapsed() << std::endl;

        const std::string disconnectReason =
            recvError.empty() ? "connection_closed" : recvError;
        if (const std::optional<int> exitCode = ScheduleClientReconnectOrExit(
                disconnectReason, options.reconnectRetries, reconnectAttemptsUsed,
                /*exitWhenDisabled=*/kExitIncompleteNoReconnect)) {
            hb.SetStage("exit");
            EmitPhase("exit", "code=" + std::to_string(*exitCode));
            return *exitCode;
        }
        continue;
    }

    // Delete obsolete files first; the walk also hands back the set of directories that
    // already exist locally, which lets the empty-directory creation below skip the (on a
    // re-sync, ALL) directories that are already present instead of issuing a useless,
    // filter-driver-throttled create_directories() per directory.
    std::unordered_set<std::string> existingLocalDirs;
    std::cout << "Deleting obsoleted files (sync with server)..." << std::endl;
    const RemoveLocalExtrasResult deleteResult =
        RemoveLocalExtras(options.rootDir, remoteDirs, remoteFiles, selfPath, existingLocalDirs);
    deleted = deleteResult.deletedFiles;
    failed += deleteResult.failedOps;
    // COMPARED FIX: deleted files are local extras absent from the server manifest; they
    // were never "compared" against a server entry. Counting them in 'compared' inflated
    // it by 'deleted' (observed: Compared - Enumrated == Deleted == 8740). Same for
    // failedOps: already accounted in 'failed', must not double-count in 'compared'.
    std::cout << "Delete done, " << deleted << " files" << std::endl;

    // Create ONLY the empty-subtree remote directories that are actually MISSING locally.
    // (Directories that hold files already exist or are made by EnsureParentDir during
    // transfer; directories that already exist locally are skipped via existingLocalDirs.)
    {
        std::unordered_set<std::string> dirsWithFiles;
        dirsWithFiles.reserve(remoteDirs.size());
        for (const auto& kv : remoteFiles) {
            const std::string& filePath = kv.first;
            size_t slash = filePath.rfind('/');
            while (slash != std::string::npos) {
                std::string dir = filePath.substr(0, slash);
                if (dir.empty()) {
                    break;
                }
                if (!dirsWithFiles.insert(std::move(dir)).second) {
                    break;
                }
                slash = filePath.rfind('/', slash - 1);
            }
        }
        std::vector<std::string> emptyDirs;
        for (const std::string& d : remoteDirs) {
            if (!dirsWithFiles.contains(d) && !existingLocalDirs.contains(d)) {
                emptyDirs.push_back(d);
            }
        }
        // create_directories() builds ancestors implicitly, so issue only the deepest of
        // any nested chain: after a lexicographic sort, a dir that is a path-prefix of the
        // next entry is its ancestor and can be skipped.
        std::sort(emptyDirs.begin(), emptyDirs.end());
        {
            std::lock_guard<std::mutex> lock(dirTaskMu);
            for (size_t i = 0; i < emptyDirs.size(); ++i) {
                const std::string& d = emptyDirs[i];
                if (i + 1 < emptyDirs.size()) {
                    const std::string& next = emptyDirs[i + 1];
                    if (next.size() > d.size() && next.compare(0, d.size(), d) == 0 &&
                        next[d.size()] == '/') {
                        continue;
                    }
                }
                dirTasks.push_back(d);
                dirTasksIssued.fetch_add(1, std::memory_order_relaxed);
            }
        }
        const size_t emptyDirCount = dirTasksIssued.load(std::memory_order_relaxed);
        dirTaskCv.notify_all();
        if (emptyDirCount > 0) {
            std::cout << "Creating " << emptyDirCount << " empty directories..." << std::endl;
            while (dirTasksDone.load(std::memory_order_relaxed) < emptyDirCount) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
    }
    // 59 §3.1: dirStop under dirTaskMu; the lock_guard scope pushing the last dirTasks
    // ended above, so the mutex is free here (verified: no holder on this path).
    fc::ShutdownFlagged(dirTaskMu, dirTaskCv, dirStop);
    hb.SetStage("join_dir");
    EmitPhase("join_dir");
    for (auto& w : dirWorkers) {
        JoinDiag(w, "client-dir");
    }
    PrintClientCounters(enumerated, compared, unchanged, failed, transferred, deleted, pool.size(), lastEnum, lastCompared, lastUnchanged, lastFailed, lastTransferred, lastDeleted, true);
    // SyncDone is sent on every live lane so each per-connection server session (D-02)
    // terminates cleanly; auxiliary lanes that already failed are skipped.
    hb.SetStage("sync_done");
    EmitPhase("sync_done");
    for (auto& cptr : pool) {
        if (cptr->healthy.load()) {
            try {
                SendFrame(cptr->socket, Frame{MsgType::SyncDone, 0, {}});
            } catch (...) {
                // A lane that died between the last check and here is harmless at teardown.
            }
        }
    }
    // recvStop: D-03 whitelist (bare store; woken by the ShutdownBothRc loop below).
    // bigfile-write-path-fix: stopReceivers() also latches the receive budget.
    stopReceivers();
    for (auto& cptr : pool) {
        // 59 §3.3: log the immediate shutdown rc per lane (0 = clean SD_BOTH, else the
        // WSA error). Informational single stderr line; no retry, no control-flow change.
        const int rc = ShutdownBothRc(cptr->socket);
        std::cerr << "[recv] shutdown conn=" << cptr->connId << " rc=" << rc << std::endl;
    }
    hb.SetStage("join_recv");
    EmitPhase("join_recv");
    for (auto& cptr : pool) {
        JoinDiag(cptr->recvThread, "client-recv-final");
    }
    const bool success = (failed == 0);
    std::cout << "Sync completed. changed_files=" << transferred
              << " failed_files=" << failed
              << " elapsed=" << formatElapsed() << std::endl;
    hb.SetStage("exit");
    EmitPhase("exit", "code=" + std::to_string(success ? kExitOk : kExitFailedFiles));
    return success ? kExitOk : kExitFailedFiles;
    }  // while (reconnect session)
}

}  // namespace fc
