#include "hle_stubs.h"
#include "aurora_events.h"
#include "custom_cheats.h"
#include "det_clock.h"
#include "isa/big_endian.h"
#include "hle/dvd_contract.h"
#include "hle/runtime_parse_helpers.h"
#include "memory.h"

#include <aurora/gfx.h>

// Defined in hle/vi.cpp. Used to guard and time-shift the game-thread room shader wait on PowerVR BXM.
bool VI_HLE_IsAdvancingRetrace();
void VI_HLE_SetLoadingWait(bool active);
void VI_HLE_ShiftClockAfterWait(uint64_t waitedNs);

// Defined in hle/gx/gx_objects.cpp. DVD reads are DMA-class writes to guest
// RAM: the game brackets them with DCInvalidateRange (not a flush), so the GX
// layer's caches must be notified explicitly that these bytes changed.
extern "C" void GxNotifyGuestRamDmaWrite(uint32_t addr, uint32_t size);
#include "hle/storage/riivolution.h"
#include "remake_gate.h"
#include "../../../disc/disc_extract.h"
#include "ppc_runtime.h"
#include "recomp_mod_loader.h"
#include "runtime_config.h"
#include "runtime_log.h"
#include "runtime_product.h"
#include "system_bridge.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__ANDROID__)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <vector>
#include <string>
#include <map>
#include <unordered_set>
#include <filesystem>
#include <iostream>
#include <fstream>
#include <mutex>
#include <atomic>
#include <chrono>
#include <memory>
#include <thread>
#include <unordered_map>
#include <sstream>
#include <utility>

namespace fs = std::filesystem;

// ============================================================================
// Configuration
// ============================================================================

// The extracted ISO "DATA" folder. We map its "files" subfolder to the DVD
// root "/" and its "sys" subfolder to "/sys/". The root is user-owned input:
// it is never embedded into or copied by the public runtime.
static fs::path g_dvdRoot;
static std::once_flag g_dvdRootOnce;

// Read mode: dvd_root names the ISO or RVZ itself, and the game's files are read from it in place.
// Their host paths are then <image>/files/... and <image>/sys/..., names only (ImageHostPath), kept
// here with where each one's bytes are. Both are set once, before the game reads anything.
struct ImageFile {
    uint64_t offset = 0;
    uint64_t size = 0;
};
static std::unique_ptr<disc::GameDisc> g_discImage;
static std::unordered_map<fs::path::string_type, ImageFile> g_imageFiles;

static fs::path ImageHostPath(const fs::path& image, const std::string& discPath) {
    return image / fs::path(discPath).make_preferred();
}

static const ImageFile* FindImageFile(const fs::path& hostPath) {
    if (!g_discImage) {
        return nullptr;
    }
    const auto it = g_imageFiles.find(hostPath.native());
    return it != g_imageFiles.end() ? &it->second : nullptr;
}

static uint32_t CurrentDiscGameCode() {
    return RuntimeHle::CurrentGameCode(0x534D4E45u); // SMNE fallback
}

// ============================================================================
// DVD Constants & Structures
// ============================================================================

#define DVD_STATE_FATAL_ERROR  -1
#define DVD_STATE_END           0
#define DVD_STATE_BUSY          1
#define DVD_STATE_WAITING       2
#define DVD_STATE_COVER_CLOSED  3
#define DVD_STATE_NO_DISK       4
#define DVD_STATE_COVER_OPEN    5

// Offsets in DVD Command Block (OS standard)
#define DVD_CB_OFFSET_STATE       0x0C
#define DVD_CB_OFFSET_TRANSFERRED 0x20
#define DVD_FILEINFO_OFFSET_ADDR  0x30
#define DVD_FILEINFO_OFFSET_LEN   0x34

struct DVDFileEntry {
    fs::path hostPath;
    std::string dvdPath;  // Virtual Wii path (e.g., "/Race/Course.szs")
    uint32_t size;
    uint32_t discOffsetWords = 0;
    bool isDirectory = false;
};

struct FstFileEntry {
    uint32_t start;
    uint32_t end;
    uint32_t size;
    std::string dvdPath;
    fs::path hostPath;
};

// Global State
static std::vector<DVDFileEntry> g_fileEntries;

// ============================================================================
// Host read cache
// ============================================================================

// The game's reads (course and object archives, and the music it streams while playing) run on the
// one host thread every guest thread shares, so a slow read stalls the frame. Each read used to open
// the file again, which on a busy PC (antivirus and sync filters, a hard disk) took long enough to
// drop frames during play. On Windows the whole disc (about 340 MB) is read into memory once, on a
// background thread at the lowest I/O priority, and reads are then served from it. Android does the
// same on phones with 3 GB of RAM or more (the game itself takes under 1 GB): there the game files
// sit in the app's shared storage, where every open goes through FUSE, and a scene change's reads
// cost 30-110 ms of its load frame on a Pixel 3 XL. Until the cache has a file, Android reads it
// with pread on a descriptor kept open, so a file is opened once rather than on every read.
namespace {

// A cached file: heap bytes on Windows, a read-only file mapping on Android. The mapping lives in
// the page cache, so under memory pressure the kernel drops its pages (a later read faults them
// back from storage) instead of lmkd killing the game, as 0.9 GiB of heap did on a 6 GB Redmi.
struct CachedBytes {
    std::vector<uint8_t> owned;
    void* map = nullptr;
    const uint8_t* data = nullptr;
    size_t size = 0;
    CachedBytes() = default;
    CachedBytes(const CachedBytes&) = delete;
    CachedBytes& operator=(const CachedBytes&) = delete;
    ~CachedBytes() {
#if defined(__ANDROID__)
        if (map != nullptr) ::munmap(map, size);
#endif
    }
};
using FileBytes = std::shared_ptr<const CachedBytes>;
std::mutex g_readCacheMutex;
std::unordered_map<fs::path::string_type, FileBytes> g_readCache;
std::atomic<uint64_t> g_dvdReadNanos{0};
std::atomic<uint32_t> g_dvdReads{0};

FileBytes CachedFile(const fs::path& path) {
    std::lock_guard lock(g_readCacheMutex);
    const auto it = g_readCache.find(path.native());
    return it != g_readCache.end() ? it->second : nullptr;
}

#if defined(__ANDROID__)
// Files the game has read, kept open (with their sizes), so the next read of one skips the open.
struct OpenFile {
    int fd = -1;
    uint64_t size = 0;
    uint64_t lastUse = 0;
};
std::mutex g_openFilesMutex;
std::unordered_map<fs::path::string_type, OpenFile> g_openFiles;
uint64_t g_openFilesClock = 0;
constexpr size_t kMaxOpenFiles = 96;

// ReadExact's contract (whole range or a failure saying why) with pread on a kept descriptor.
bool ReadWithOpenFile(const fs::path& path, uint64_t offset, uint32_t length, std::vector<uint8_t>& destination,
                      DvdReadContract::HostReadFailure& failure) {
    failure = DvdReadContract::HostReadFailure::None;
    OpenFile file;
    {
        std::lock_guard lock(g_openFilesMutex);
        if (auto it = g_openFiles.find(path.native()); it != g_openFiles.end()) {
            it->second.lastUse = ++g_openFilesClock;
            file = it->second;
        } else {
            const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
            struct stat st {};
            if (fd < 0 || ::fstat(fd, &st) != 0) {
                if (fd >= 0) ::close(fd);
                failure = DvdReadContract::HostReadFailure::MissingFile;
                return false;
            }
            if (g_openFiles.size() >= kMaxOpenFiles) {
                auto oldest = g_openFiles.begin();
                for (auto i = g_openFiles.begin(); i != g_openFiles.end(); ++i) {
                    if (i->second.lastUse < oldest->second.lastUse) oldest = i;
                }
                ::close(oldest->second.fd);
                g_openFiles.erase(oldest);
            }
            file = {fd, static_cast<uint64_t>(st.st_size), ++g_openFilesClock};
            g_openFiles.emplace(path.native(), file);
        }
        // The read stays under the lock: the preload thread never closes descriptors, but a later
        // read evicting this one could.
        if (offset >= file.size) {
            failure = DvdReadContract::HostReadFailure::BadOffset;
            return false;
        }
        if (length > file.size - offset) {
            failure = DvdReadContract::HostReadFailure::ShortRead;
            return false;
        }
        destination.resize(length);
        uint64_t done = 0;
        while (done < length) {
            const ssize_t got = ::pread(file.fd, destination.data() + done, length - done,
                                        static_cast<off_t>(offset + done));
            if (got <= 0) {
                failure = DvdReadContract::HostReadFailure::ShortRead;
                return false;
            }
            done += static_cast<uint64_t>(got);
        }
    }
    return true;
}
#endif

// ReadExact's contract for a file of the disc image (Read mode).
bool ReadImageFile(const ImageFile& file, uint64_t offset, uint32_t length, std::vector<uint8_t>& destination,
                   DvdReadContract::HostReadFailure& failure) {
    failure = DvdReadContract::HostReadFailure::None;
    if (offset >= file.size) {
        failure = DvdReadContract::HostReadFailure::BadOffset;
        return false;
    }
    if (length > file.size - offset) {
        failure = DvdReadContract::HostReadFailure::ShortRead;
        return false;
    }
    destination.resize(length);
    std::string error;
    if (!g_discImage->Read(file.offset + offset, destination.data(), length, &error)) {
        RT_LOGF(RT_TAG_DVD, "ERROR: reading the game file: %s\n", error.c_str());
        failure = DvdReadContract::HostReadFailure::ShortRead;
        return false;
    }
    return true;
}

bool ReadHostFile(const fs::path& path, uint64_t offset, uint32_t length, std::vector<uint8_t>& destination,
                  DvdReadContract::HostReadFailure& failure) {
    const auto start = std::chrono::steady_clock::now();
    bool ok = false;
    if (const ImageFile* image = FindImageFile(path)) {
        ok = ReadImageFile(*image, offset, length, destination, failure);
    } else if (const FileBytes bytes = CachedFile(path)) {
        failure = DvdReadContract::HostReadFailure::None;
        if (offset >= bytes->size) {
            failure = DvdReadContract::HostReadFailure::BadOffset;
        } else if (length > bytes->size - offset) {
            failure = DvdReadContract::HostReadFailure::ShortRead;
        } else {
            destination.assign(bytes->data + offset, bytes->data + offset + length);
            ok = true;
        }
    } else {
#if defined(__ANDROID__)
        ok = ReadWithOpenFile(path, offset, length, destination, failure);
#else
        ok = DvdReadContract::ReadExact(path, offset, length, destination, failure);
#endif
    }
    g_dvdReadNanos.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                       std::chrono::steady_clock::now() - start)
                                                       .count()),
                             std::memory_order_relaxed);
    g_dvdReads.fetch_add(1, std::memory_order_relaxed);
    return ok;
}

// Bytes the preload has read so far, and -1 once it is off; the stall watchdog prints them.
std::atomic<int64_t> g_preloadBytes{0};

void StartReadCachePreload() {
    if (g_discImage) {
        // Nothing to map: the image is compressed or encrypted. Its decoded pieces are cached instead.
        RT_LOGF(RT_TAG_DVD, "read cache: off (reading the game file in place)\n");
        g_preloadBytes.store(-1, std::memory_order_relaxed);
        return;
    }
#if defined(__ANDROID__)
    const uint64_t ram = static_cast<uint64_t>(sysconf(_SC_PHYS_PAGES)) * static_cast<uint64_t>(sysconf(_SC_PAGE_SIZE));
    // On the heap the preload held ~0.9 GiB for the whole session: on a 4 GB phone (3.8 GiB
    // reported) that left under 0.1 GiB free in battle and lmkd killed the game. Mapped files are
    // page cache the kernel can take back, so 3 GB phones and up keep it now.
    if (ram < (3ull << 30) || std::getenv("RE4_NO_DVD_PRELOAD") != nullptr) {
        RT_LOGF(RT_TAG_DVD, "read cache: off (%llu MiB of RAM)\n", static_cast<unsigned long long>(ram >> 20));
        g_preloadBytes.store(-1, std::memory_order_relaxed);
        return;
    }
#endif
#if defined(_WIN32) || defined(__ANDROID__)
    constexpr uint64_t kCacheLimitBytes = 1ull << 30;  // mods can be larger than the disc; stop at 1 GiB
    std::vector<fs::path> paths;
    for (const DVDFileEntry& entry : g_fileEntries) {
        if (!entry.isDirectory && entry.size > 0) {
            paths.push_back(entry.hostPath);
        }
    }
    std::thread([paths = std::move(paths)] {
#if defined(_WIN32)
        ::SetThreadPriority(::GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
#else
        setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), 19);  // the lowest: never ahead of the game
#endif
        const auto start = std::chrono::steady_clock::now();
        uint64_t total = 0;
        size_t files = 0;
        for (const fs::path& path : paths) {
            std::error_code ec;
            const uint64_t size = fs::file_size(path, ec);
            if (ec || size == 0 || total + size > kCacheLimitBytes || CachedFile(path)) {
                continue;
            }
            auto bytes = std::make_shared<CachedBytes>();
            bytes->size = static_cast<size_t>(size);
#if defined(__ANDROID__)
            const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
            if (fd < 0) {
                continue;
            }
            void* map = ::mmap(nullptr, bytes->size, PROT_READ, MAP_SHARED, fd, 0);
            ::close(fd);
            if (map == MAP_FAILED) {
                continue;
            }
            ::madvise(map, bytes->size, MADV_WILLNEED);
            // Touch every page here, at the lowest priority, so the game's reads find them resident.
            const long page = sysconf(_SC_PAGE_SIZE) > 0 ? sysconf(_SC_PAGE_SIZE) : 4096;
            volatile uint8_t sink = 0;
            for (size_t at = 0; at < bytes->size; at += static_cast<size_t>(page)) {
                sink = sink + static_cast<const volatile uint8_t*>(map)[at];
            }
            (void)sink;
            bytes->map = map;
            bytes->data = static_cast<const uint8_t*>(map);
#else
            std::ifstream file(path, std::ios::binary);
            bytes->owned.resize(bytes->size);
            if (!file.read(reinterpret_cast<char*>(bytes->owned.data()), static_cast<std::streamsize>(size))) {
                continue;
            }
            bytes->data = bytes->owned.data();
#endif
            {
                std::lock_guard lock(g_readCacheMutex);
                g_readCache.emplace(path.native(), FileBytes(std::move(bytes)));
            }
            total += size;
            ++files;
            g_preloadBytes.store(static_cast<int64_t>(total), std::memory_order_relaxed);
        }
#if defined(_WIN32)
        ::SetThreadPriority(::GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
#endif
        RT_LOG(RT_TAG_DVD) << "read cache: " << files << " file(s), " << (total >> 20) << " MiB in "
                           << std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now() - start)
                                  .count()
                           << " ms" << std::endl;
    }).detach();
#endif
}

}  // namespace

// Time spent in the game's disc reads since start, and how many (slow-frame breakdowns take deltas).
uint64_t DvdReadNanosTotal() { return g_dvdReadNanos.load(std::memory_order_relaxed); }
uint32_t DvdReadCount() { return g_dvdReads.load(std::memory_order_relaxed); }
int64_t DvdPreloadBytes() { return g_preloadBytes.load(std::memory_order_relaxed); }

static std::map<std::string, int32_t> g_pathToEntry;
// Maps each published file's disc range back to its runtime entry.
struct PublishedExtent {
    uint64_t startBytes = 0;
    uint64_t endBytes = 0;
    int32_t entryIndex = -1;
};
static std::vector<PublishedExtent> g_publishedExtents;
static bool g_dvdInitialized = false;
static std::vector<FstFileEntry> g_fstFiles;
static bool g_fstLoaded = false;
static std::unordered_set<std::string> g_loggedReadErrors;
static constexpr int32_t kDvdFatalError = -3;

extern "C" void DVDInit_8015EA1C();

// This MEM2 region is reserved at startup for the published FST.
extern "C" uint32_t g_dvdFstReservedBase;
extern "C" uint32_t g_dvdFstReservedSize;

