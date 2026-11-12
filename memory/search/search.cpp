#include "search.hpp"
#include <type_traits>
#include <atomic>
#include <iterator>
#include <chrono>

// Global state
std::vector<MemorySearchResult> g_searchResults;
int g_searchDepth = 0;
MemorySearchOptions g_currentOptions = {0};
std::atomic<int> g_scanPhase(0);
std::atomic<int> g_scanPercent(0);

int GetTypeSize(int type) {
    switch(type) {
    case 0: return 1;  // byte
    case 1: return 2;  // word
    case 2: return 4;  // dword
    case 3: return 8;  // qword
    case 4: return 4;  // float
    case 5: return 8;  // double
    case 6: // string
        return (int)strlen(g_currentOptions.stringValue);
    default: return 4;
    }
}

bool ValueMatches(const uint8_t* data, int type, const MemorySearchOptions& options) {
    switch(type) {
    case 0: // byte
        return *reinterpret_cast<const uint8_t*>(data) == options.value.byteVal;
    case 1: // word
        return *reinterpret_cast<const uint16_t*>(data) == options.value.wordVal;
    case 2: // dword
        return *reinterpret_cast<const uint32_t*>(data) == options.value.dwordVal;
    case 3: // qword
        return *reinterpret_cast<const uint64_t*>(data) == options.value.qwordVal;
    case 4: // float
        return fabs(*reinterpret_cast<const float*>(data) - options.value.floatVal) < 0.0001f;
    case 5: // double
        return fabs(*reinterpret_cast<const double*>(data) - options.value.doubleVal) < 0.0000001;
    case 6: // string
        return memcmp(data, options.stringValue, options.value.dwordVal) == 0;
    }
    return false;
}

void MemorySearch_FirstScan(DWORD pid) {
    if (!pid) {
        printf("[!] Invalid PID for first scan\n");
        return;
    }

    if (g_currentOptions.unknownInitial || g_currentOptions.compareType == COMPARE_UNKNOWN_INITIAL) {
        MemorySearch_FirstScanUnknown(pid);
        return;
    }

    // Full coverage: pull every readable VAD region for the process instead
    // of assuming everything lives in one contiguous module/image range.
    // This includes all modules, heaps, stacks, private allocations, and TEBs.
    std::vector<MemoryRegion> regions;
    if (!GetReadableMemoryRegions(pid, regions) || regions.empty()) {
        printf("[!] No readable memory regions found for PID %d\n", pid);
        return;
    }

    uint64_t totalSize = 0;
    for (const auto& r : regions) {
        totalSize += r.size;
    }

    printf("[>] Starting full-coverage scan: %zu regions, %.2f MB total\n",
           regions.size(), totalSize / (1024.0 * 1024.0));

    int result00 = start_mutex_lock();

    g_searchResults.clear();
    int typeSize = GetTypeSize(g_currentOptions.type);

    g_searchResults.reserve(INITIAL_RESERVE);

    if(result00 == 0){
        end_mutex_lock();
    }

    if (typeSize <= 0) {
        printf("[!] Invalid type size, aborting scan\n");
        return;
    }

    // Read in chunks
    const DWORD CHUNK_SIZE = 0x10000; // 64KB chunks
    std::vector<uint8_t> buffer(CHUNK_SIZE);

    uint64_t totalScanned = 0;
    size_t resultsFound = 0;
    uint64_t chunksFailed = 0;
    int lastProgress = 0;

    for (const auto& region : regions) {
        for (uint64_t offset = 0; offset < region.size; offset += CHUNK_SIZE) {
            uint64_t currentAddr = region.base + offset;
            DWORD bytesToRead = CHUNK_SIZE;

            if (offset + bytesToRead > region.size) {
                bytesToRead = (DWORD)(region.size - offset);
            }

            // Align to type size
            bytesToRead = (bytesToRead / typeSize) * typeSize;

            if (bytesToRead == 0) {
                totalScanned += (region.size - offset);
                break;
            }


            //    CreateScatterHandle();

            if (vmmdll_read(currentAddr, buffer.data(), bytesToRead)) {
                // Scan each position

                int result01 = start_mutex_lock();

                for (DWORD i = 0; i + (DWORD)typeSize <= bytesToRead; i += g_currentOptions.alignment) {
                    if (ValueMatches(&buffer[i], g_currentOptions.type, g_currentOptions) && g_searchResults.size() < RESERVE_SIZE) {
                        MemorySearchResult result;
                        result.address = currentAddr + i;
                        result.currentValue.resize(typeSize);
                        memcpy(result.currentValue.data(), &buffer[i], typeSize);
                        result.watched = false;
                        g_searchResults.push_back(std::move(result));
                        resultsFound++;
                    }
                }

                if (result01 == 0) {
                    end_mutex_lock();
                }

            } else {
                // Chunk failed to read (unmapped/guarded mid-region, transient
                // DMA glitch, etc.) — skip it rather than aborting the whole scan.
                chunksFailed++;
            }

            totalScanned += bytesToRead;

            // Print progress every 5%
            if (totalSize > 0) {
                int progress = (int)((totalScanned * 100) / totalSize);
                if (progress >= lastProgress + 5) {
                    printf("[>] Scan progress: %d%% (%zu results found)\r", progress, resultsFound);
                    lastProgress = progress;
                }
            }
        }
    }

    int result02 = start_mutex_lock();

    g_searchDepth = 1;

    if(result02 == 0){
        end_mutex_lock();
    }

    state1_s.g_isFirstScan = false;

    int result03 = start_mutex_lock();

    printf("\n[+] First scan complete! Found %zu results across %zu regions (%llu chunk reads failed)\n",
           g_searchResults.size(), regions.size(), (unsigned long long)chunksFailed);

    if(result03 == 0){
        end_mutex_lock();
    }
}

// ---------------------------------------------------------------------------
// Next-scan comparison helpers
// ---------------------------------------------------------------------------
template <typename T> static inline bool Eq(T a, T b) { return a == b; }
static inline bool Eq(float a, float b)   { return fabsf(a - b) < 0.0001f; }
static inline bool Eq(double a, double b) { return fabs(a - b) < 0.0000001; }

template <typename T>
static bool CompareNumeric(const uint8_t* now, const uint8_t* old, T target,
                           const MemorySearchOptions& o) {
    T c, p;
    memcpy(&c, now, sizeof(T));
    memcpy(&p, old, sizeof(T));
    const double dc = (double)c, dp = (double)p;
    const double tol = std::is_floating_point<T>::value ? 0.001 : 0.5;

    switch (o.compareType) {
    case 0: return Eq(c, target);                                  // exact
    case 1: return c > p;                                          // increased
    case 2: return c < p;                                          // decreased
    case 3: return memcmp(now, old, sizeof(T)) == 0;               // unchanged
    case 4: return memcmp(now, old, sizeof(T)) != 0;               // changed
    case 5: return fabs((dc - dp) - o.increasedBy) < tol;          // increased by
    case 6: return fabs((dp - dc) - o.decreasedBy) < tol;          // decreased by
    case 7: return fabs(dc - dp * (1.0 + o.increasedByPercent / 100.0)) < tol;
    case 8: return fabs(dc - dp * (1.0 - o.decreasedByPercent / 100.0)) < tol;
    }
    return false;
}

static bool CompareString(const uint8_t* now, const uint8_t* old, int len,
                          const MemorySearchOptions& o) {
    switch (o.compareType) {
    case 0: return memcmp(now, o.stringValue, len) == 0;
    case 3: return memcmp(now, old, len) == 0;
    case 4: return memcmp(now, old, len) != 0;
    }
    return false;
}

static bool NextMatches(const uint8_t* now, const uint8_t* old, int typeSize,
                        const MemorySearchOptions& o) {
    switch (o.type) {
    case 0: return CompareNumeric<uint8_t >(now, old, o.value.byteVal,   o);
    case 1: return CompareNumeric<uint16_t>(now, old, o.value.wordVal,   o);
    case 2: return CompareNumeric<uint32_t>(now, old, o.value.dwordVal,  o);
    case 3: return CompareNumeric<uint64_t>(now, old, o.value.qwordVal,  o);
    case 4: return CompareNumeric<float   >(now, old, o.value.floatVal,  o);
    case 5: return CompareNumeric<double  >(now, old, o.value.doubleVal, o);
    case 6: return CompareString(now, old, typeSize, o);
    }
    return false;
}

// Takes start_mutex_lock() on construction, releases on scope exit.
struct ScopedLock {
    int r;
    ScopedLock() : r(start_mutex_lock()) {}
    ~ScopedLock() { if (r == 0) end_mutex_lock(); }
};