// Byte-wise copy into guest RAM plus the DMA notification the GX caches need.
// A fully writable 1 MiB page takes the bytes in one copy: Write8's fast path there is a plain
// store with nothing tracked, and a scene's archives (hundreds of KB each) were a quarter of a
// level's load frame on a Galaxy S26 Ultra byte by byte. Any other page (code, guarded sub-pages)
// keeps Write8 for each byte.
static void CopyToGuestAsDma(uint32_t dest, const uint8_t* data, size_t size) {
    size_t done = 0;
    while (done < size) {
        const uint32_t address = dest + static_cast<uint32_t>(done);
        const uint32_t page = address >> MemoryInline::kPageShift;
        const size_t pageLeft = (size_t{1} << MemoryInline::kPageShift) - (address & MemoryInline::kPageMask);
        const size_t chunk = std::min(size - done, pageLeft);
        if (const uintptr_t bias = MemoryInline::g_fullWritablePageBias[page]; bias != 0) {
            std::memcpy(reinterpret_cast<uint8_t*>((bias - 1u) + address), data + done, chunk);
        } else {
            for (size_t i = 0; i < chunk; ++i) {
                Memory::Write8(address + static_cast<uint32_t>(i), data[done + i]);
            }
        }
        done += chunk;
    }
    GxNotifyGuestRamDmaWrite(dest, static_cast<uint32_t>(size));
}

// Host path strings only ever leave this module as UTF-8 display text.
static std::string HostPathText(const fs::path& path) {
    return RuntimeConfigFile::PathToUtf8(path);
}

static bool IsDvdDataRoot(const fs::path& path) {
    std::error_code ec;
    return fs::is_directory(path, ec) && !ec &&
           fs::is_directory(path / "files", ec) && !ec &&
           fs::is_regular_file(path / "sys" / "fst.bin", ec) && !ec;
}

// Single fatal idiom for this module: crash artifacts under `reason`, the same
// text in the popup, a non-zero exit code, and no second generic report from
// the atexit handler.
[[noreturn]] static void FailDvd(const char* reason, const char* category,
                                 const std::string& details) {
    RuntimeCrash::WriteCrashArtifacts(reason, details);
    SetRuntimeExitCode(EXIT_FAILURE);
    ShowRuntimeFatalPopup(category, details);
    MarkFatalErrorReported();
    std::exit(EXIT_FAILURE);
}

[[noreturn]] static void FailDvdRoot(const char* source, const fs::path& path = {}) {
    RT_LOGF(RT_TAG_DVD, "ERROR: %s", source);
    if (!path.empty()) {
        std::fprintf(stderr, ": %s", HostPathText(path).c_str());
    }
    std::fprintf(stderr,
                 "\n[dvd] Set [paths] dvd_root in Config.toml to your Resident Evil 4 Wii edition, "
                 "extracted with Dolphin's Extract Entire Disc.\n");
    std::string details = source ? source : "The configured DVD root could not be opened.";
    if (!path.empty()) {
        details += "\n\nPath: ";
        details += HostPathText(path);
    }
    details += "\n\nSet [paths] dvd_root in Config.toml to your Resident Evil 4 Wii edition "
               "(RB4E08), extracted with Dolphin's Extract Entire Disc.";
    FailDvd("dvd_root", "DVD data is unavailable", details);
}

// Read mode's failures: about the player's ISO or RVZ, not a folder to configure.
[[noreturn]] static void FailGameFile(const std::string& reason, const fs::path& path) {
    RT_LOGF(RT_TAG_DVD, "ERROR: %s: %s\n", reason.c_str(), HostPathText(path).c_str());
    FailDvd("dvd_root", "The game file can't be read", reason + "\n\nChoose the game file again in the app.");
}

// Read mode: opens the image at `path` and lists its files.
static void OpenDiscImage(const fs::path& path) {
    disc::ReadAt read = disc::OpenFile(path);
    if (!read) {
        FailGameFile("Couldn't open the game file. It may have been moved, renamed or deleted.", path);
    }
    std::string message;
    g_discImage = disc::GameDisc::Open(std::move(read), message);
    if (!g_discImage) {
        FailGameFile("Couldn't read the game file: " + message, path);
    }
    for (const disc::DiscFile& file : g_discImage->Files()) {
        g_imageFiles[ImageHostPath(path, file.path).native()] = {file.offset, file.size};
    }
    RT_LOGF(RT_TAG_DVD, "reading the game in place from %s (%zu files)\n", HostPathText(path).c_str(),
            g_discImage->Files().size());
}

static const fs::path& GetDvdRoot() {
    std::call_once(g_dvdRootOnce, []() {
        fs::path path = RuntimeConfigFile::ResolvedDvdRoot();
        if (path.empty()) {
            // Config.toml without [paths] (the app could not write it this start): the app's own
            // unpacked game sits in "game" beside it.
            const fs::path beside = RuntimeConfigFile::ResolveConfigPath().parent_path() / "game";
            if (IsDvdDataRoot(beside)) {
                RT_LOGF(RT_TAG_DVD, "no dvd_root configured; using %s\n", HostPathText(beside).c_str());
                path = beside;
            }
        }
        if (path.empty()) {
            FailDvdRoot("No DVD root is configured");
        }
        std::error_code ec;
        if (disc::IsOpenedFile(path) || fs::is_regular_file(path, ec)) {
            OpenDiscImage(path);
            g_dvdRoot = path;
            return;
        }
        if (!IsDvdDataRoot(path)) {
            FailDvdRoot("Configured DVD root is not an extracted DATA directory", path);
        }
        g_dvdRoot = path;
    });

    return g_dvdRoot;
}

static std::string NormalizePath(const std::string& path);
static fs::path ResolveDvdMappedHostPath(const std::string& dvdPath, const fs::path& fallbackHostPath);

static void InvokeDvdCallback(uint32_t callbackPtr, int32_t result, uint32_t fileInfoPtr) {
    if (callbackPtr == 0) {
        return;
    }
    if (!TranslatedFunctionRegistry::FindByAddressPtr(callbackPtr)) {
        return;
    }
    auto& cpu = GetPersistentCpuContext();
    cpu.gpr[3] = static_cast<uint32_t>(result);
    cpu.gpr[4] = fileInfoPtr;
    InvokeIndirectCpu(callbackPtr, &cpu);
}

// RE4's sound stream reader (0x801720E0) calls DVDReadAsyncPrio and only then sets its dvd_busy flag
// (stream+0x96); its callback (0x801722DC) clears it. Called inside the read, the callback ran first, the
// flag stayed set, the stream never closed and kept its voice works: later voice streams found none
// ("STR SND_VOICE L is not available") and cutscene dialog went silent. Its completion waits for the next
// retrace, as a real drive's would; every other caller keeps the immediate callback.
constexpr uint32_t kSoundStreamReadCallback = 0x801722DC;
struct DeferredDvdCallback {
    uint32_t callback;
    int32_t result;
    uint32_t fileInfo;
};
static std::mutex g_deferredDvdMutex;
static std::vector<DeferredDvdCallback> g_deferredDvdCallbacks;

static void CompleteDvdRead(uint32_t callbackPtr, int32_t result, uint32_t fileInfoPtr) {
    if (callbackPtr == kSoundStreamReadCallback) {
        std::lock_guard<std::mutex> lock(g_deferredDvdMutex);
        g_deferredDvdCallbacks.push_back({callbackPtr, result, fileInfoPtr});
        return;
    }
    InvokeDvdCallback(callbackPtr, result, fileInfoPtr);
}

void DVD_HLE_RunDeferredCallbacks() {
    std::vector<DeferredDvdCallback> due;
    {
        std::lock_guard<std::mutex> lock(g_deferredDvdMutex);
        due.swap(g_deferredDvdCallbacks);
    }
    for (const DeferredDvdCallback& entry : due) {
        InvokeDvdCallback(entry.callback, entry.result, entry.fileInfo);
    }
}

// Same shape as InvokeDvdCallback minus the command block: the DVDLow callbacks
// take only a result, so r4 is deliberately left untouched here.
static void InvokeDvdLowCallback(uint32_t callbackPtr, int32_t result) {
    if (callbackPtr == 0) {
        return;
    }
    if (!TranslatedFunctionRegistry::FindByAddressPtr(callbackPtr)) {
        return;
    }
    auto& cpu = GetPersistentCpuContext();
    cpu.gpr[3] = static_cast<uint32_t>(result);
    InvokeIndirectCpu(callbackPtr, &cpu);
}

static void ReportDvdReadError(const std::string& hostPath,
                               int64_t offset,
                               uint32_t length,
                               const char* reason) {
    const std::string key = hostPath + "\n" + std::to_string(offset);
    if (!g_loggedReadErrors.insert(key).second) {
        return;
    }

    RT_LOGF(RT_TAG_DVD,
                 "ERROR: DVD read failed: host=\"%s\" offset=%lld (0x%llx) "
                 "length=%u: %s\n",
                 hostPath.c_str(),
                 static_cast<long long>(offset),
                 static_cast<unsigned long long>(offset),
                 length,
                 reason ? reason : "unknown read error");
}

extern std::string g_lastMissingPath;
static int32_t DvdReadFatal(uint32_t fileInfoPtr,
                            const std::string& hostPath,
                            int64_t offset,
                            uint32_t length,
                            const char* reason) {
    ReportDvdReadError(hostPath, offset, length, reason);
    if (!g_lastMissingPath.empty()) {
        RT_LOGF(RT_TAG_DVD, "  last path the game could not open: %s\n", g_lastMissingPath.c_str());
    }
    try {
        Memory::Write32(fileInfoPtr + DVD_CB_OFFSET_STATE,
                        static_cast<uint32_t>(DVD_STATE_FATAL_ERROR));
        Memory::Write32(fileInfoPtr + DVD_CB_OFFSET_TRANSFERRED, 0);
    } catch (const Memory::AccessViolation&) {
    }
    return kDvdFatalError;
}

static void LoadFstIndex() {
    if (g_fstLoaded) {
        return;
    }
    g_fstLoaded = true;

    std::vector<uint8_t> data;
    if (const ImageFile* image = FindImageFile(ImageHostPath(GetDvdRoot(), "sys/fst.bin"))) {
        data.resize(static_cast<size_t>(image->size));
        if (data.size() < 12 || !g_discImage->Read(image->offset, data.data(), data.size())) {
            return;
        }
    } else {
        const fs::path fstPath = GetDvdRoot() / "sys" / "fst.bin";
        std::ifstream fstFile(fstPath, std::ios::binary);
        if (!fstFile.is_open()) {
            return;
        }

        fstFile.seekg(0, std::ios::end);
        const std::streamsize size = fstFile.tellg();
        fstFile.seekg(0, std::ios::beg);
        if (size < 12) {
            return;
        }

        data.resize(static_cast<size_t>(size));
        fstFile.read(reinterpret_cast<char*>(data.data()), size);
        if (!fstFile) {
            return;
        }
    }

    const uint32_t entryCount = BigEndian::Read32(&data[8]);
    if (entryCount == 0 || entryCount > 0x10000) {
        return;
    }

    const size_t entriesSize = static_cast<size_t>(entryCount) * 12;
    if (entriesSize >= data.size()) {
        return;
    }

    const size_t stringBase = entriesSize;

    struct DirFrame {
        uint32_t endIndex;
        std::string path;
    };

    std::vector<DirFrame> stack;
    stack.push_back({entryCount, std::string()});

    g_fstFiles.clear();
    g_fstFiles.reserve(entryCount / 2);

    for (uint32_t i = 1; i < entryCount; ++i) {
        while (!stack.empty() && i >= stack.back().endIndex) {
            stack.pop_back();
        }
        if (stack.empty()) {
            break;
        }

        const size_t entryOff = static_cast<size_t>(i) * 12;
        const uint32_t nameWord = BigEndian::Read32(&data[entryOff]);
        const uint8_t type = static_cast<uint8_t>(nameWord >> 24);
        const uint32_t nameOffset = nameWord & 0x00FFFFFFu;
        if (stringBase + nameOffset >= data.size()) {
            break;
        }

        const char* namePtr = reinterpret_cast<const char*>(&data[stringBase + nameOffset]);
        std::string name(namePtr);

        if (type != 0) {
            const uint32_t nextIndex = BigEndian::Read32(&data[entryOff + 8]);
            std::string dirPath = stack.back().path;
            if (!dirPath.empty()) {
                dirPath += "/";
            }
            dirPath += name;
            stack.push_back({nextIndex, dirPath});
            continue;
        }

        const uint32_t fileOffset = BigEndian::Read32(&data[entryOff + 4]);
        const uint32_t fileSize = BigEndian::Read32(&data[entryOff + 8]);

        std::string relPath = stack.back().path;
        if (!relPath.empty()) {
            relPath += "/";
        }
        relPath += name;

        const uint64_t startBytes64 = static_cast<uint64_t>(fileOffset) * 4ull;
        if (startBytes64 > 0xFFFFFFFFu) {
            continue;
        }
        const uint32_t startBytes = static_cast<uint32_t>(startBytes64);
        const uint32_t endBytes = startBytes + fileSize;

        FstFileEntry entry;
        entry.start = startBytes;
        entry.end = endBytes;
        entry.size = fileSize;
        entry.dvdPath = "/" + relPath;
        const fs::path baseHostPath = GetDvdRoot() / "files" / fs::path(relPath);
        entry.hostPath = ResolveDvdMappedHostPath(entry.dvdPath, baseHostPath);
        g_fstFiles.push_back(std::move(entry));
    }

    std::sort(g_fstFiles.begin(), g_fstFiles.end(),
              [](const FstFileEntry& a, const FstFileEntry& b) { return a.start < b.start; });

}

static const PublishedExtent* FindPublishedExtentForByteOffset(uint64_t offset) {
    if (g_publishedExtents.empty()) {
        return nullptr;
    }

    auto it = std::upper_bound(
        g_publishedExtents.begin(), g_publishedExtents.end(), offset,
        [](uint64_t value, const PublishedExtent& extent) { return value < extent.startBytes; });
    if (it == g_publishedExtents.begin()) {
        return nullptr;
    }
    --it;
    if (offset >= it->startBytes && offset < it->endBytes) {
        return &(*it);
    }
    return nullptr;
}

struct AbsReadResult {
    const DVDFileEntry* entry = nullptr;
    uint32_t fileOffset = 0;
    uint32_t readLength = 0;
};

static bool ResolveAbsRead(uint32_t offset, uint32_t length, AbsReadResult& out) {
    // The extent table is available after DVDInit publishes the FST.
    DVDInit_8015EA1C();
    const PublishedExtent* extent = FindPublishedExtentForByteOffset(offset);
    uint64_t effectiveOffset = offset;

    if (!extent) {
        // Accept both byte offsets and the FST's four-byte word offsets.
        const uint64_t scaledOffset = static_cast<uint64_t>(offset) * 4ull;
        extent = FindPublishedExtentForByteOffset(scaledOffset);
        if (extent) {
            effectiveOffset = scaledOffset;
        }
    }

    if (!extent) {
        return false;
    }

    const DVDFileEntry& entry = g_fileEntries[extent->entryIndex];
    const uint32_t fileOffset = static_cast<uint32_t>(effectiveOffset - extent->startBytes);
    uint32_t readLength = length;
    if (readLength == 0 || fileOffset + readLength > entry.size) {
        readLength = entry.size - fileOffset;
    }

    out.entry = &entry;
    out.fileOffset = fileOffset;
    out.readLength = readLength;
    return true;
}

// Helper: Normalize paths (Windows backslash -> forward slash, lowercase for lookup)
static std::string NormalizePath(const std::string& path) {
    return DvdFstContract::NormalizeLookupPath(path);
}

static void RegisterFileEntry(std::string dvdPath, const fs::path& hostPath, uint32_t size) {
    dvdPath = DvdFstContract::CanonicalizePath(dvdPath);

    DVDFileEntry fileEntry;
    fileEntry.hostPath = hostPath;
    fileEntry.dvdPath = dvdPath;
    fileEntry.size = size;

    const int32_t entryNum = static_cast<int32_t>(g_fileEntries.size());
    g_fileEntries.push_back(std::move(fileEntry));
    g_pathToEntry[NormalizePath(dvdPath)] = entryNum;
}