// ---------------------------------------------------------------------------
// Unknown initial value  (Compare box entry "Unknown Initial Value", type 9)
//
// Snapshot phase: memory is read PAGE BY PAGE through scatter reads, so a page
// that cannot be read only costs that page (the old 64 KB chunk reads threw
// away all 16 pages when any one of them was unmapped). Runs of consecutive
// readable pages are kept as chunks.
//
// Compare phase: the same chunks are re-read the same way, survivors are
// appended to g_searchResults batch by batch, so the result list and count in
// the UI grow live while the scan runs.
// ---------------------------------------------------------------------------
struct SnapshotChunk {
    uint64_t base;
    std::vector<uint8_t> data;     // multiple of PAGE_SZ
};
static std::vector<SnapshotChunk> g_snapshot;
static int g_snapshotTypeSize  = 0;
static int g_snapshotAlignment = 0;
static std::atomic<unsigned> g_resetGen(0);   // bumped by Reset to cancel a running scan

#define SNAPSHOT_MAX_BYTES      (4ull << 30)   // stop snapshotting beyond 4 GB
#define SNAPSHOT_WRITABLE_ONLY  true           // game values live in writable memory

static const uint64_t PAGE_SZ         = 0x1000;
static const size_t   PAGES_PER_BATCH = 4096;  // 16 MB per DMA execute
// NOPAGING: never try to satisfy a read from pagefile/compressed memory (slow, and useless for scanning)
static const DWORD    SCAN_FLAGS      = VMMDLL_FLAG_NOCACHE | VMMDLL_FLAG_NOCACHEPUT | VMMDLL_FLAG_NOPAGING;

struct ScanRange { uint64_t start, end; };

// RAII: publishes the phase to the UI and clears it on every exit path
struct PhaseGuard {
    explicit PhaseGuard(int p) { g_scanPercent = 0; g_scanPhase = p; }
    ~PhaseGuard() { g_scanPhase = 0; g_scanPercent = 0; }
};

struct ScanTimer {
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    double secs() const {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    }
};

static void PrintProgress(const char* what, int percent, uint64_t pagesDone, uint64_t totalPages,
                          const ScanTimer& tm, uint64_t extra, const char* extraLabel) {
    const double el = tm.secs();
    const double mb = pagesDone * PAGE_SZ / (1024.0 * 1024.0);
    const double rate = el > 0.001 ? mb / el : 0.0;
    const double eta = (pagesDone > 0) ? el * (double)(totalPages - pagesDone) / (double)pagesDone : 0.0;
    printf("[>] %s %3d%%  %.0f MB read  %.0f MB/s  %.0fs elapsed, ~%.0fs left  (%llu %s)      \r",
           what, percent, mb, rate, el, eta, (unsigned long long)extra, extraLabel);
}

// Which pages to snapshot. Preferred source is the hardware page tables (PTE map):
// only WRITABLE pages that are actually RESIDENT. A VAD entry can describe gigabytes
// that were committed but never touched; reading those wastes minutes for nothing.
// Falls back to the VAD list (skipping mapped images/files) if the PTE map is unavailable.
#define SNAPSHOT_SKIP_IMAGE_AND_FILE true

static bool BuildScanRanges(DWORD pid, std::vector<ScanRange>& out,
                            uint64_t& totalPages, uint64_t& residentPages) {
    out.clear();
    totalPages = residentPages = 0;

    PVMMDLL_MAP_PTE pPte = NULL;
    if (VMMDLL_Map_GetPteU(hVMM, pid, 0, &pPte) && pPte) {
        for (DWORD i = 0; i < pPte->cMap; i++) {
            const PVMMDLL_MAP_PTEENTRY e = &pPte->pMap[i];
            if (!(e->fPage & VMMDLL_MEMMAP_FLAG_PAGE_W)) continue;     // writable only
            if (e->vaBase >= 0x0000800000000000ull) continue;           // user space only
            if (e->cPages == 0 || e->cSoftware >= e->cPages) continue;  // nothing resident

            const uint64_t s = e->vaBase, en = e->vaBase + e->cPages * PAGE_SZ;
            if (!out.empty() && out.back().end == s) out.back().end = en;
            else out.push_back({s, en});
            totalPages    += e->cPages;
            residentPages += e->cPages - e->cSoftware;
        }
        VMMDLL_MemFree(pPte);
        if (!out.empty()) return true;
        printf("[!] PTE map gave no writable resident pages, falling back to the VAD list\n");
    } else {
        printf("[!] PTE map unavailable, falling back to the VAD list\n");
    }

    std::vector<MemoryRegion> regions;
    if (!GetReadableMemoryRegions(pid, regions)) return false;
    for (const auto& r : regions) {
        if (!r.isWriteable) continue;
        if (SNAPSHOT_SKIP_IMAGE_AND_FILE && (r.type == "Image" || r.type == "File")) continue;
        const uint64_t s = r.base & ~(PAGE_SZ - 1);
        const uint64_t e = (r.base + r.size + PAGE_SZ - 1) & ~(PAGE_SZ - 1);   // also covers an inclusive vaEnd
        if (e <= s) continue;
        out.push_back({s, e});
        totalPages    += (e - s) / PAGE_SZ;
        residentPages += (e - s) / PAGE_SZ;
    }
    return !out.empty();
}

bool MemorySearch_HasSnapshot() {
    ScopedLock lk;
    return !g_snapshot.empty();
}

uint64_t MemorySearch_SnapshotBytes() {
    ScopedLock lk;
    uint64_t n = 0;
    for (const auto& c : g_snapshot) n += c.data.size();
    return n;
}

void MemorySearch_FirstScanUnknown(DWORD pid) {
    MemorySearchOptions opt;
    unsigned gen;
    {
        ScopedLock lk;
        opt = g_currentOptions;
        gen = g_resetGen.load();
    }

    const int typeSize = GetTypeSize(opt.type);
    if (opt.type == 6 || typeSize <= 0) {
        printf("[!] Unknown initial value needs a numeric type\n");
        return;
    }
    if (opt.alignment <= 0) opt.alignment = typeSize;

    std::vector<ScanRange> ranges;
    uint64_t totalPages = 0, residentPages = 0;
    if (!BuildScanRanges(pid, ranges, totalPages, residentPages)) {
        printf("[!] No writable memory to snapshot\n");
        return;
    }

    printf("[>] Taking snapshot: %zu ranges, %.1f MB to walk, %.1f MB resident\n", ranges.size(),
           totalPages * PAGE_SZ / (1024.0 * 1024.0), residentPages * PAGE_SZ / (1024.0 * 1024.0));

    PhaseGuard phase(1);
    ScanTimer timer;

    VMMDLL_SCATTER_HANDLE hS = VMMDLL_Scatter_Initialize(hVMM, pid, SCAN_FLAGS);
    if (!hS) {
        printf("[!] Failed to create scatter handle\n");
        return;
    }

    std::vector<uint8_t> buf((size_t)(PAGES_PER_BATCH * PAGE_SZ));
    std::vector<DWORD>   got(PAGES_PER_BATCH);
    std::vector<SnapshotChunk> chunks;

    uint64_t pagesDone = 0, pagesFailed = 0, bytesStored = 0;
    int lastProgress = -2;
    bool capped = false, cancelled = false;

    for (const ScanRange& rg : ranges) {
        for (uint64_t va = rg.start; va < rg.end && !capped && !cancelled; ) {
            const size_t n = (size_t)(std::min)((uint64_t)PAGES_PER_BATCH, (rg.end - va) / PAGE_SZ);

            VMMDLL_Scatter_Clear(hS, pid, SCAN_FLAGS);
            for (size_t i = 0; i < n; i++) {
                got[i] = 0;
                VMMDLL_Scatter_PrepareEx(hS, va + i * PAGE_SZ, (DWORD)PAGE_SZ,
                                         &buf[i * PAGE_SZ], &got[i]);
            }
            VMMDLL_Scatter_ExecuteRead(hS);

            // keep runs of consecutive successfully-read pages
            for (size_t i = 0; i < n; ) {
                if (got[i] != PAGE_SZ) { pagesFailed++; i++; continue; }
                size_t j = i;
                while (j < n && got[j] == PAGE_SZ) j++;

                SnapshotChunk c;
                c.base = va + i * PAGE_SZ;
                c.data.assign(buf.data() + i * PAGE_SZ, buf.data() + j * PAGE_SZ);
                bytesStored += c.data.size();
                chunks.push_back(std::move(c));
                i = j;
            }

            va += n * PAGE_SZ;
            pagesDone += n;
            if (bytesStored >= SNAPSHOT_MAX_BYTES) capped = true;
            if (g_resetGen.load() != gen) cancelled = true;

            const int progress = (int)(pagesDone * 100 / totalPages);
            g_scanPercent = progress;
            if (progress >= lastProgress + 1) {
                PrintProgress("Snapshot", progress, pagesDone, totalPages, timer,
                              bytesStored >> 20, "MB stored");
                lastProgress = progress;
            }
        }
        if (capped || cancelled) break;
    }
    VMMDLL_Scatter_CloseHandle(hS);

    if (cancelled) {
        printf("\n[!] Reset during snapshot, discarded\n");
        return;
    }
    if (capped) printf("\n[!] Snapshot hit the %llu MB cap, the rest of memory is not included\n",
               (unsigned long long)(SNAPSHOT_MAX_BYTES >> 20));

    {
        ScopedLock lk;
        g_snapshot = std::move(chunks);
        g_snapshotTypeSize  = typeSize;
        g_snapshotAlignment = opt.alignment;
        g_searchResults.clear();
        g_searchResults.shrink_to_fit();
        g_searchDepth = 1;
    }
    state1_s.g_isFirstScan = false;

    printf("\n[+] Snapshot taken in %.1fs: %.1f MB (%llu pages unreadable). Now pick Changed/Increased/etc. and press Next Scan\n",
           timer.secs(), bytesStored / (1024.0 * 1024.0), (unsigned long long)pagesFailed);
}