// True when a disc path already has an entry (vanilla disc or an earlier
// overlay registration). Uses the same canonicalization as RegisterFileEntry.
static bool DvdEntryExists(const std::string& dvdPath) {
    return g_pathToEntry.find(NormalizePath(DvdFstContract::CanonicalizePath(dvdPath))) !=
           g_pathToEntry.end();
}

// Walk `root` and hand every entry to `visit`. Uses the error_code iterator forms so an
// unreadable entry doesn't abort the rest of the overlay. `announceErrors` keeps the
// disc-index scan noisy and the by-name mapping quiet, matching each caller's old behavior.
template <typename Visit>
static void WalkDirectory(const fs::path& root, bool recursive, bool announceErrors, Visit&& visit) {
    std::error_code ec;

    if (!recursive) {
        for (const auto& entry : fs::directory_iterator(
                 root, fs::directory_options::skip_permission_denied, ec)) {
            if (ec) {
                break;
            }
            visit(entry);
        }
        return;
    }

    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
    if (ec) {
        if (announceErrors) {
            RT_LOG(RT_TAG_DVD) << "WARNING: cannot enumerate " << HostPathText(root) << ": "
                      << ec.message() << std::endl;
        }
        return;
    }

    const fs::recursive_directory_iterator end;
    while (it != end) {
        const fs::directory_entry entry = *it;

        it.increment(ec);
        if (ec) {
            if (announceErrors) {
                RT_LOG(RT_TAG_DVD) << "WARNING: stopped enumerating " << HostPathText(root) << ": "
                          << ec.message() << std::endl;
                return;
            }
            visit(entry);
            return;
        }

        visit(entry);
    }
}

// Helper: Scan directory and build file index.
// addNewFiles=false is Riivolution's create="false": only files already on
// the disc may be replaced, nothing new is added.
static void ScanDirectory(const fs::path& root, const std::string& virtualPrefix,
                          bool recursive = true, bool addNewFiles = true) {
    std::error_code ec;
    if (!fs::exists(root, ec)) {
        return;
    }

    const auto registerEntry = [&](const fs::directory_entry& entry) {
        std::error_code entryEc;
        if (!entry.is_regular_file(entryEc) || entryEc) {
            return;
        }

        const std::uintmax_t size = fs::file_size(entry.path(), entryEc);
        if (entryEc) {
            RT_LOG(RT_TAG_DVD) << "WARNING: skipping " << HostPathText(entry.path()) << ": "
                      << entryEc.message() << std::endl;
            return;
        }

        const fs::path relative = fs::relative(entry.path(), root, entryEc);
        if (entryEc) {
            return;
        }

        std::string prefix = virtualPrefix.empty() ? "/" : virtualPrefix;
        if (prefix.back() != '/' && prefix.back() != '\\') {
            prefix += "/";
        }
        std::string dvdPath = prefix + HostPathText(relative);
        if (!addNewFiles && !DvdEntryExists(dvdPath)) {
            return;
        }
        RegisterFileEntry(std::move(dvdPath), entry.path(), static_cast<uint32_t>(size));
    };

    WalkDirectory(root, recursive, /*announceErrors=*/true, registerEntry);
}

// Riivolution <folder> without a disc path: replace disc files that share a
// filename with a file in the external folder (Dolphin's
// FindFilenameNodeInFST behavior, applied across the whole index).
static void ApplyFolderByNameMapping(const RuntimeRiivolution::Mapping& mapping) {
    // Snapshot the current index: matches by filename may only target entries
    // that exist before this mapping, and RegisterFileEntry appends.
    std::map<std::string, std::vector<std::string>> discPathsByName;
    const size_t entryCount = g_fileEntries.size();
    for (size_t i = 0; i < entryCount; ++i) {
        const std::string& dvdPath = g_fileEntries[i].dvdPath;
        const size_t lastSlash = dvdPath.rfind('/');
        std::string name = lastSlash == std::string::npos ? dvdPath : dvdPath.substr(lastSlash + 1);
        RuntimeHle::LowerInPlace(name);
        if (!name.empty()) {
            discPathsByName[name].push_back(dvdPath);
        }
    }

    uint32_t replaced = 0;
    const auto applyEntry = [&](const fs::directory_entry& entry) {
        std::error_code entryEc;
        if (!entry.is_regular_file(entryEc) || entryEc) {
            return;
        }
        std::string name = HostPathText(entry.path().filename());
        RuntimeHle::LowerInPlace(name);
        const auto matches = discPathsByName.find(name);
        if (matches == discPathsByName.end()) {
            return;
        }
        const std::uintmax_t size = fs::file_size(entry.path(), entryEc);
        if (entryEc) {
            return;
        }
        for (const std::string& dvdPath : matches->second) {
            RegisterFileEntry(dvdPath, entry.path(), static_cast<uint32_t>(size));
            ++replaced;
        }
    };

    WalkDirectory(mapping.hostPath, mapping.recursive, /*announceErrors=*/false, applyEntry);

    RT_LOG(RT_TAG_DVD) << HostPathText(mapping.hostPath) << ": replaced " << replaced
              << " disc file(s) by filename" << std::endl;
}

struct VanillaDiscInfo {
    std::string dvdPath;
    fs::path hostPath;
    uint32_t size = 0;
};

struct ModScanReport {
    std::unordered_set<std::string> replacedPaths;
    std::unordered_set<std::string> usedExtraPaths;
    std::vector<std::string> loadedLines;  // written to Mods/Loaded.txt for Android UI
};

// Snapshot of the unmodded disc files and the paths replaced by mods, populated once in DVDInit.
static std::unordered_map<std::string, VanillaDiscInfo> g_vanillaDisc;
static std::unordered_set<std::string> g_modReplacedPaths;

// Wii MEM1 fixed archive buffers (proven from main.dol 0x80115BCC / ReadPlayerData 0x80141160 /
// ReadWepData 0x80141590):
//   PL_DATA_ADDR  = 0x804F0000 .. 0x80634000 -> 0x144000 (1,327,104 bytes)
//   WEP_DATA_ADDR = 0x80634000 .. 0x806A4000 -> 0x070000 (  458,752 bytes)
static constexpr uint32_t kWiiPlDataRoom = 0x144000u;
static constexpr uint32_t kWiiWepDataRoom = 0x70000u;