// Compares live memory with the snapshot. Survivors are appended to
// g_searchResults after every 16 MB batch, so the UI shows them as they appear.
static void NextScanFromSnapshot(DWORD pid) {
    MemorySearchOptions opt;
    std::vector<SnapshotChunk> snap;
    unsigned gen;
    {
        ScopedLock lk;
        opt = g_currentOptions;
        if (opt.type == 6 || GetTypeSize(opt.type) != g_snapshotTypeSize) {
            printf("[!] Type differs from the snapshot's: change it back or Reset\n");
            return;
        }
        gen  = g_resetGen.load();
        snap = std::move(g_snapshot);      // a snapshot is good for exactly one comparison
        g_snapshot.clear();
        g_searchResults.clear();
    }

    const int typeSize = g_snapshotTypeSize;
    const int step     = g_snapshotAlignment;

    uint64_t totalPages = 0;
    for (const auto& c : snap) totalPages += c.data.size() / PAGE_SZ;

    PhaseGuard phase(2);
    ScanTimer timer;
    printf("[>] Comparing %.1f MB against the snapshot...\n", totalPages * PAGE_SZ / (1024.0 * 1024.0));

    VMMDLL_SCATTER_HANDLE hS = VMMDLL_Scatter_Initialize(hVMM, pid, SCAN_FLAGS);
    if (!hS) {
        printf("[!] Failed to create scatter handle\n");
        return;
    }

    std::vector<uint8_t> buf((size_t)(PAGES_PER_BATCH * PAGE_SZ));
    std::vector<DWORD>   got(PAGES_PER_BATCH);
    std::vector<MemorySearchResult> batchHits;

    uint64_t pagesDone = 0, pagesFailed = 0, totalFound = 0;
    int lastProgress = -2;
    bool capped = false, cancelled = false;

    for (size_t ci = 0; ci < snap.size() && !capped && !cancelled; ci++) {
        const SnapshotChunk& c = snap[ci];
        const size_t chunkPages = c.data.size() / PAGE_SZ;

        for (size_t pg = 0; pg < chunkPages && !capped && !cancelled; ) {
            const size_t n = (std::min)(PAGES_PER_BATCH, chunkPages - pg);

            VMMDLL_Scatter_Clear(hS, pid, SCAN_FLAGS);
            for (size_t i = 0; i < n; i++) {
                got[i] = 0;
                VMMDLL_Scatter_PrepareEx(hS, c.base + (pg + i) * PAGE_SZ, (DWORD)PAGE_SZ,
                                         &buf[i * PAGE_SZ], &got[i]);
            }
            VMMDLL_Scatter_ExecuteRead(hS);

            for (size_t i = 0; i < n; i++) {
                if (got[i] != PAGE_SZ) { pagesFailed++; continue; }

                const uint8_t* now = &buf[i * PAGE_SZ];
                const uint8_t* old = &c.data[(pg + i) * PAGE_SZ];
                const uint64_t pageVa = c.base + (pg + i) * PAGE_SZ;

                for (uint64_t off = 0; off + typeSize <= PAGE_SZ; off += step) {
                    if (!NextMatches(now + off, old + off, typeSize, opt)) continue;

                    MemorySearchResult r;
                    r.address = pageVa + off;
                    r.currentValue.assign(now + off, now + off + typeSize);
                    r.previousValue.assign(old + off, old + off + typeSize);
                    r.watched = false;
                    batchHits.push_back(std::move(r));
                }
            }

            // publish this batch: results show up in the UI while the scan runs
            if (g_resetGen.load() != gen) {
                cancelled = true;
            } else if (!batchHits.empty()) {
                ScopedLock lk;
                g_searchResults.insert(g_searchResults.end(),
                                       std::make_move_iterator(batchHits.begin()),
                                       std::make_move_iterator(batchHits.end()));
                totalFound = g_searchResults.size();
            }
            batchHits.clear();
            if (totalFound >= RESERVE_SIZE) capped = true;

            pg += n;
            pagesDone += n;

            const int progress = (int)(pagesDone * 100 / (totalPages ? totalPages : 1));
            g_scanPercent = progress;
            if (progress >= lastProgress + 1) {
                PrintProgress("Compare ", progress, pagesDone, totalPages, timer, totalFound, "results");
                lastProgress = progress;
            }
        }
    }
    VMMDLL_Scatter_CloseHandle(hS);

    if (cancelled) {
        printf("\n[!] Reset during scan, stopped\n");
        return;
    }

    {
        ScopedLock lk;
        g_searchDepth++;
        totalFound = g_searchResults.size();
    }
    printf("\n[+] Snapshot compare complete in %.1fs: %llu results%s (%llu pages unreadable)\n",
           timer.secs(), (unsigned long long)totalFound, capped ? " (capped)" : "",
           (unsigned long long)pagesFailed);
}

void MemorySearch_NextScan(DWORD pid) {
    {
        bool haveSnapshot;
        int cmp;
        { ScopedLock lk; haveSnapshot = !g_snapshot.empty(); cmp = g_currentOptions.compareType; }

        if (cmp == COMPARE_UNKNOWN_INITIAL) {
            printf("[!] Unknown Initial Value is a First Scan option. Pick Changed/Increased/... for Next Scan\n");
            return;
        }
        if (haveSnapshot) { NextScanFromSnapshot(pid); return; }
    }

    MemorySearchOptions opt;
    size_t total;
    {
        ScopedLock lk;
        opt = g_currentOptions;          // consistent snapshot for the whole pass
        total = g_searchResults.size();
    }

    if (total == 0) {
        printf("[!] No results to scan\n");
        return;
    }

    const int typeSize = (opt.type == 6) ? (int)strlen(opt.stringValue) : GetTypeSize(opt.type);
    if (typeSize <= 0 || typeSize > 256) {
        printf("[!] Invalid type size, aborting scan\n");
        return;
    }

    printf("[>] Starting next scan on %zu results...\n", total);

    // One scatter handle for the whole pass. Requests are queued per batch and
    // issued as ONE batched DMA operation, instead of one PCIe round trip per
    // address. Results are already address-sorted (they came from an ascending
    // first scan), so neighbouring addresses share pages and get merged.
    const DWORD  FLAGS = SCAN_FLAGS;              // fresh data, no pagefile attempts
    const size_t BATCH = 16384;

    VMMDLL_SCATTER_HANDLE hS = VMMDLL_Scatter_Initialize(hVMM, pid, FLAGS);
    if (!hS) {
        printf("[!] Failed to create scatter handle\n");
        return;
    }

    std::vector<uint8_t> readBuf(BATCH * (size_t)typeSize);
    std::vector<DWORD>   readLen(BATCH);

    // Only survivors are recorded: their index and their freshly read bytes.
    std::vector<size_t>  keepIdx;
    std::vector<uint8_t> keepBytes;

    size_t failedReads = 0;
    bool   aborted = false;

    for (size_t base = 0; base < total && !aborted; base += BATCH) {
        const size_t cnt = (std::min)(BATCH, total - base);

        {   // queue this batch's reads (short lock, no DMA while locked)
            ScopedLock lk;
            if (g_searchResults.size() != total) { aborted = true; break; }

            VMMDLL_Scatter_Clear(hS, pid, FLAGS);
            for (size_t k = 0; k < cnt; k++) {
                readLen[k] = 0;
                VMMDLL_Scatter_PrepareEx(hS, g_searchResults[base + k].address,
                                         (DWORD)typeSize,
                                         &readBuf[k * (size_t)typeSize], &readLen[k]);
            }
        }

        VMMDLL_Scatter_ExecuteRead(hS);           // the actual DMA, no lock held

        {   // evaluate
            ScopedLock lk;
            if (g_searchResults.size() != total) { aborted = true; break; }

            for (size_t k = 0; k < cnt; k++) {
                if (readLen[k] != (DWORD)typeSize) { failedReads++; continue; }

                const MemorySearchResult& r = g_searchResults[base + k];
                if ((int)r.currentValue.size() != typeSize) continue;   // type changed since last scan

                const uint8_t* now = &readBuf[k * (size_t)typeSize];
                if (NextMatches(now, r.currentValue.data(), typeSize, opt)) {
                    keepIdx.push_back(base + k);
                    keepBytes.insert(keepBytes.end(), now, now + typeSize);
                }
            }
        }

        printf("[>] Scanning... %zu/%zu\r", base + cnt, total);
    }

    VMMDLL_Scatter_CloseHandle(hS);

    if (aborted) {
        printf("\n[!] Results changed during scan (reset?), scan discarded\n");
        return;
    }

    // Publish: compact survivors to the front in place (keepIdx is ascending
    // and keepIdx[j] >= j, so we never overwrite an unread survivor), swap
    // old/new value buffers so no heap allocation is needed, then truncate.
    size_t kept = keepIdx.size();
    {
        ScopedLock lk;
        for (size_t j = 0; j < kept; j++) {
            const size_t src = keepIdx[j];
            MemorySearchResult& dst = g_searchResults[j];
            if (src != j) dst = std::move(g_searchResults[src]);

            const uint8_t* nv = &keepBytes[j * (size_t)typeSize];
            dst.previousValue.swap(dst.currentValue);
            dst.currentValue.assign(nv, nv + typeSize);
        }
        g_searchResults.erase(g_searchResults.begin() + kept, g_searchResults.end());
        if (kept < total / 2) g_searchResults.shrink_to_fit();   // give the memory back
        g_searchDepth++;
    }

    printf("\n[+] Next scan complete: %zu results found (depth: %d, %zu read failures)\n",
           kept, g_searchDepth, failedReads);
}