static bool EndsWithIgnoreCase(std::string_view text, std::string_view suffix) {
    if (text.size() < suffix.size()) return false;
    const size_t start = text.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(text[start + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

static bool StartsWithIgnoreCase(std::string_view text, std::string_view prefix) {
    if (text.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(text[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

static bool ReadFilePrefix(const fs::path& hostPath, uint64_t offset, uint32_t length, std::vector<uint8_t>& out) {
    DvdReadContract::HostReadFailure failure{};
    return ReadHostFile(hostPath, offset, length, out, failure) && out.size() == length;
}

static bool ModsConvertDisabledByEnv() {
    const char* v = std::getenv("RE4_MODS_CONVERT");
    return v != nullptr && v[0] == '0';
}

static bool ModsBigPlayerDisabledByEnv() {
    const char* v = std::getenv("RE4_MODS_BIG_PLAYER");
    return v != nullptr && v[0] == '0';
}

static bool ValidateMoveDatFile(const fs::path& hostPath, uint32_t size, std::string& reasonOut) {
    if (size < 0x40u || size > kRemakeMoveSize) {
        reasonOut = "not a valid movement archive";
        return false;
    }
    std::vector<uint8_t> head;
    const uint32_t headLen = std::min<uint32_t>(size, 0x200u);
    if (!ReadFilePrefix(hostPath, 0, headLen, head)) {
        reasonOut = "not a valid movement archive";
        return false;
    }
    const uint32_t count = BigEndian::Read32(&head[0]);
    if (count < 2u || count > 64u || 0x10u + count * 8u > size || 0x10u + count * 4u > head.size()) {
        reasonOut = "not a valid movement archive";
        return false;
    }
    uint32_t prev = 0;
    uint32_t at0 = 0, at1 = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t at = BigEndian::Read32(&head[0x10u + i * 4u]);
        if (at < 0x10u + count * 8u || at >= size || (at & 3u) != 0u || (i > 0 && at < prev)) {
            reasonOut = "not a valid movement archive";
            return false;
        }
        if (i == 0) at0 = at;
        if (i == 1) at1 = at;
        prev = at;
    }
    if (at1 - at0 < 8u) {
        reasonOut = "not a valid movement archive";
        return false;
    }
    std::vector<uint8_t> tab;
    if (!ReadFilePrefix(hostPath, at0, 8u, tab) || std::memcmp(tab.data(), "MOV1", 4) != 0) {
        reasonOut = "not a valid movement archive";
        return false;
    }
    const uint32_t n = BigEndian::Read32(&tab[4]);
    if (n < 1u || n > 32u || 8u + n * 12u > at1 - at0) {
        reasonOut = "not a valid movement archive";
        return false;
    }
    return true;
}

static bool ValidateReactDatFile(const fs::path& hostPath, uint32_t size, std::string& reasonOut) {
    if (size < 0x40u || size > kRemakeReactSize) {
        reasonOut = "not a valid reactions archive";
        return false;
    }
    std::vector<uint8_t> head;
    const uint32_t headLen = std::min<uint32_t>(size, 0x300u);
    if (!ReadFilePrefix(hostPath, 0, headLen, head)) {
        reasonOut = "not a valid reactions archive";
        return false;
    }
    const uint32_t count = BigEndian::Read32(&head[0]);
    if (count < 2u || count > 128u || 0x10u + count * 8u > size || 0x10u + count * 4u > head.size()) {
        reasonOut = "not a valid reactions archive";
        return false;
    }
    uint32_t prev = 0, at0 = 0, at1 = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t at = BigEndian::Read32(&head[0x10u + i * 4u]);
        if (at < 0x10u + count * 8u || at >= size || (at & 3u) != 0u || (i > 0 && at < prev)) {
            reasonOut = "not a valid reactions archive";
            return false;
        }
        if (i == 0) at0 = at;
        if (i == 1) at1 = at;
        prev = at;
    }
    if (at1 - at0 < 8u) {
        reasonOut = "not a valid reactions archive";
        return false;
    }
    std::vector<uint8_t> tab;
    if (!ReadFilePrefix(hostPath, at0, 8u, tab) || std::memcmp(tab.data(), "RCT1", 4) != 0) {
        reasonOut = "not a valid reactions archive";
        return false;
    }
    const uint32_t n = BigEndian::Read32(&tab[4]);
    if (n < 1u || n > 64u || 8u + n * 8u > at1 - at0) {
        reasonOut = "not a valid reactions archive";
        return false;
    }
    return true;
}

static bool ValidateMeleeDatFile(const fs::path& hostPath, uint32_t size, std::string& reasonOut) {
    if (size < 0x40u || size > kRemakeMeleeSize) {
        reasonOut = "not a valid melee archive";
        return false;
    }
    std::vector<uint8_t> head;
    const uint32_t headLen = std::min<uint32_t>(size, 0x200u);
    if (!ReadFilePrefix(hostPath, 0, headLen, head)) {
        reasonOut = "not a valid melee archive";
        return false;
    }
    const uint32_t count = BigEndian::Read32(&head[0]);
    if (count < 2u || count > 40u || 0x10u + count * 8u > size || 0x10u + count * 4u > head.size()) {
        reasonOut = "not a valid melee archive";
        return false;
    }
    uint32_t prev = 0;
    bool hasMove = false;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t at = BigEndian::Read32(&head[0x10u + i * 4u]);
        if (at < 0x10u + count * 8u || at >= size || (at & 3u) != 0u || (i > 0 && at < prev)) {
            reasonOut = "not a valid melee archive";
            return false;
        }
        if (i > 0 && i - 1u < 16u && at > prev) {
            hasMove = true;
        }
        prev = at;
    }
    if (!hasMove && count <= 16u && size > prev) {
        hasMove = true;
    }
    if (!hasMove) {
        reasonOut = "not a valid melee archive";
        return false;
    }
    return true;
}

static bool ValidateFinishDatFile(const fs::path& hostPath, uint32_t size, std::string& reasonOut) {
    if (size < 0x44u || size > kRemakeFinishSize) {
        reasonOut = "not a valid finishers archive";
        return false;
    }
    std::vector<uint8_t> head;
    const uint32_t headLen = std::min<uint32_t>(size, 0x1020u);
    if (!ReadFilePrefix(hostPath, 0, headLen, head)) {
        reasonOut = "not a valid finishers archive";
        return false;
    }
    const uint32_t count = BigEndian::Read32(&head[0]);
    if (count < 2u || count > 0x400u || 0x10u + count * 8u > size ||
        0x10u + count * 4u > head.size() || BigEndian::Read32(&head[4]) != 0u) {
        reasonOut = "not a valid finishers archive";
        return false;
    }
    uint32_t prev = 0;
    uint32_t at0 = 0, at1 = size;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t at = BigEndian::Read32(&head[0x10u + i * 4u]);
        if (at < 0x10u + count * 8u || at >= size || (at & 3u) != 0u || (i > 0 && at < prev)) {
            reasonOut = "not a valid finishers archive";
            return false;
        }
        if (i == 0) at0 = at;
        if (i == 1) at1 = at;
        prev = at;
    }
    if (at1 - at0 < 8u) {
        reasonOut = "not a valid finishers archive";
        return false;
    }
    std::vector<uint8_t> tab;
    if (!ReadFilePrefix(hostPath, at0, 8u, tab)) {
        reasonOut = "not a valid finishers archive";
        return false;
    }
    const bool fin2 = std::memcmp(tab.data(), "FIN2", 4) == 0;
    const bool fin1 = std::memcmp(tab.data(), "FIN1", 4) == 0;
    const uint32_t rec = fin2 ? 72u : 60u;
    const uint32_t n = (fin2 || fin1) ? BigEndian::Read32(&tab[4]) : 0u;
    if ((!fin2 && !fin1) || n < 1u || n > 32u || 8u + n * rec > at1 - at0) {
        reasonOut = "not a valid finishers archive";
        return false;
    }
    return true;
}

static bool ValidateQuickSlotWavFile(const fs::path& hostPath, uint32_t size, std::string& reasonOut) {
    if (size < 44u || size > 4u * 1024u * 1024u) {
        reasonOut = "not a 16-bit PCM WAV";
        return false;
    }
    std::vector<uint8_t> d;
    DvdReadContract::HostReadFailure failure{};
    if (!ReadHostFile(hostPath, 0, size, d, failure) || d.size() < 44u ||
        std::memcmp(d.data(), "RIFF", 4) != 0 || std::memcmp(d.data() + 8, "WAVE", 4) != 0) {
        reasonOut = "not a 16-bit PCM WAV";
        return false;
    }
    auto le16 = [](const uint8_t* p) -> uint16_t { return static_cast<uint16_t>(p[0] | (p[1] << 8)); };
    auto le32 = [](const uint8_t* p) -> uint32_t {
        return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
    };
    uint32_t format = 0, channels = 0, rate = 0, bits = 0;
    for (size_t at = 12; at + 8 <= d.size();) {
        const uint32_t chunkSize = le32(d.data() + at + 4);
        const uint8_t* body = d.data() + at + 8;
        const size_t avail = std::min<size_t>(chunkSize, d.size() - at - 8);
        if (std::memcmp(d.data() + at, "fmt ", 4) == 0 && avail >= 16) {
            format = le16(body);
            channels = le16(body + 2);
            rate = le32(body + 4);
            bits = le16(body + 14);
        } else if (std::memcmp(d.data() + at, "data", 4) == 0) {
            if (format == 1u && bits == 16u && (channels == 1u || channels == 2u) && rate >= 8000u &&
                rate <= 96000u && avail >= 2u * channels) {
                return true;
            }
            reasonOut = "not a 16-bit PCM WAV";
            return false;
        }
        at += 8u + chunkSize + (chunkSize & 1u);
    }
    reasonOut = "not a 16-bit PCM WAV";
    return false;
}

static bool g_hasOversizedPlayerMod = false;
uint32_t DvdGetDrsPart0Size(const std::string& dvdPath);

bool DvdBigPlayerModsEnabled() {
    return !ModsBigPlayerDisabledByEnv();
}

bool DvdHasOversizedPlayerMod() {
    return DvdBigPlayerModsEnabled() && g_hasOversizedPlayerMod;
}

static fs::path ResolveModsDir() {
    if (const char* envDir = std::getenv("RE4_MODS_DIR"); envDir != nullptr && envDir[0] != '\0') {
        return RuntimeConfigFile::PathFromUtf8(envDir);
    }
    return RuntimeConfigFile::ResolveConfigPath().parent_path() / "Mods";
}

static fs::path NormalizeForCompare(const fs::path& p) {
    std::error_code ec;
    fs::path n = fs::weakly_canonical(p, ec);
    if (ec) n = p.lexically_normal();
    return n;
}

static bool IsSubpathOf(const fs::path& child, const fs::path& parent, std::string& relOut) {
    std::string c = HostPathText(NormalizeForCompare(child));
    std::string p = HostPathText(NormalizeForCompare(parent));
    std::replace(c.begin(), c.end(), '\\', '/');
    std::replace(p.begin(), p.end(), '\\', '/');
    while (c.size() > 1 && c.back() == '/') c.pop_back();
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    std::string cl = c, pl = p;
#ifdef _WIN32
    RuntimeHle::LowerInPlace(cl);
    RuntimeHle::LowerInPlace(pl);
#endif
    if (cl.size() <= pl.size() + 1 || cl.compare(0, pl.size(), pl) != 0 || cl[pl.size()] != '/') {
        return false;
    }
    relOut = c.substr(pl.size() + 1);
    return !relOut.empty();
}

static std::string ComputeModPackName(const fs::path& packRoot) {
    std::string rel;
    if (IsSubpathOf(packRoot, ResolveModsDir(), rel)) {
        return rel;
    }
    return HostPathText(packRoot.filename());
}

static fs::path ResolveModsCacheBase(const fs::path& overlayRoot) {
    const fs::path modsDir = ResolveModsDir();
    std::string rel;
    if (IsSubpathOf(overlayRoot, modsDir, rel)) {
        return modsDir / ".converted";
    }
    if (const char* envDir = std::getenv("RE4_MODS_DIR"); envDir != nullptr && envDir[0] != '\0') {
        return RuntimeConfigFile::PathFromUtf8(envDir) / ".converted";
    }
    if (!overlayRoot.empty() && overlayRoot.has_parent_path()) {
        return overlayRoot.parent_path() / ".converted";
    }
    return modsDir / ".converted";
}

static bool CheckModBufferSize(const std::string& normDvdPath, uint32_t part0Size, uint32_t discP0Size,
                               std::string& reasonOut) {
    if (StartsWithIgnoreCase(normDvdPath, "/em/pl")) {
        const uint32_t room = DvdBigPlayerModsEnabled() ? kBigPlayerSize : std::max(kWiiPlDataRoom, discP0Size);
        if (part0Size > room) {
            reasonOut = "too large for the game's buffer (" + std::to_string(part0Size) + " > " +
                        std::to_string(room) + ")";
            return false;
        }
    } else if (StartsWithIgnoreCase(normDvdPath, "/em/wep")) {
        const uint32_t room = std::max(kWiiWepDataRoom, discP0Size);
        if (part0Size > room) {
            reasonOut = "too large for the game's buffer (" + std::to_string(part0Size) + " > " +
                        std::to_string(room) + ")";
            return false;
        }
    }
    return true;
}

struct ParsedDrsPart0 {
    uint32_t p0Size = 0;
    uint32_t p1Size = 0;
    uint32_t p1Off = 0;
    uint32_t cnt = 0;
    uint32_t offsetCount = 0;                     // cnt+3 when tag table is present, else cnt
    bool hasTags = false;
    std::vector<uint32_t> offs;                   // 1-based [1..offsetCount]
    std::unordered_map<uint32_t, uint32_t> sizes; // non-zero offset -> byte span
};

static bool ParseDrsPart0FromBytes(const std::vector<uint8_t>& data, ParsedDrsPart0& out) {
    if (data.size() < 0x420u) return false;
    const uint32_t p0Size = BigEndian::Read32(&data[0x24]);
    const uint32_t p0Off = BigEndian::Read32(&data[0x2C]);
    if (p0Off != 0x400u || p0Size == 0 || static_cast<uint64_t>(p0Off) + p0Size > data.size()) return false;
    const uint32_t p1Size = BigEndian::Read32(&data[0x44]);
    const uint32_t p1Off = BigEndian::Read32(&data[0x4C]);
    if (p1Size != 0 && static_cast<uint64_t>(p1Off) + p1Size > data.size()) return false;
    const uint32_t cnt = BigEndian::Read32(&data[p0Off]);
    if (cnt == 0 || cnt >= 4096u || static_cast<uint64_t>(cnt + 1u) * 4u > p0Size) return false;

    // RE4 .drs archives with an embedded REL store:
    //   [0]            = cnt (number of data entries in slots [4..cnt+3])
    //   [1]            = offset of embedded REL (at the end of part 0)
    //   [2..3]         = 0, 0
    //   [4..cnt+3]     = cnt entry offsets (total offset slots = cnt+3)
    //   [cnt+4..2*cnt+3] = cnt 4-byte ASCII type tags ("EFF", "TPL", "BIN", "FCV", "SEQ")
    // padded to 32 bytes before the first entry's bytes.
    uint32_t offsetCount = cnt;
    bool hasTags = false;
    const uint64_t taggedHeaderBytes = ((static_cast<uint64_t>(2u) * cnt + 4u) * 4u + 31u) & ~31ull;
    if (taggedHeaderBytes <= p0Size) {
        uint32_t minNz = p0Size;
        bool validTagged = true;
        for (uint32_t i = 1u; i <= cnt + 3u; ++i) {
            const uint32_t o = BigEndian::Read32(&data[p0Off + i * 4u]);
            if (o >= p0Size) {
                validTagged = false;
                break;
            }
            if (o != 0u && o < minNz) minNz = o;
        }
        if (validTagged && minNz >= taggedHeaderBytes) {
            offsetCount = cnt + 3u;
            hasTags = true;
        }
    }

    out.p0Size = p0Size;
    out.p1Size = p1Size;
    out.p1Off = p1Off;
    out.cnt = cnt;
    out.offsetCount = offsetCount;
    out.hasTags = hasTags;
    out.offs.assign(offsetCount + 1u, 0u);
    std::vector<uint32_t> uniqueOffs;
    uniqueOffs.reserve(offsetCount + 1u);
    for (uint32_t i = 1u; i <= offsetCount; ++i) {
        const uint32_t o = BigEndian::Read32(&data[p0Off + i * 4u]);
        if (o >= p0Size) return false;
        out.offs[i] = o;
        if (o != 0u) uniqueOffs.push_back(o);
    }
    uniqueOffs.push_back(p0Size);
    std::sort(uniqueOffs.begin(), uniqueOffs.end());
    uniqueOffs.erase(std::unique(uniqueOffs.begin(), uniqueOffs.end()), uniqueOffs.end());
    out.sizes.clear();
    for (size_t i = 0; i + 1 < uniqueOffs.size(); ++i) {
        out.sizes[uniqueOffs[i]] = uniqueOffs[i + 1] - uniqueOffs[i];
    }
    return true;
}

static bool TryConvertGcDrsToWii(const std::string& normDvdPath, const std::string& packName,
                                 const fs::path& overlayRoot, const VanillaDiscInfo& vanilla,
                                 const fs::path& modPath, uint32_t modSize, uint32_t modCnt, uint32_t discCnt,
                                 uint32_t discP0Size, fs::path& outPath, uint32_t& outSize, bool& outCached,
                                 std::string& reasonOut) {
    // Only convert when entry counts match (or if trailing extras are strictly empty, checked below).
    if (modCnt != discCnt) {
        reasonOut = "entry count differs (" + std::to_string(modCnt) + " vs disc " + std::to_string(discCnt) +
                    "), left out";
        return false;
    }

    // Build cache path: <ModsDir>/.converted/<pack>/<disc path>
    std::string relDvd = vanilla.dvdPath;
    while (!relDvd.empty() && (relDvd.front() == '/' || relDvd.front() == '\\')) relDvd.erase(relDvd.begin());
    const fs::path cachePath = ResolveModsCacheBase(overlayRoot) / RuntimeConfigFile::PathFromUtf8(packName) /
                               RuntimeConfigFile::PathFromUtf8(relDvd);
    fs::path metaPath = cachePath;
    metaPath += ".meta";

    std::error_code ec;
    const auto mtime = fs::last_write_time(modPath, ec);
    const int64_t mtimeTicks = ec ? 0 : static_cast<int64_t>(mtime.time_since_epoch().count());

    // Fast path: check cache validity (v2, modSize, modMtime, discSize, cached file exists and size matches).
    {
        std::ifstream metaIn(metaPath, std::ios::binary);
        std::string ver;
        uint32_t cModSize = 0, cDiscSize = 0, cOutSize = 0, cOutP0Size = 0;
        int64_t cMtime = 0;
        if (metaIn && (metaIn >> ver >> cModSize >> cMtime >> cDiscSize >> cOutSize >> cOutP0Size) &&
            ver == "v2" && cModSize == modSize && cMtime == mtimeTicks && cDiscSize == vanilla.size &&
            cOutSize >= 0x420u) {
            std::error_code cacheEc;
            if (fs::is_regular_file(cachePath, cacheEc) && !cacheEc &&
                fs::file_size(cachePath, cacheEc) == cOutSize && !cacheEc) {
                if (!CheckModBufferSize(normDvdPath, cOutP0Size, discP0Size, reasonOut)) {
                    return false;
                }
                outPath = cachePath;
                outSize = cOutSize;
                outCached = true;
                return true;
            }
        }
    }

    std::vector<uint8_t> discBytes, modBytes;
    DvdReadContract::HostReadFailure failure{};
    if (!ReadHostFile(vanilla.hostPath, 0, vanilla.size, discBytes, failure) || discBytes.size() != vanilla.size ||
        !ReadHostFile(modPath, 0, modSize, modBytes, failure) || modBytes.size() != modSize) {
        reasonOut = "failed to read archive for GC/PC conversion";
        return false;
    }

    ParsedDrsPart0 discDrs, modDrs;
    if (!ParseDrsPart0FromBytes(discBytes, discDrs) || !ParseDrsPart0FromBytes(modBytes, modDrs)) {
        reasonOut = "not a disc-format archive";
        return false;
    }
    if (modDrs.cnt != discDrs.cnt || modDrs.offsetCount != discDrs.offsetCount ||
        modDrs.hasTags != discDrs.hasTags) {
        reasonOut = "entry count differs (" + std::to_string(modDrs.cnt) + " vs disc " +
                    std::to_string(discDrs.cnt) + "), left out";
        return false;
    }

    // Rebuild part 0 in the disc's layout: header (offset table + 4-byte ASCII type tags), then
    // entries 2..offsetCount from the mod (preserving shared source offsets and 32-byte alignment),
    // and finally entry 1 (the Wii REL) at the end so ReadWepData/ReadPlayerData see the exact
    // archive/module split (relSize = totalSize - entry1).
    const uint32_t cnt = discDrs.cnt;
    const uint32_t offsetCount = discDrs.offsetCount;
    const uint32_t tableSize = discDrs.hasTags ? (((2u * cnt + 4u) * 4u + 31u) & ~31u)
                                               : (((offsetCount + 1u) * 4u + 31u) & ~31u);
    std::vector<uint8_t> part0(tableSize, 0u);
    BigEndian::Write32(&part0[0], cnt);
    if (discDrs.hasTags) {
        const uint32_t tagStart = (cnt + 4u) * 4u;
        const uint32_t tagBytes = cnt * 4u;
        std::memcpy(&part0[tagStart], &discBytes[0x400u + tagStart], tagBytes);
    }

    const auto appendEntry = [&](const uint8_t* src, uint32_t len) -> uint32_t {
        const uint32_t off = static_cast<uint32_t>(part0.size());
        part0.insert(part0.end(), src, src + len);
        const uint32_t pad = (-len) & 31u;
        if (pad != 0u) part0.insert(part0.end(), pad, 0u);
        return off;
    };

    std::unordered_map<uint32_t, uint32_t> modOffToNewOff;
    modOffToNewOff.reserve(offsetCount);
    for (uint32_t i = 2u; i <= offsetCount; ++i) {
        const uint32_t mo = modDrs.offs[i];
        if (mo == 0u) continue;
        const auto it = modOffToNewOff.find(mo);
        if (it != modOffToNewOff.end()) {
            BigEndian::Write32(&part0[i * 4u], it->second);
            continue;
        }
        const uint32_t len = modDrs.sizes[mo];
        const uint32_t newOff = appendEntry(&modBytes[0x400u + mo], len);
        modOffToNewOff.emplace(mo, newOff);
        BigEndian::Write32(&part0[i * 4u], newOff);
    }

    if (discDrs.offs[1] != 0u) {
        const uint32_t len = discDrs.sizes[discDrs.offs[1]];
        const uint32_t newOff = appendEntry(&discBytes[0x400u + discDrs.offs[1]], len);
        BigEndian::Write32(&part0[4u], newOff);
    }

    const uint32_t newP0Size = static_cast<uint32_t>(part0.size());
    if (!CheckModBufferSize(normDvdPath, newP0Size, discDrs.p0Size, reasonOut)) {
        return false;
    }

    // Assemble final Wii .drs: Wii header (0..0x400) with updated part 0 / part 1 fields + new part 0 + Wii part 1.
    std::vector<uint8_t> outBytes;
    outBytes.reserve(0x400u + newP0Size + discDrs.p1Size);
    outBytes.insert(outBytes.end(), discBytes.begin(), discBytes.begin() + 0x400u);
    BigEndian::Write32(&outBytes[0x24], newP0Size);
    BigEndian::Write32(&outBytes[0x2C], 0x400u);
    BigEndian::Write32(&outBytes[0x44], discDrs.p1Size);
    BigEndian::Write32(&outBytes[0x4C], discDrs.p1Size != 0u ? (0x400u + newP0Size) : 0u);
    outBytes.insert(outBytes.end(), part0.begin(), part0.end());
    if (discDrs.p1Size != 0u) {
        outBytes.insert(outBytes.end(), discBytes.begin() + discDrs.p1Off,
                        discBytes.begin() + discDrs.p1Off + discDrs.p1Size);
    }

    std::error_code dirEc;
    fs::create_directories(cachePath.parent_path(), dirEc);
    if (dirEc) {
        reasonOut = "could not create .converted cache folder";
        return false;
    }
    {
        std::ofstream outFile(cachePath, std::ios::binary | std::ios::trunc);
        if (!outFile || !outFile.write(reinterpret_cast<const char*>(outBytes.data()),
                                       static_cast<std::streamsize>(outBytes.size()))) {
            reasonOut = "could not write converted archive to cache";
            return false;
        }
    }
    {
        std::ofstream metaOut(metaPath, std::ios::binary | std::ios::trunc);
        if (metaOut) {
            metaOut << "v2 " << modSize << ' ' << mtimeTicks << ' ' << vanilla.size << ' '
                    << outBytes.size() << ' ' << newP0Size << '\n';
        }
    }

    outPath = cachePath;
    outSize = static_cast<uint32_t>(outBytes.size());
    outCached = false;
    return true;
}

struct ModReplacementResult {
    fs::path hostPath;
    uint32_t size = 0;
    bool converted = false;
    bool cached = false;
};

// Guards against oversized archives that would overwrite MEM1 past PL_DATA/WEP_DATA and against
// GameCube / malformed .drs or .rel files whose embedded REL module cannot be linked on Wii.
// When a GC/PC .drs has a mismatched embedded REL and matching entry count, converts it to Wii
// format on the fly (cached under <ModsDir>/.converted/) unless RE4_MODS_CONVERT=0.
static bool ValidateModReplacement(const std::string& normDvdPath, const std::string& packName,
                                   const fs::path& overlayRoot, const VanillaDiscInfo& vanilla,
                                   const fs::path& modPath, uint32_t modSize, ModReplacementResult& resultOut,
                                   std::string& reasonOut) {
    resultOut.hostPath = modPath;
    resultOut.size = modSize;
    resultOut.converted = false;
    resultOut.cached = false;

    if (EndsWithIgnoreCase(normDvdPath, ".drs")) {
        std::vector<uint8_t> modHdr;
        if (modSize < 0x420u || !ReadFilePrefix(modPath, 0, 0x420u, modHdr)) {
            reasonOut = "not a disc-format archive";
            return false;
        }
        const uint32_t modP0Size = BigEndian::Read32(&modHdr[0x24]);
        const uint32_t modP0Off = BigEndian::Read32(&modHdr[0x2C]);
        const uint32_t modCnt = BigEndian::Read32(&modHdr[0x400]);
        if (modP0Off != 0x400u || modP0Size == 0 ||
            static_cast<uint64_t>(modP0Off) + modP0Size > modSize ||
            modCnt == 0 || modCnt >= 4096u || static_cast<uint64_t>(modCnt + 1u) * 4u > modP0Size) {
            reasonOut = "not a disc-format archive";
            return false;
        }

        uint32_t discP0Size = 0;
        uint32_t discCnt = 0;
        uint32_t discE1 = 0;
        std::vector<uint8_t> discHdr;
        if (vanilla.size >= 0x420u && ReadFilePrefix(vanilla.hostPath, 0, 0x420u, discHdr)) {
            if (BigEndian::Read32(&discHdr[0x2C]) == 0x400u) {
                discP0Size = BigEndian::Read32(&discHdr[0x24]);
                discCnt = BigEndian::Read32(&discHdr[0x400]);
                discE1 = BigEndian::Read32(&discHdr[0x404]);
            }
        }

        // Embedded REL compatibility: static recompilation only has translated Wii REL homes, so a
        // GameCube .drs (different module ID / bssSize in entry 1) is converted by keeping the Wii
        // disc's entry 1 (REL) and part 1 (ARAM sound) and taking the mod's models/textures.
        if (discE1 != 0 && static_cast<uint64_t>(0x400u) + discE1 + 0x24u <= vanilla.size) {
            std::vector<uint8_t> discRel;
            if (ReadFilePrefix(vanilla.hostPath, 0x400ull + discE1, 0x24u, discRel)) {
                const uint32_t discRelId = BigEndian::Read32(&discRel[0x00]);
                const uint32_t discRelBss = BigEndian::Read32(&discRel[0x20]);
                if (discRelId != 0) {
                    const uint32_t modE1 = BigEndian::Read32(&modHdr[0x404]);
                    std::vector<uint8_t> modRel;
                    if (modE1 == 0 || static_cast<uint64_t>(modE1) + 0x4Cu > modP0Size ||
                        !ReadFilePrefix(modPath, 0x400ull + modE1, 0x24u, modRel)) {
                        reasonOut = "not a disc-format archive (missing embedded Wii REL)";
                        return false;
                    }
                    const uint32_t modRelId = BigEndian::Read32(&modRel[0x00]);
                    const uint32_t modRelBss = BigEndian::Read32(&modRel[0x20]);
                    if (modRelId != discRelId || modRelBss != discRelBss) {
                        if (ModsConvertDisabledByEnv()) {
                            reasonOut = "not a disc-format archive (embedded REL id " + std::to_string(modRelId) +
                                        ", disc expects " + std::to_string(discRelId) + ")";
                            return false;
                        }
                        fs::path convPath;
                        uint32_t convSize = 0;
                        bool convCached = false;
                        if (!TryConvertGcDrsToWii(normDvdPath, packName, overlayRoot, vanilla, modPath, modSize,
                                                  modCnt, discCnt, discP0Size, convPath, convSize, convCached,
                                                  reasonOut)) {
                            return false;
                        }
                        resultOut.hostPath = std::move(convPath);
                        resultOut.size = convSize;
                        resultOut.converted = true;
                        resultOut.cached = convCached;
                        return true;
                    }
                }
            }
        }

        // Fixed MEM1 buffer checks for native Wii player and weapon archives (part 0 is loaded into MEM1;
        // part 1 type 4 is ARAM sound).
        if (!CheckModBufferSize(normDvdPath, modP0Size, discP0Size, reasonOut)) {
            return false;
        }
    } else if (EndsWithIgnoreCase(normDvdPath, ".rel")) {
        std::vector<uint8_t> discRel, modRel;
        if (vanilla.size >= 0x24u && ReadFilePrefix(vanilla.hostPath, 0, 0x24u, discRel)) {
            const uint32_t discRelId = BigEndian::Read32(&discRel[0x00]);
            const uint32_t discRelBss = BigEndian::Read32(&discRel[0x20]);
            if (modSize < 0x4Cu || !ReadFilePrefix(modPath, 0, 0x24u, modRel)) {
                reasonOut = "not a disc-format archive";
                return false;
            }
            const uint32_t modRelId = BigEndian::Read32(&modRel[0x00]);
            const uint32_t modRelBss = BigEndian::Read32(&modRel[0x20]);
            if (modRelId != discRelId || modRelBss != discRelBss) {
                reasonOut = "not a disc-format archive (REL id " + std::to_string(modRelId) +
                            ", disc expects " + std::to_string(discRelId) + ")";
                return false;
            }
        }
    }
    return true;
}

static bool HasOffSuffixName(const std::string& name) {
    return name.size() > 4 && EndsWithIgnoreCase(name, ".off");
}

static bool HasRiivolutionXmlDir(const fs::path& dir) {
    std::error_code ec;
    const fs::path riivo = dir / "riivolution";
    if (!fs::is_directory(riivo, ec) || ec) return false;
    for (const auto& entry : fs::directory_iterator(riivo, fs::directory_options::skip_permission_denied, ec)) {
        if (ec) break;
        std::error_code fEc;
        if (entry.is_regular_file(fEc) && !fEc && EndsWithIgnoreCase(HostPathText(entry.path().filename()), ".xml")) {
            return true;
        }
    }
    return false;
}

static bool IsDirectModPack(const fs::path& dir, const std::unordered_set<std::string>& validTopDirs,
                            const std::unordered_map<std::string, VanillaDiscInfo>& vanillaDisc) {
    if (HasRiivolutionXmlDir(dir)) return true;
    std::error_code ec;
    fs::path contentRoot = dir;
    if (fs::is_directory(dir / "files", ec) && !ec) {
        contentRoot = dir / "files";
    }
    for (const auto& entry : fs::directory_iterator(contentRoot, fs::directory_options::skip_permission_denied, ec)) {
        if (ec) break;
        std::string name = HostPathText(entry.path().filename());
        if (name.empty() || name[0] == '.') continue;
        std::error_code itemEc;
        if (entry.is_directory(itemEc) && !itemEc) {
            RuntimeHle::LowerInPlace(name);
            if (validTopDirs.find(name) != validTopDirs.end()) {
                return true;
            }
        } else if (entry.is_regular_file(itemEc) && !itemEc) {
            if (vanillaDisc.find(NormalizePath("/" + name)) != vanillaDisc.end()) {
                return true;
            }
        }
    }
    return false;
}

static std::vector<fs::path> FindWrappedSubPacks(const fs::path& wrapperDir, const std::string& wrapperName,
                                                 const std::unordered_set<std::string>& validTopDirs,
                                                 const std::unordered_map<std::string, VanillaDiscInfo>& vanillaDisc,
                                                 bool logOff) {
    std::vector<fs::path> subs;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(wrapperDir, fs::directory_options::skip_permission_denied, ec)) {
        if (ec) break;
        std::error_code dEc;
        if (!entry.is_directory(dEc) || dEc) continue;
        const std::string subName = HostPathText(entry.path().filename());
        if (subName.empty() || subName[0] == '.') continue;
        if (HasOffSuffixName(subName)) {
            if (logOff) {
                RT_LOGF(RT_TAG_DVD, "DVD: mod %s/%s is switched off\n", wrapperName.c_str(), subName.c_str());
            }
            continue;
        }
        if (IsDirectModPack(entry.path(), validTopDirs, vanillaDisc)) {
            subs.push_back(entry.path());
        }
    }
    std::sort(subs.begin(), subs.end(), [](const fs::path& a, const fs::path& b) {
        std::string sa = HostPathText(a.filename());
        std::string sb = HostPathText(b.filename());
        RuntimeHle::LowerInPlace(sa);
        RuntimeHle::LowerInPlace(sb);
        return sa < sb;
    });
    return subs;
}

static void ScanModOverlayPack(const fs::path& overlayRoot, const std::string& packName,
                               const std::unordered_map<std::string, VanillaDiscInfo>& vanillaDisc,
                               ModScanReport& report) {
    std::error_code ec;
    fs::path contentRoot = overlayRoot;
    if (fs::is_directory(overlayRoot / "files", ec) && !ec) {
        contentRoot = overlayRoot / "files";
    }

    std::vector<fs::path> files;
    WalkDirectory(contentRoot, /*recursive=*/true, /*announceErrors=*/true, [&](const fs::directory_entry& entry) {
        std::error_code entryEc;
        if (!entry.is_regular_file(entryEc) || entryEc) return;
        const std::string name = HostPathText(entry.path().filename());
        if (name.empty() || name[0] == '.') return;
        if (entry.path().parent_path() == overlayRoot &&
            (EndsWithIgnoreCase(name, "readme.txt") || EndsWithIgnoreCase(name, "loaded.txt"))) {
            return;
        }
        files.push_back(entry.path());
    });
    std::sort(files.begin(), files.end());

    for (const fs::path& hostPath : files) {
        std::error_code fileEc;
        const std::uintmax_t size64 = fs::file_size(hostPath, fileEc);
        if (fileEc || size64 > std::numeric_limits<uint32_t>::max()) {
            continue;
        }
        const fs::path relative = fs::relative(hostPath, contentRoot, fileEc);
        if (fileEc) continue;

        std::string relText = HostPathText(relative);
        std::replace(relText.begin(), relText.end(), '\\', '/');
        const std::string normPath = NormalizePath("/" + relText);
        const auto vit = vanillaDisc.find(normPath);
        if (vit == vanillaDisc.end()) {
            const uint32_t extraSize = static_cast<uint32_t>(size64);
            const auto reportRemakeOff = [&] {
                RT_LOGF(RT_TAG_DVD, "DVD: mod %s: %s left out: RE4 Remake features off\n",
                        packName.c_str(), relText.c_str());
                report.loadedLines.push_back("skip\t" + packName + "\t" + relText + "\tRE4 Remake features off");
            };
            if (normPath == "/melee/move.dat") {
                if (!Remake::SwitchAllowed()) {
                    reportRemakeOff();
                } else {
                    std::string rejectReason;
                    if (!ValidateMoveDatFile(hostPath, extraSize, rejectReason)) {
                        RT_LOGF(RT_TAG_DVD, "DVD: mod %s: %s left out: %s\n",
                                packName.c_str(), relText.c_str(), rejectReason.c_str());
                        report.loadedLines.push_back("skip\t" + packName + "\t" + relText + "\t" + rejectReason);
                    } else {
                        Remake::RecordFile(Remake::FileKind::MoveDat, hostPath, packName);
                        report.usedExtraPaths.insert(normPath);
                        RT_LOGF(RT_TAG_DVD, "DVD: mod %s: %s used (remake movement, %u bytes)\n",
                                packName.c_str(), relText.c_str(), extraSize);
                        report.loadedLines.push_back("ok\t" + packName + "\t" + relText + "\tfeature");
                    }
                }
                continue;
            }
            if (normPath == "/sound/quickslot.wav") {
                if (!Remake::SwitchAllowed()) {
                    reportRemakeOff();
                } else {
                    std::string rejectReason;
                    if (!ValidateQuickSlotWavFile(hostPath, extraSize, rejectReason)) {
                        RT_LOGF(RT_TAG_DVD, "DVD: mod %s: %s left out: %s\n",
                                packName.c_str(), relText.c_str(), rejectReason.c_str());
                        report.loadedLines.push_back("skip\t" + packName + "\t" + relText + "\t" + rejectReason);
                    } else {
                        Remake::RecordFile(Remake::FileKind::QuickSlotWav, hostPath, packName);
                        report.usedExtraPaths.insert(normPath);
                        RT_LOGF(RT_TAG_DVD, "DVD: mod %s: %s used (quick change sound, %u bytes)\n",
                                packName.c_str(), relText.c_str(), extraSize);
                        report.loadedLines.push_back("ok\t" + packName + "\t" + relText + "\tfeature");
                    }
                }
                continue;
            }
            if (normPath == "/melee/react.dat") {
                if (!Remake::SwitchAllowed()) {
                    reportRemakeOff();
                } else {
                    std::string rejectReason;
                    if (!ValidateReactDatFile(hostPath, extraSize, rejectReason)) {
                        RT_LOGF(RT_TAG_DVD, "DVD: mod %s: %s left out: %s\n",
                                packName.c_str(), relText.c_str(), rejectReason.c_str());
                        report.loadedLines.push_back("skip\t" + packName + "\t" + relText + "\t" + rejectReason);
                    } else {
                        Remake::RecordFile(Remake::FileKind::ReactDat, hostPath, packName);
                        report.usedExtraPaths.insert(normPath);
                        RT_LOGF(RT_TAG_DVD, "DVD: mod %s: %s used (remake reactions, %u bytes)\n",
                                packName.c_str(), relText.c_str(), extraSize);
                        report.loadedLines.push_back("ok\t" + packName + "\t" + relText + "\tfeature");
                    }
                }
                continue;
            }
            if (normPath == "/melee/melee.dat") {
                if (!Remake::SwitchAllowed()) {
                    reportRemakeOff();
                } else {
                    std::string rejectReason;
                    if (!ValidateMeleeDatFile(hostPath, extraSize, rejectReason)) {
                        RT_LOGF(RT_TAG_DVD, "DVD: mod %s: %s left out: %s\n",
                                packName.c_str(), relText.c_str(), rejectReason.c_str());
                        report.loadedLines.push_back("skip\t" + packName + "\t" + relText + "\t" + rejectReason);
                    } else {
                        Remake::RecordFile(Remake::FileKind::MeleeDat, hostPath, packName);
                        report.usedExtraPaths.insert(normPath);
                        RT_LOGF(RT_TAG_DVD, "DVD: mod %s: %s used (remake melee moves, %u bytes)\n",
                                packName.c_str(), relText.c_str(), extraSize);
                        report.loadedLines.push_back("ok\t" + packName + "\t" + relText + "\tfeature");
                    }
                }
                continue;
            }
            if (normPath == "/melee/finish.dat") {
                if (!Remake::SwitchAllowed()) {
                    reportRemakeOff();
                } else {
                    std::string rejectReason;
                    if (!ValidateFinishDatFile(hostPath, extraSize, rejectReason)) {
                        RT_LOGF(RT_TAG_DVD, "DVD: mod %s: %s left out: %s\n",
                                packName.c_str(), relText.c_str(), rejectReason.c_str());
                        report.loadedLines.push_back("skip\t" + packName + "\t" + relText + "\t" + rejectReason);
                    } else {
                        Remake::RecordFile(Remake::FileKind::FinishDat, hostPath, packName);
                        report.usedExtraPaths.insert(normPath);
                        RT_LOGF(RT_TAG_DVD, "DVD: mod %s: %s used (remake finishers, %u bytes)\n",
                                packName.c_str(), relText.c_str(), extraSize);
                        report.loadedLines.push_back("ok\t" + packName + "\t" + relText + "\tfeature");
                    }
                }
                continue;
            }
            RT_LOGF(RT_TAG_DVD, "DVD: mod %s: %s is not a file of the disc, left out\n",
                    packName.c_str(), relText.c_str());
            report.loadedLines.push_back("skip\t" + packName + "\t" + relText + "\tnot a file of the disc");
            continue;
        }

        const uint32_t modSize = static_cast<uint32_t>(size64);
        ModReplacementResult res;
        std::string rejectReason;
        if (!ValidateModReplacement(normPath, packName, overlayRoot, vit->second, hostPath, modSize, res,
                                    rejectReason)) {
            RT_LOGF(RT_TAG_DVD, "DVD: mod %s: %s left out: %s\n",
                    packName.c_str(), vit->second.dvdPath.c_str(), rejectReason.c_str());
            report.loadedLines.push_back("skip\t" + packName + "\t" + relText + "\t" + rejectReason);
            continue;
        }

        RegisterFileEntry(vit->second.dvdPath, res.hostPath, res.size);
        if (StartsWithIgnoreCase(normPath, "/em/pl") && DvdGetDrsPart0Size(vit->second.dvdPath) > kWiiPlDataRoom) {
            g_hasOversizedPlayerMod = true;
        }
        report.replacedPaths.insert(normPath);
        if (res.converted) {
            RT_LOGF(RT_TAG_DVD, "DVD: mod %s: %s converted from GC/PC (%s%u bytes, on the disc %u)\n",
                    packName.c_str(), vit->second.dvdPath.c_str(), res.cached ? "cached, " : "", res.size,
                    vit->second.size);
            report.loadedLines.push_back("ok\t" + packName + "\t" + vit->second.dvdPath + "\tconverted");
        } else {
            RT_LOGF(RT_TAG_DVD, "DVD: mod %s: %s replaces the disc's file (%u bytes, on the disc %u)\n",
                    packName.c_str(), vit->second.dvdPath.c_str(), res.size, vit->second.size);
            report.loadedLines.push_back("ok\t" + packName + "\t" + vit->second.dvdPath);
        }
    }
}

static void ScanOverlayRoot(const RuntimeRiivolution::Overlay& overlay,
                            const std::unordered_map<std::string, VanillaDiscInfo>& vanillaDisc,
                            const std::unordered_set<std::string>& validTopDirs,
                            ModScanReport& report) {
    const std::string packName = ComputeModPackName(overlay.root);
    if (!overlay.patches) {
        const bool direct = IsDirectModPack(overlay.root, validTopDirs, vanillaDisc);
        const std::vector<fs::path> subPacks =
            FindWrappedSubPacks(overlay.root, packName, validTopDirs, vanillaDisc, /*logOff=*/!direct);
        if (direct) {
            if (!subPacks.empty()) {
                RT_LOGF(RT_TAG_DVD,
                        "DVD: mod %s: has both top-level mod folders and pack subfolders; treating as one pack\n",
                        packName.c_str());
            }
            ScanModOverlayPack(overlay.root, packName, vanillaDisc, report);
        } else if (!subPacks.empty()) {
            RT_LOGF(RT_TAG_DVD, "DVD: mod wrapper %s: %zu pack(s)\n", packName.c_str(), subPacks.size());
            // Apply in reverse sorted order so higher (earlier) sub-packs win, matching top-level order.
            for (auto it = subPacks.rbegin(); it != subPacks.rend(); ++it) {
                ScanModOverlayPack(*it, packName + "/" + HostPathText(it->filename()), vanillaDisc, report);
            }
        } else {
            RT_LOGF(RT_TAG_DVD, "DVD: mod %s: no game mod folders found, ignored\n", packName.c_str());
        }
        return;
    }

    for (const auto& mapping : overlay.patches->mappings) {
        switch (mapping.kind) {
        case RuntimeRiivolution::Mapping::Kind::File: {
            if (!mapping.create && !DvdEntryExists(mapping.discPath)) {
                break;
            }
            std::error_code ec;
            const std::uintmax_t size = fs::file_size(mapping.hostPath, ec);
            if (!ec) {
                const std::string norm = NormalizePath(DvdFstContract::CanonicalizePath(mapping.discPath));
                if (const auto vit = vanillaDisc.find(norm); vit != vanillaDisc.end()) {
                    ModReplacementResult res;
                    std::string rejectReason;
                    if (!ValidateModReplacement(norm, packName, overlay.root, vit->second, mapping.hostPath,
                                                static_cast<uint32_t>(size), res, rejectReason)) {
                        RT_LOGF(RT_TAG_DVD, "DVD: mod %s: %s left out: %s\n",
                                packName.c_str(), vit->second.dvdPath.c_str(), rejectReason.c_str());
                        report.loadedLines.push_back("skip\t" + packName + "\t" + vit->second.dvdPath + "\t" + rejectReason);
                        break;
                    }
                    RegisterFileEntry(vit->second.dvdPath, res.hostPath, res.size);
                    if (StartsWithIgnoreCase(norm, "/em/pl") && DvdGetDrsPart0Size(vit->second.dvdPath) > kWiiPlDataRoom) {
                        g_hasOversizedPlayerMod = true;
                    }
                    report.replacedPaths.insert(norm);
                    if (res.converted) {
                        RT_LOGF(RT_TAG_DVD, "DVD: mod %s: %s converted from GC/PC (%s%u bytes, on the disc %u)\n",
                                packName.c_str(), vit->second.dvdPath.c_str(), res.cached ? "cached, " : "", res.size,
                                vit->second.size);
                        report.loadedLines.push_back("ok\t" + packName + "\t" + vit->second.dvdPath + "\tconverted");
                    } else {
                        RT_LOGF(RT_TAG_DVD, "DVD: mod %s: %s replaces the disc's file (%u bytes, on the disc %u)\n",
                                packName.c_str(), vit->second.dvdPath.c_str(), res.size, vit->second.size);
                        report.loadedLines.push_back("ok\t" + packName + "\t" + vit->second.dvdPath);
                    }
                } else {
                    RegisterFileEntry(mapping.discPath, mapping.hostPath, static_cast<uint32_t>(size));
                }
            }
            break;
        }
        case RuntimeRiivolution::Mapping::Kind::Folder:
            ScanDirectory(mapping.hostPath, mapping.discPath, mapping.recursive, mapping.create);
            break;
        case RuntimeRiivolution::Mapping::Kind::FolderByName:
            ApplyFolderByNameMapping(mapping);
            break;
        }
    }
}

static void WriteModLoadedReport(const ModScanReport& report) {
    fs::path modsDir;
    if (const char* envDir = std::getenv("RE4_MODS_DIR"); envDir != nullptr && envDir[0] != '\0') {
        modsDir = RuntimeConfigFile::PathFromUtf8(envDir);
    } else {
        modsDir = RuntimeConfigFile::ResolveConfigPath().parent_path() / "Mods";
    }
    std::error_code ec;
    if (!fs::is_directory(modsDir, ec) || ec) {
        return;
    }
    std::ofstream out(modsDir / "Loaded.txt", std::ios::binary | std::ios::trunc);
    if (!out) return;
    for (const std::string& line : report.loadedLines) {
        out << line << '\n';
    }
}

// A whole disc file by its disc path, for the runtime itself (cheats.cpp: Leon's player archive that
// Play As gives the cutscenes). False when the path has no entry or the read fails.
bool DvdReadWholeFile(const std::string& dvdPath, std::vector<uint8_t>& out) {
    const auto it = g_pathToEntry.find(NormalizePath(DvdFstContract::CanonicalizePath(dvdPath)));
    if (it == g_pathToEntry.end() || it->second < 0 || it->second >= static_cast<int32_t>(g_fileEntries.size())) {
        return false;
    }
    const DVDFileEntry& entry = g_fileEntries[it->second];
    DvdReadContract::HostReadFailure failure{};
    return entry.size != 0 && !entry.isDirectory && ReadHostFile(entry.hostPath, 0, entry.size, out, failure);
}

// Reads the unmodded disc copy of `dvdPath` (bypassing any mod replacement), for RE4 Remake
// cutscenes that need the disc's original Leon archive. Works for both extracted folders and images.
bool DvdReadVanillaWholeFile(const std::string& dvdPath, std::vector<uint8_t>& out) {
    const auto it = g_vanillaDisc.find(NormalizePath(DvdFstContract::CanonicalizePath(dvdPath)));
    if (it == g_vanillaDisc.end() || it->second.size == 0) {
        return false;
    }
    DvdReadContract::HostReadFailure failure{};
    return ReadHostFile(it->second.hostPath, 0, it->second.size, out, failure);
}

bool DvdIsPathModded(const std::string& dvdPath) {
    const std::string norm = NormalizePath(DvdFstContract::CanonicalizePath(dvdPath));
    return g_modReplacedPaths.find(norm) != g_modReplacedPaths.end();
}

// Returns part 0 size of a resolved .drs entry (0 when missing or not a 0x400-header .drs).
uint32_t DvdGetDrsPart0Size(const std::string& dvdPath) {
    const auto it = g_pathToEntry.find(NormalizePath(DvdFstContract::CanonicalizePath(dvdPath)));
    if (it == g_pathToEntry.end() || it->second < 0 || it->second >= static_cast<int32_t>(g_fileEntries.size())) {
        return 0u;
    }
    const DVDFileEntry& entry = g_fileEntries[it->second];
    if (entry.isDirectory || entry.size < 0x420u) return 0u;
    std::vector<uint8_t> hdr;
    if (!ReadFilePrefix(entry.hostPath, 0, 0x30u, hdr)) return 0u;
    if (BigEndian::Read32(&hdr[0x2C]) != 0x400u) return 0u;
    return BigEndian::Read32(&hdr[0x24]);
}

// DVDConvertPathToEntrynum (0x80182E54, called by DVDOpen 0x801831C4) runs translated; this wrapper only
// remembers the last path the game asked for that the published FST does not hold, with its caller. The
// game probes many absent files (the GameCube low models, .das before .drs), so it is not logged each time:
// a read through a file info that was never opened names it (DvdReadFatal).
extern "C" void func_80182E54(CpuContext* ctx);
std::string g_lastMissingPath;
namespace {
// Finds the 3-character language folder offset inside "SS/<lang>/..." or "Etc/<lang>/..." (with optional
// leading '/'), returning npos when the path is not a non-English localized path.
size_t LocalizedLangDirOffset(const std::string& path, bool& isSubScreen) {
    isSubScreen = false;
    size_t pos = 0;
    if (pos < path.size() && (path[pos] == '/' || path[pos] == '\\')) ++pos;
    auto eq3 = [&](size_t off, const char* s) {
        if (off + 3 > path.size()) return false;
        for (size_t i = 0; i < 3; ++i) {
            if (std::tolower(static_cast<unsigned char>(path[off + i])) != s[i]) return false;
        }
        return true;
    };
    size_t langOff = std::string::npos;
    if (pos + 7 < path.size() &&
        std::tolower(static_cast<unsigned char>(path[pos])) == 's' &&
        std::tolower(static_cast<unsigned char>(path[pos + 1])) == 's' &&
        (path[pos + 2] == '/' || path[pos + 2] == '\\')) {
        isSubScreen = true;
        langOff = pos + 3;
    } else if (pos + 8 < path.size() && eq3(pos, "etc") &&
               (path[pos + 3] == '/' || path[pos + 3] == '\\')) {
        langOff = pos + 4;
    } else {
        return std::string::npos;
    }
    if (langOff + 3 >= path.size() || (path[langOff + 3] != '/' && path[langOff + 3] != '\\')) {
        return std::string::npos;
    }
    if (eq3(langOff, "ger") || eq3(langOff, "fra") || eq3(langOff, "esp") ||
        eq3(langOff, "ita") || eq3(langOff, "jpn")) {
        return langOff;
    }
    return std::string::npos;
}
}  // namespace

extern "C" void Dvd_ConvertPathToEntrynum_80182E54(CpuContext* ctx) {
    const uint32_t pathPtr = ctx->gpr[3];
    const uint32_t caller = static_cast<uint32_t>(ctx->lr);
    func_80182E54(ctx);
    std::string path;
    for (uint32_t i = 0; i < 256; ++i) {
        if (!Memory::Contains(pathPtr + i)) break;
        const uint8_t c = Memory::Read8(pathPtr + i);
        if (c == 0) break;
        path.push_back(static_cast<char>(c));
    }
    if (static_cast<int32_t>(ctx->gpr[3]) >= 0) return;

    // Localized file missing on the US disc (e.g. SS/{ger,fra,esp,ita}/chapter.dat, tel*.fcv, title.snd,
    // or Etc/<lang>/...): retry under eng (and cmn for SS/) without mutating the caller's path buffer.
    static const bool s_langFallback = [] {
        const char* e = std::getenv("RE4_LANG_FALLBACK");
        return e == nullptr || e[0] != '0';
    }();
    bool isSubScreen = false;
    const size_t langOff = s_langFallback ? LocalizedLangDirOffset(path, isSubScreen) : std::string::npos;
    if (langOff != std::string::npos && Memory::Contains(pathPtr + static_cast<uint32_t>(langOff), 3u)) {
        const uint8_t orig[3] = {
            Memory::Read8(pathPtr + static_cast<uint32_t>(langOff)),
            Memory::Read8(pathPtr + static_cast<uint32_t>(langOff) + 1u),
            Memory::Read8(pathPtr + static_cast<uint32_t>(langOff) + 2u),
        };
        const char* fallbacks[2] = {"eng", isSubScreen ? "cmn" : nullptr};
        for (const char* fb : fallbacks) {
            if (!fb) break;
            Memory::Write8(pathPtr + static_cast<uint32_t>(langOff), static_cast<uint8_t>(fb[0]));
            Memory::Write8(pathPtr + static_cast<uint32_t>(langOff) + 1u, static_cast<uint8_t>(fb[1]));
            Memory::Write8(pathPtr + static_cast<uint32_t>(langOff) + 2u, static_cast<uint8_t>(fb[2]));
            ctx->gpr[3] = pathPtr;
            ctx->lr = caller;
            func_80182E54(ctx);
            if (static_cast<int32_t>(ctx->gpr[3]) >= 0) {
                Memory::Write8(pathPtr + static_cast<uint32_t>(langOff), orig[0]);
                Memory::Write8(pathPtr + static_cast<uint32_t>(langOff) + 1u, orig[1]);
                Memory::Write8(pathPtr + static_cast<uint32_t>(langOff) + 2u, orig[2]);
                std::string resolved = path;
                resolved[langOff] = fb[0];
                resolved[langOff + 1] = fb[1];
                resolved[langOff + 2] = fb[2];
                RT_LOGF(RT_TAG_DVD, "language fallback: %s -> %s (entry %d, caller %08X)\n",
                        path.c_str(), resolved.c_str(), static_cast<int32_t>(ctx->gpr[3]), caller);
                return;
            }
        }
        Memory::Write8(pathPtr + static_cast<uint32_t>(langOff), orig[0]);
        Memory::Write8(pathPtr + static_cast<uint32_t>(langOff) + 1u, orig[1]);
        Memory::Write8(pathPtr + static_cast<uint32_t>(langOff) + 2u, orig[2]);
        ctx->gpr[3] = static_cast<uint32_t>(-1);
    }

    static const bool s_logMissing = [] {
        const char* e = std::getenv("RE4_LOG_MISSING_DVD");
        return e != nullptr && e[0] != '\0' && e[0] != '0';
    }();
    if (s_logMissing) {
        RT_LOGF(RT_TAG_DVD, "missing path: %s (caller %08X)\n", path.c_str(), caller);
    }
    char where[24];
    std::snprintf(where, sizeof where, " (caller %08X)", caller);
    static std::mutex s_mutex;
    std::lock_guard<std::mutex> lock(s_mutex);
    g_lastMissingPath = path + where;
}
REGISTER_NATIVE_FUNCTION_AS(0x80182E54, Dvd_ConvertPathToEntrynum_80182E54, "Dvd_ConvertPathToEntrynum_80182E54");

static fs::path ResolveDvdMappedHostPath(const std::string& dvdPath, const fs::path& fallbackHostPath) {
    const std::string normalized = NormalizePath(dvdPath);
    const auto it = g_pathToEntry.find(normalized);
    if (it != g_pathToEntry.end() && it->second >= 0 &&
        it->second < static_cast<int32_t>(g_fileEntries.size())) {
        return g_fileEntries[it->second].hostPath;
    }

    for (const auto& overlay : RuntimeRiivolution::Overlays()) {
        const fs::path candidate = overlay.root / fs::path(normalized.substr(1));
        std::error_code ec;
        if (fs::is_regular_file(candidate, ec)) {
            return candidate;
        }
    }

    return fallbackHostPath;
}

[[noreturn]] static void FailRuntimeFst(const std::string& reason) {
    RT_LOGF(RT_TAG_DVD, "ERROR: cannot publish the runtime FST: %s\n", reason.c_str());
    FailDvd("dvd_fst", "DVD file table is unavailable", reason);
}

static void BuildAndPublishRuntimeFst() {
    // Preserve real disc offsets where a runtime entry replaces a file from the
    // extracted image without growing past its original disc extent. Larger mod
    // replacements and created paths get unique synthetic disc ranges below so
    // they never overlap the next file in g_publishedExtents.
    for (const FstFileEntry& fstFile : g_fstFiles) {
        const auto mapped = g_pathToEntry.find(NormalizePath(fstFile.dvdPath));
        if (mapped == g_pathToEntry.end() || mapped->second < 0 ||
            mapped->second >= static_cast<int32_t>(g_fileEntries.size())) {
            continue;
        }
        if (g_fileEntries[mapped->second].size <= fstFile.size) {
            g_fileEntries[mapped->second].discOffsetWords = fstFile.start / 4u;
        }
    }

    // Give runtime-added files unique synthetic disc ranges so reads can find them.
    uint64_t nextFreeBytes = 0;
    for (const FstFileEntry& fstFile : g_fstFiles) {
        nextFreeBytes = std::max(nextFreeBytes, static_cast<uint64_t>(fstFile.end));
    }
    for (const DVDFileEntry& entry : g_fileEntries) {
        if (entry.discOffsetWords != 0) {
            nextFreeBytes = std::max(
                nextFreeBytes, static_cast<uint64_t>(entry.discOffsetWords) * UINT64_C(4) +
                                   static_cast<uint64_t>(entry.size));
        }
    }
    for (DVDFileEntry& entry : g_fileEntries) {
        if (entry.isDirectory || entry.discOffsetWords != 0) {
            continue;
        }
        nextFreeBytes = (nextFreeBytes + 31ull) & ~31ull;
        if (nextFreeBytes / 4ull > 0xFFFFFFFFull) {
            FailRuntimeFst("synthetic disc extents exceed the 32-bit FST word offset range");
        }
        entry.discOffsetWords = static_cast<uint32_t>(nextFreeBytes / 4ull);
        nextFreeBytes += std::max<uint32_t>(entry.size, 4u);
    }

    std::vector<DvdFstContract::RegisteredFile> registrations;
    registrations.reserve(g_fileEntries.size());
    for (const DVDFileEntry& entry : g_fileEntries) {
        registrations.push_back({entry.hostPath, entry.dvdPath, entry.size, entry.discOffsetWords});
    }

    DvdFstContract::Image image;
    try {
        image = DvdFstContract::BuildImage(registrations);
    } catch (const std::exception& error) {
        FailRuntimeFst(error.what());
    }

    std::vector<DVDFileEntry> indexedEntries;
    indexedEntries.reserve(image.entries.size());
    for (const DvdFstContract::IndexedEntry& entry : image.entries) {
        indexedEntries.push_back({entry.hostPath, entry.dvdPath, entry.size,
                                  entry.discOffsetWords, entry.isDirectory});
    }
    g_fileEntries = std::move(indexedEntries);
    g_pathToEntry = std::move(image.pathToEntry);

    g_publishedExtents.clear();
    g_publishedExtents.reserve(g_fileEntries.size());
    for (size_t i = 0; i < g_fileEntries.size(); ++i) {
        const DVDFileEntry& entry = g_fileEntries[i];
        if (entry.isDirectory || entry.discOffsetWords == 0) {
            continue;
        }
        const uint64_t startBytes = static_cast<uint64_t>(entry.discOffsetWords) * 4ull;
        // Give empty files a one-byte range so their handles still resolve.
        const uint64_t endBytes = startBytes + std::max<uint32_t>(entry.size, 1u);
        g_publishedExtents.push_back({startBytes, endBytes, static_cast<int32_t>(i)});
    }
    std::sort(g_publishedExtents.begin(), g_publishedExtents.end(),
              [](const PublishedExtent& a, const PublishedExtent& b) {
                  return a.startBytes < b.startBytes;
              });

    // Use the FST memory reserved before guest code can allocate over it.
    if (g_dvdFstReservedBase == 0 || image.bytes.size() > g_dvdFstReservedSize ||
        !Memory::Contains(g_dvdFstReservedBase, g_dvdFstReservedSize)) {
        std::ostringstream reason;
        reason << "The " << image.bytes.size() << "-byte runtime FST does not fit the "
               << g_dvdFstReservedSize << "-byte guest reservation at 0x" << std::hex
               << g_dvdFstReservedBase << ".";
        FailRuntimeFst(reason.str());
    }

    const uint32_t fstAddress = g_dvdFstReservedBase;
    for (size_t i = 0; i < image.bytes.size(); ++i) {
        Memory::Write8(fstAddress + static_cast<uint32_t>(i), image.bytes[i]);
    }

    Memory::Write32(0x80000038u, fstAddress);
    Memory::Write32(0x8000003Cu, static_cast<uint32_t>(image.bytes.size()));

    RT_LOG(RT_TAG_DVD) << "published " << image.entries.size() << " FST entries ("
              << image.bytes.size() << " bytes) at 0x" << std::hex << fstAddress
              << " inside the boot-time MEM2 reservation" << std::dec << std::endl;

    if (const char* dumpPath = std::getenv("MKW_DUMP_FST")) {
        std::ofstream dump(dumpPath, std::ios::binary);
        dump.write(reinterpret_cast<const char*>(image.bytes.data()),
                   static_cast<std::streamsize>(image.bytes.size()));
        RT_LOG(RT_TAG_DVD) << "dumped published FST to " << dumpPath << std::endl;
    }
}

extern "C" const char* DVDResolveHostPathForTest(const char* dvdPath)
{
    static std::string resolved;
    resolved.clear();

    if (!dvdPath || dvdPath[0] == '\0') {
        return nullptr;
    }

    DVDInit_8015EA1C();
    const std::string normalized = NormalizePath(dvdPath);
    const auto it = g_pathToEntry.find(normalized);
    if (it == g_pathToEntry.end() ||
        it->second < 0 ||
        it->second >= static_cast<int32_t>(g_fileEntries.size()) ||
        g_fileEntries[it->second].isDirectory) {
        return nullptr;
    }

    resolved = HostPathText(g_fileEntries[it->second].hostPath);
    return resolved.c_str();
}

// ============================================================================
// High-Level DVD API
// ============================================================================

static void InitDvdWaitingQueues()
{
    constexpr uint32_t kQueueBase = 0x80386F90;  // WaitingQueue[4] (RE4)
    for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t queue = kQueueBase + (i * 8);
        Memory::Write32(queue + 0, queue);
        Memory::Write32(queue + 4, queue);
    }
}

static void CompleteDvdCancelState()
{
    InitDvdWaitingQueues();

    // These are the SDK DVD globals used by DVDCancelAll/__DVDPrepareReset.
    // The actual drive work is HLE'd, so complete pending cancel/reset waits.
    // (MKW also set CancelAllSyncComplete; the earlier port does not link DVDCancelAll, so it has no such flag.)
    Memory::Write32(0x8043E600, 0); // executing (RE4)
}

// 0x801CAD30 -> DVDInit
extern "C" void DVDInit_8015EA1C()
{
    if (g_dvdInitialized) return;
    RT_LOG(RT_TAG_RUNTIME) << "JT@dvdinit: " << std::hex << Memory::Read32(0x802EE2C0u) << std::dec << std::endl;
    // The scan below builds g_fileEntries incrementally, so a re-entrant call
    // must not start a second scan on top of a half-built index and duplicate
    // every entry.
    static bool initializing = false;
    if (initializing) return;
    initializing = true;


    // 1. Initialize Global Flags (Emulate OS state)
    // These addresses are standard OS globals for DVD context
    Memory::Write32(0x8043E5C0, 1);  // DVDInitialized (RE4)
    CompleteDvdCancelState();

    // 2. Initialize DVD Context structures (prevent crashes in callbacks)
    // Basara: 4 DVDLow contexts at 0x805A6A20 (stride 0x20). newContext (0x8036D384 path)
    // spins unless +0x0C holds the magic 0xFEEBDAED; +0x08 = inUse.
    for (uint32_t i = 0; i < 4; ++i) {
        Memory::Write32(0x803871A0u + i * 0x20u + 0x08u, 0);
        Memory::Write32(0x803871A0u + i * 0x20u + 0x0Cu, 0xFEEBDAEDu);
    }

    // 3. Set Low Memory Globals (The "Magic" Identification)
    // This tells the game "Yes, I am Mario Kart Wii"
    uint32_t diskHeader = 0x80000000;
    Memory::Write32(diskHeader + 0x00, CurrentDiscGameCode());
    Memory::Write16(diskHeader + 0x04, 0x3031);     // '01' (Maker)
    Memory::Write8(diskHeader + 0x06, 0x01);        // Disk #1
    // 4. Scan Files
    const fs::path& rootPath = GetDvdRoot();
    
    if (g_discImage) {
        // The image's files/ and sys/, mapped as the folders are below.
        for (const disc::DiscFile& file : g_discImage->Files()) {
            const bool sys = file.path.rfind("sys/", 0) == 0;
            const std::string dvdPath = sys ? "/" + file.path : file.path.substr(file.path.find('/'));
            RegisterFileEntry(dvdPath, ImageHostPath(rootPath, file.path), static_cast<uint32_t>(file.size));
            if (file.path == "sys/main.dol" && file.size >= 0x100) {
                uint8_t header[0x100]{};
                if (g_discImage->Read(file.offset, header, sizeof(header))) {
                    CustomCheats::RegisterMainDolHeader(header, sizeof(header));
                }
            }
        }
    } else {
        // Map "<dvd_root>/files" -> "/"
        ScanDirectory(rootPath / "files", "/");

        // Map "<dvd_root>/sys" -> "/sys/" (e.g. main.dol, bi2.bin)
        ScanDirectory(rootPath / "sys", "/sys/");
        std::ifstream dolFile(rootPath / "sys" / "main.dol", std::ios::binary);
        uint8_t header[0x100]{};
        if (dolFile && dolFile.read(reinterpret_cast<char*>(header), sizeof(header))) {
            CustomCheats::RegisterMainDolHeader(header, sizeof(header));
        }
    }

    const auto& overlays = RuntimeRiivolution::Overlays();
    if (overlays.empty() && RuntimeProduct::IsRetroRewind()) {
        RT_LOG(RT_TAG_DVD) << "WARNING: no Retro Rewind overlay root was found. "
                     "File replacements (menu archives, karts, drivers, courses) will not apply "
                     "and the game will look and play like the unmodded disc. Set "
                     "[paths] retro_rewind_root in Config.toml "
                     "with the RetroRewind6 folder."
                  << std::endl;
    }
    // Snapshot vanilla disc entries before overlays apply so mod replacements keep canonical
    // disc casing, skip non-disc files, and validate against vanilla .drs/.rel metadata.
    std::unordered_map<std::string, VanillaDiscInfo> vanillaDisc;
    std::unordered_set<std::string> validTopDirs = {"melee", "sound"};
    vanillaDisc.reserve(g_fileEntries.size());
    for (const DVDFileEntry& entry : g_fileEntries) {
        if (!entry.isDirectory) {
            const std::string norm = NormalizePath(entry.dvdPath);
            vanillaDisc[norm] = {entry.dvdPath, entry.hostPath, entry.size};
            if (norm.size() > 1 && norm[0] == '/') {
                const size_t slash = norm.find('/', 1);
                if (slash != std::string::npos && slash > 1) {
                    validTopDirs.insert(norm.substr(1, slash - 1));
                }
            }
        }
    }
    // RegisterFileEntry lets the last registration win, so apply the roots in
    // reverse discovery order: the highest-priority mod pack wins.
    const size_t vanillaEntryCount = g_fileEntries.size();
    Remake::ResetScan();
    ModScanReport modReport;
    for (auto overlay = overlays.rbegin(); overlay != overlays.rend(); ++overlay) {
        ScanOverlayRoot(*overlay, vanillaDisc, validTopDirs, modReport);
    }
    const char* envMods = std::getenv("RE4_MODS");
    g_vanillaDisc = std::move(vanillaDisc);
    g_modReplacedPaths = modReport.replacedPaths;
    Remake::Finalize(envMods != nullptr && envMods[0] == '0');
    if (!overlays.empty() || !modReport.loadedLines.empty()) {
        RT_LOGF(RT_TAG_DVD, "DVD: disc: %zu file(s) from mods\n", modReport.replacedPaths.size());
        if (!modReport.usedExtraPaths.empty()) {
            RT_LOGF(RT_TAG_DVD, "DVD: mod features: %zu file(s) used\n", modReport.usedExtraPaths.size());
        }
    }
    WriteModLoadedReport(modReport);
    RT_LOG(RT_TAG_DVD) << "disc index: " << vanillaEntryCount << " disc file(s), "
              << (g_fileEntries.size() - vanillaEntryCount) << " overlay registration(s) from "
              << overlays.size() << " root(s)" << std::endl;
    StartReadCachePreload();

    // Load FST mapping so real files keep their physical disc extents.
    LoadFstIndex();
    BuildAndPublishRuntimeFst();

    // Initialize the translated DVD filesystem so it can use the published FST.
    constexpr uint32_t kDvdFsInitAddress = 0x80182E24;
    if (TranslatedFunctionRegistry::FindByAddressPtr(kDvdFsInitAddress)) {
        InvokeIndirectCpu(kDvdFsInitAddress, &GetPersistentCpuContext());
    }

    g_dvdInitialized = true;
    initializing = false;
}
PPC_NATIVE_OVERRIDE_VOID(8018397C, DVDInit_8015EA1C, (), ());

// FST-only DVD functions run translated so mods can override them safely.

// PowerVR BXM keeps no driver pipeline cache (crashes on load), so boot ShaderWait is skipped and
// prewarm compiles in the background. When the game reads a room's .das archive on the game thread
// (during the black door/load screen, outside VI retrace), hold briefly (up to 8 s) for that room's
// recorded pipelines from pipeline_rooms to finish compiling so the room starts without missing draws.
// Unrecorded rooms (0 recorded pipelines) do not wait. RE4_PVR_ROOM_WAIT=0 disables, =1 forces on any GPU.
static int HexDigitValue(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static uint32_t ParseRoomIdFromHostPath(const fs::path& hostPath) {
    const std::string name = hostPath.filename().string();
    if (name.size() != 8) {
        return 0;
    }
    if ((name[0] != 'r' && name[0] != 'R') || name[4] != '.' ||
        (name[5] != 'd' && name[5] != 'D') || (name[6] != 'a' && name[6] != 'A') ||
        (name[7] != 's' && name[7] != 'S')) {
        return 0;
    }
    const int d0 = HexDigitValue(name[1]);
    const int d1 = HexDigitValue(name[2]);
    const int d2 = HexDigitValue(name[3]);
    if (d0 < 0 || d1 < 0 || d2 < 0) {
        return 0;
    }
    const std::string parent = hostPath.parent_path().filename().string();
    if (parent.size() < 3 || (parent[0] != 's' && parent[0] != 'S') || (parent[1] != 't' && parent[1] != 'T') ||
        parent[2] < '0' || parent[2] > '9') {
        return 0;
    }
    return static_cast<uint32_t>((d0 << 8) | (d1 << 4) | d2);
}

static bool PvrRoomShaderWaitEnabled() {
    static const int s_envOverride = [] {
        const char* v = std::getenv("RE4_PVR_ROOM_WAIT");
        if (v == nullptr || v[0] == '\0') return -1;
        return v[0] == '0' ? 0 : 1;
    }();
    if (s_envOverride >= 0) {
        return s_envOverride != 0;
    }
    return aurora_gpu_is_powervr() && !aurora_pipeline_cache_saved();
}

static void WaitForRoomShadersIfNeeded(const fs::path& hostPath) {
    if (DetClock::Enabled() || VI_HLE_IsAdvancingRetrace() || !PvrRoomShaderWaitEnabled() ||
        !aurora_pipelines_compile_in_background()) {
        return;
    }
    const uint32_t room = ParseRoomIdFromHostPath(hostPath);
    if (room == 0) {
        return;
    }
    static uint32_t s_lastRoom = 0;
    if (room == s_lastRoom) {
        return;
    }
    s_lastRoom = room;

    // Move this room's recorded pipelines to the front of the background prewarm queue immediately.
    aurora_set_pipeline_room(room);
    uint32_t ready = 0;
    uint32_t total = 0;
    if (!aurora_get_room_pipeline_progress(room, &ready, &total) || total == 0 || ready >= total) {
        return;
    }

    using Clock = std::chrono::steady_clock;
    constexpr auto kMaxWait = std::chrono::seconds(8);
    const auto start = Clock::now();
    const auto deadline = start + kMaxWait;
    VI_HLE_SetLoadingWait(true);
    aurora_set_pipeline_loading_boost(true);
    for (;;) {
        UpdateAuroraAndProcessEvents();
        aurora_get_room_pipeline_progress(room, &ready, &total);
        if (ready >= total || Clock::now() >= deadline) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    aurora_set_pipeline_loading_boost(false);
    VI_HLE_SetLoadingWait(false);

    const auto elapsed = Clock::now() - start;
    const uint64_t waitedNs =
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
    VI_HLE_ShiftClockAfterWait(waitedNs);
    const double waitedSec = static_cast<double>(waitedNs) / 1e9;
    if (ready >= total) {
        RT_LOGF(RT_TAG_RUNTIME, "room %03X: waited %.1f s for %u of %u recorded pipelines\n",
                room, waitedSec, ready, total);
    } else {
        RT_LOGF(RT_TAG_RUNTIME, "room %03X: gave up after %.1f s for %u of %u recorded pipelines\n",
                room, waitedSec, ready, total);
    }
}

// 0x801CAB20 -> DVDReadPrio
extern "C" int32_t DVDReadPrio_8015E834(uint32_t fileInfoPtr, uint32_t bufferPtr, int32_t length, int32_t offset, int32_t prio)
{
    (void)prio;

    uint32_t startWords = 0;
    try {
        startWords = Memory::Read32(fileInfoPtr + DVD_FILEINFO_OFFSET_ADDR);
    } catch (const Memory::AccessViolation&) {
        return DvdReadFatal(fileInfoPtr, "<invalid DVD file info>", offset,
                            length > 0 ? static_cast<uint32_t>(length) : 0,
                            "DVD file info is outside guest memory");
    }

    // Treat startAddr as an FST offset, including offsets inside a file.
    const uint64_t startBytes = static_cast<uint64_t>(startWords) * 4ull;
    const PublishedExtent* extent = FindPublishedExtentForByteOffset(startBytes);
    if (!extent) {
        return DvdReadFatal(fileInfoPtr, "<unresolved DVD file handle>", offset,
                            length > 0 ? static_cast<uint32_t>(length) : 0,
                            "DVD file info does not reference a published FST extent");
    }

    const DVDFileEntry& entry = g_fileEntries[extent->entryIndex];

    if (offset < 0 || length < 0) {
        return DvdReadFatal(fileInfoPtr, HostPathText(entry.hostPath), offset,
                            length > 0 ? static_cast<uint32_t>(length) : 0,
                            "negative DVD read offset or length");
    }

    const uint64_t extentBias = startBytes - extent->startBytes;
    const uint64_t requestedOffset = extentBias + static_cast<uint32_t>(offset);
    uint32_t uLength = (uint32_t)length;

    if (requestedOffset >= entry.size) {
        return DvdReadFatal(fileInfoPtr, HostPathText(entry.hostPath), offset, uLength,
                            "read offset is outside the indexed DVD file");
    }
    const uint32_t uOffset = static_cast<uint32_t>(requestedOffset);

    // The SDK accepts reads that end less than 32 bytes past the file (lengths are rounded up to
    // the 32-byte DMA unit) and reports the full length. Games compare the result with what they
    // asked for and retry forever on a short count (RE4: Wii/HomeButton2/home.csv, 0xE1A bytes).
    uint32_t padLength = 0;
    if (uLength > entry.size - uOffset) {
        const uint64_t end = static_cast<uint64_t>(uOffset) + uLength;
        if (end < static_cast<uint64_t>(entry.size) + 32) {
            padLength = static_cast<uint32_t>(end - entry.size);
        }
        uLength = entry.size - uOffset;
    }

    if (uLength + padLength != 0 && !Memory::Contains(bufferPtr, uLength + padLength)) {
        return DvdReadFatal(fileInfoPtr, HostPathText(entry.hostPath), offset, uLength,
                            "DVD read destination is outside guest memory");
    }

    std::vector<uint8_t> tempBuf;
    DvdReadContract::HostReadFailure failure;
    if (!ReadHostFile(entry.hostPath, uOffset, uLength, tempBuf, failure)) {
        return DvdReadFatal(fileInfoPtr, HostPathText(entry.hostPath), offset, uLength,
                            DvdReadContract::Describe(failure));
    }

    tempBuf.resize(static_cast<size_t>(uLength) + padLength, 0);
    uLength += padLength;
    CopyToGuestAsDma(bufferPtr, tempBuf.data(), uLength);
    WaitForRoomShadersIfNeeded(entry.hostPath);

    Memory::Write32(fileInfoPtr + DVD_CB_OFFSET_TRANSFERRED, uLength);
    Memory::Write32(fileInfoPtr + DVD_CB_OFFSET_STATE, DVD_STATE_END);
    CompleteDvdCancelState();

    return static_cast<int32_t>(uLength);
}
PPC_NATIVE_OVERRIDE(8018373C, DVDReadPrio_8015E834, int32_t, (uint32_t f, uint32_t b, int32_t l, int32_t o, int32_t p), (f, b, l, o, p));

// 0x801CAA30 -> DVDReadAsyncPrio (internal)
// HLE: perform synchronous read; the callback runs now, or at the next retrace (CompleteDvdRead).
extern "C" int32_t DVD__ReadAsyncPrio_HLE_8015e74c(uint32_t fileInfoPtr,
                                                   uint32_t bufferPtr,
                                                   int32_t length,
                                                   int32_t offset,
                                                   uint32_t callbackPtr,
                                                   int32_t prio)
{
    const int32_t bytesRead = DVDReadPrio_8015E834(fileInfoPtr, bufferPtr, length, offset, prio);

    CompleteDvdRead(callbackPtr, bytesRead, fileInfoPtr);
    CompleteDvdCancelState();
    return bytesRead >= 0 ? 1 : 0;
}
PPC_NATIVE_OVERRIDE(80183654, DVD__ReadAsyncPrio_HLE_8015e74c, int32_t,
         (uint32_t f, uint32_t b, int32_t l, int32_t o, uint32_t cb, int32_t p),
         (f, b, l, o, cb, p));

// 0x801CECC0 -> DVDReadAbsAsyncPrio (internal)
// HLE: resolve the absolute disc offset to a host file and read it.
extern "C" int32_t DVD__ReadAbsAsyncPrio_HLE_801628cc(uint32_t cmdBlockPtr,
                                                      uint32_t bufferPtr,
                                                      int32_t length,
                                                      int32_t offset,
                                                      uint32_t callbackPtr,
                                                      int32_t prio)
{
    (void)prio;
    int32_t bytesRead = -1;
    {
        AbsReadResult readInfo;
        const uint32_t requestedLength = length > 0 ? static_cast<uint32_t>(length) : 0;
        const uint32_t absoluteOffset = static_cast<uint32_t>(offset);
        if (length < 0) {
            bytesRead = DvdReadFatal(cmdBlockPtr, "<unmapped DVD offset>", absoluteOffset, 0,
                                     "negative absolute DVD read length");
        } else if (!ResolveAbsRead(absoluteOffset, requestedLength, readInfo)) {
            bytesRead = DvdReadFatal(cmdBlockPtr, "<unmapped DVD offset>", absoluteOffset,
                                     requestedLength,
                                     "absolute DVD read offset is not mapped to a host file");
        } else if (requestedLength != 0 && readInfo.readLength != requestedLength) {
            bytesRead = DvdReadFatal(cmdBlockPtr, HostPathText(readInfo.entry->hostPath),
                                     readInfo.fileOffset, requestedLength,
                                     "requested range extends beyond the indexed DVD file");
        } else if (requestedLength != 0 && !Memory::Contains(bufferPtr, requestedLength)) {
            bytesRead = DvdReadFatal(cmdBlockPtr, HostPathText(readInfo.entry->hostPath),
                                     readInfo.fileOffset, requestedLength,
                                     "DVD read destination is outside guest memory");
        } else {
            std::vector<uint8_t> tempBuf;
            DvdReadContract::HostReadFailure failure;
            if (!ReadHostFile(readInfo.entry->hostPath,
                                            readInfo.fileOffset,
                                            readInfo.readLength,
                                            tempBuf,
                                            failure)) {
                bytesRead = DvdReadFatal(cmdBlockPtr, HostPathText(readInfo.entry->hostPath),
                                         readInfo.fileOffset, readInfo.readLength,
                                         DvdReadContract::Describe(failure));
            } else {
                CopyToGuestAsDma(bufferPtr, tempBuf.data(), tempBuf.size());
                WaitForRoomShadersIfNeeded(readInfo.entry->hostPath);
                bytesRead = static_cast<int32_t>(tempBuf.size());
            }
        }

        if (bytesRead >= 0) {
            try {
                Memory::Write32(cmdBlockPtr + DVD_CB_OFFSET_STATE, DVD_STATE_END);
                Memory::Write32(cmdBlockPtr + DVD_CB_OFFSET_TRANSFERRED,
                                static_cast<uint32_t>(bytesRead));
            } catch (const Memory::AccessViolation&) {
            }
        }
    }

    InvokeDvdCallback(callbackPtr, bytesRead, cmdBlockPtr);
    CompleteDvdCancelState();
    return bytesRead >= 0 ? 1 : 0;
}
PPC_NATIVE_OVERRIDE(801872AC, DVD__ReadAbsAsyncPrio_HLE_801628cc, int32_t,
         (uint32_t cb, uint32_t b, int32_t l, int32_t o, uint32_t cbfn, int32_t p),
         (cb, b, l, o, cbfn, p));


// ============================================================================
// Low-Level / Core DVD (The "Magic" Handlers)
// ============================================================================

// 0x801D1230 -> DVDLowInit
extern "C" int32_t DVDLowInit_80164848() {
    // Just ensure init is done
    DVDInit_8015EA1C(); 
    return 1;
}
PPC_NATIVE_OVERRIDE(801887F8, DVDLowInit_80164848, int32_t, (), ());

extern "C" int32_t DVDLowInquiry_80165A30(uint32_t cmdBlockPtr, uint32_t callback)
{
    // HLE: acknowledge the drive is present. Must mark the command block complete
    // (State = 0) or callers polling this address hang waiting for "Busy" to clear.
    if (cmdBlockPtr) {
        Memory::Write32(cmdBlockPtr + DVD_CB_OFFSET_STATE, DVD_STATE_END);
    }
    CompleteDvdCancelState();

    return 1; // Return 1 to indicate the command was successfully issued.
}
PPC_NATIVE_OVERRIDE(801892D8, DVDLowInquiry_80165A30, int32_t, (uint32_t b, uint32_t c), (b, c));

// 0x801D14A0 -> DVDLowReadDiskID
extern "C" int32_t DVDLowReadDiskID_80164AAC(uint32_t diskIdPtr, uint32_t callback) {
    if (diskIdPtr) {
        Memory::Write32(diskIdPtr + 0x00, CurrentDiscGameCode());
        Memory::Write16(diskIdPtr + 0x04, 0x3031);
        Memory::Write8 (diskIdPtr + 0x06, 0x01);
    }
    CompleteDvdCancelState();
    return 1; // Success
}
PPC_NATIVE_OVERRIDE(80188A5C, DVDLowReadDiskID_80164AAC, int32_t, (uint32_t p, uint32_t c), (p, c));

// 0x801D2F20 -> DVDLowRead (And 0x801D2130 UnencryptedRead)
// The game calls this to read the Disk Header (offset 0) or raw data.
extern "C" int32_t DVDLowRead_80166330(uint32_t buffer, uint32_t length, uint32_t offset, uint32_t callback)
{
    const auto finish = [callback](bool succeeded) {
        const auto completion = DvdReadContract::CompletionFor(succeeded);
        InvokeDvdLowCallback(callback, completion.callbackResult);
        CompleteDvdCancelState();
        return completion.returnValue;
    };

    if (length == 0) {
        return finish(true);
    }

    if (offset == 0 && length >= 0x20) {
        if (!Memory::Contains(buffer, length)) {
            ReportDvdReadError("<synthetic disc header>", offset, length,
                               "DVD read destination is outside guest memory");
            return finish(false);
        }
        Memory::Write32(buffer + 0x00, CurrentDiscGameCode());
        Memory::Write16(buffer + 0x04, 0x3031);     // 01
        GxNotifyGuestRamDmaWrite(buffer, length);
        return finish(true);
    }

    AbsReadResult readInfo;
    if (!ResolveAbsRead(offset, length, readInfo)) {
        ReportDvdReadError("<unmapped DVD offset>", offset, length,
                           "absolute DVD read offset is not mapped to a host file");
        return finish(false);
    }
    if (readInfo.readLength != length) {
        ReportDvdReadError(HostPathText(readInfo.entry->hostPath), readInfo.fileOffset, length,
                           "requested range extends beyond the indexed DVD file");
        return finish(false);
    }
    if (!Memory::Contains(buffer, length)) {
        ReportDvdReadError(HostPathText(readInfo.entry->hostPath), readInfo.fileOffset, length,
                           "DVD read destination is outside guest memory");
        return finish(false);
    }

    std::vector<uint8_t> tempBuf;
    DvdReadContract::HostReadFailure failure;
    if (!ReadHostFile(readInfo.entry->hostPath,
                                    readInfo.fileOffset,
                                    readInfo.readLength,
                                    tempBuf,
                                    failure)) {
        ReportDvdReadError(HostPathText(readInfo.entry->hostPath), readInfo.fileOffset,
                           readInfo.readLength, DvdReadContract::Describe(failure));
        return finish(false);
    }

    CopyToGuestAsDma(buffer, tempBuf.data(), tempBuf.size());
    WaitForRoomShadersIfNeeded(readInfo.entry->hostPath);
    return finish(true);
}
PPC_NATIVE_OVERRIDE(80189A44, DVDLowRead_80166330, int32_t, (uint32_t b, uint32_t l, uint32_t o, uint32_t c), (b, l, o, c));

// UnencryptedRead has the same completion and failure contract as DVDLowRead.
extern "C" int32_t DVDLowUnencryptedRead_80165708(uint32_t b, uint32_t l, uint32_t o, uint32_t c) {
    return DVDLowRead_80166330(b, l, o, c);
}
PPC_NATIVE_OVERRIDE(80188FB0, DVDLowUnencryptedRead_80165708, int32_t, (uint32_t b, uint32_t l, uint32_t o, uint32_t c), (b, l, o, c));

// ============================================================================
// Other Necessary Stubs
// ============================================================================

extern "C" int32_t DVDCheckDevice_801643FC() { return 1; } // Ready

extern "C" int32_t DVDLowClearCoverInterrupt_80166964(uint32_t cb) { return 1; }
PPC_NATIVE_OVERRIDE(80188E4C, DVDLowClearCoverInterrupt_80166964, int32_t, (uint32_t cb), (cb));
// Basara: second function with the same DSY hash (called from stateReady with cb=0).
PPC_NATIVE_OVERRIDE(80189F04, DVDLowClearCoverInterrupt_80166964, int32_t, (uint32_t cb), (cb));