void MemorySearch_Reset() {
    {
        ScopedLock lk;      // Reset is called from the UI thread while scans run on the worker thread
        g_resetGen++;       // tells a running scan to stop publishing
        g_snapshot.clear();
        g_snapshot.shrink_to_fit();
        g_searchResults.clear();
        g_searchDepth = 0;
    }

    printf("[+] Search reset\n");
}

void MemorySearch_AddWatch(int index) {
    if (index >= 0 && index < (int)g_searchResults.size()) {
        g_searchResults[index].watched = true;
        printf("[+] Added watch at index %d (0x%llX)\n",
               index, g_searchResults[index].address);
    }
}

void MemorySearch_RemoveWatch(int index) {
    if (index >= 0 && index < (int)g_searchResults.size()) {
        g_searchResults[index].watched = false;
        printf("[+] Removed watch at index %d\n", index);
    }
}

bool MemorySearch_WriteValue(uint64_t address, uint64_t newValue, int type) {
    bool success = false;

    switch(type) {
    case 0: { // byte
        uint8_t val = (uint8_t)newValue;
        success = vmmdll_write(address, &val, 1);
        break;
    }
    case 1: { // word
        uint16_t val = (uint16_t)newValue;
        success = vmmdll_write(address, &val, 2);
        break;
    }
    case 2: { // dword
        uint32_t val = (uint32_t)newValue;
        success = vmmdll_write(address, &val, 4);
        break;
    }
    case 3: // qword
    case 5: // double (same size)
        success = vmmdll_write(address, &newValue, 8);
        break;
    case 4: { // float
        float val = (float)newValue;
        success = vmmdll_write(address, &val, 4);
        break;
    }
    }

    if (success) {
        printf("[+] Successfully wrote to 0x%llX\n", address);

        // Update the result if it exists
        for (auto& result : g_searchResults) {
            if (result.address == address) {
                int typeSize = GetTypeSize(type);
                result.currentValue.resize(typeSize);
                memcpy(result.currentValue.data(), &newValue, typeSize);
                break;
            }
        }
    } else {
        printf("[!] Failed to write to 0x%llX\n", address);
    }

    return success;
}
