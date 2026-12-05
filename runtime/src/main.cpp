#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <array>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <mutex>
#include <unordered_map>
#include <vector>

#if !defined(_WIN32)
#include <unistd.h>
#endif

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <fcntl.h>
#include <io.h>
#include <crtdbg.h>
#include <windows.h>
#include <mmsystem.h>
#include <dbghelp.h>
#else
#include <signal.h>
#if defined(__x86_64__)
// Only the x86 POSIX fault path inspects ucontext_t to recover the page-fault
// write bit. macOS exposes the signal-handler context through sys/ucontext.h;
// avoid ucontext.h itself because its deprecated user-context APIs require
// _XOPEN_SOURCE. The arm64 handler does not inspect a host context at all.
#if defined(__APPLE__)
#include <sys/ucontext.h>
#else
#include <ucontext.h>
#endif
#endif
#include <unistd.h>
#endif
#if defined(__ANDROID__)
#include <android/fdsan.h>
#include <sys/system_properties.h>
#if defined(__aarch64__)
#include <dlfcn.h>
#include <ucontext.h>
#endif
#endif
#if defined(__linux__) && !defined(__ANDROID__)
#include <SDL3/SDL_messagebox.h>
#endif

#include "netplay_ui.h"
#include "netplay_start.h"
#include "netplay_session.h"
#include "custom_cheats.h"
#include "frame_input.h"
#include "det_clock.h"
#include "game_folder.h"
#include "abi_bridge.h"
#include "guest_flat_memory.h"
#include "gx_guest_write.h"
#include "hle/audio/axfx_reverb_native.h"
#include "memory.h"
#include "system_bridge.h"
#include "ppc_runtime.h"
#include "aurora_events.h"
#include "display_settings.h"
#include "graphics_info.h"
#include "virtual_remote.h"
#include "wii_remote_input.h"
#include "discord_presence.h"
#include "fiber_manager.h"
#include "hle_stubs.h"
#include "runtime_config.h"
#if __has_include("generated/build/translate/build_shards/translation_mode.h")
#include "generated/build/translate/build_shards/translation_mode.h"
#else
namespace RuntimeConfig {
inline constexpr bool kSplitCr = false;
inline constexpr const char* kTranslationModeLabel = "unknown";
} // namespace RuntimeConfig
#endif
#include "runtime_log.h"
#include "runtime_product.h"
#include "recomp_mod_loader.h"
#include "thermal.h"
#include <aurora/aurora.h>
#include <aurora/gfx.h>
#include <dolphin/gx/GXAurora.h>
#include <dolphin/vi.h>

// Defined in `runtime/src/hle/vi.cpp` (used by GX/VI HLE).
extern std::atomic_bool g_auroraFrameActive;
extern "C" int g_gxFrameCount;
extern "C" const char* DVDResolveHostPathForTest(const char* dvdPath);
bool OS_HLE_InterruptsEnabled() noexcept;

namespace {

// Defined below, beside the fatal-log machinery.
std::string FormatHostStackTrace(unsigned framesToSkip = 0);

void ServiceGuestTimingDuringAuroraFrameWait() {
    // Aurora can block inside FIFO drains before control returns to GX HLE, for as long as a
    // whole display period. Keep VI retraces, alarms and audio moving at wall-clock cadence here
    // while still suppressing guest rescheduling and recursive Aurora work.
    VI_HLE_ProcessRetracesDeferred(8);
    OS_HLE_ProcessAlarmsDeferred(8);
    Audio_HLE_PollDeferred();
}

#if defined(_WIN32)
int __cdecl WindowsCrtReportHook(int reportType, char* message, int* returnValue) {
    if (returnValue) {
        *returnValue = 0;
    }

    RT_LOG(RT_TAG_RUNTIME) << "CRT report type=" << reportType;
    if (message) {
        std::cerr << ": " << message;
    } else {
        std::cerr << '\n';
    }

    RT_LOG(RT_TAG_RUNTIME) << "CRT report stack:\n" << FormatHostStackTrace(1);
    std::cerr.flush();
    return TRUE;
}

void ConfigureWindowsFatalDialogBehavior() {
    ::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetReportMode(_CRT_WARN, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_WARN, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportHook(WindowsCrtReportHook);
}

// A busy PC (browsers, launchers, sync and antivirus tools) delays the game's threads when they wake
// for a frame, which shows as dropped frames at 60. Run above normal priority, and opt out of
// Windows' power throttling (EcoQoS), which can slow the process down and coarsen its timers.
void RaiseWindowsProcessPriority() {
    if (!::SetPriorityClass(::GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS)) {
        RT_LOG(RT_TAG_RUNTIME) << "SetPriorityClass failed: " << ::GetLastError() << std::endl;
    }
    struct PowerThrottlingState {
        ULONG Version;
        ULONG ControlMask;
        ULONG StateMask;
    };
    constexpr int kProcessPowerThrottling = 4;  // PROCESS_INFORMATION_CLASS::ProcessPowerThrottling
    constexpr ULONG kExecutionSpeed = 0x1, kIgnoreTimerResolution = 0x4;
    using SetProcessInformationFn = BOOL(WINAPI*)(HANDLE, int, LPVOID, DWORD);
    const auto setInfo = reinterpret_cast<SetProcessInformationFn>(
        reinterpret_cast<void*>(::GetProcAddress(::GetModuleHandleW(L"kernel32.dll"), "SetProcessInformation")));
    if (setInfo != nullptr) {
        PowerThrottlingState state{1, kExecutionSpeed | kIgnoreTimerResolution, 0};
        if (!setInfo(::GetCurrentProcess(), kProcessPowerThrottling, &state, sizeof(state))) {
            state.ControlMask = kExecutionSpeed;  // before Windows 11 the timer flag is unknown
            setInfo(::GetCurrentProcess(), kProcessPowerThrottling, &state, sizeof(state));
        }
    }
}

class WindowsTimerResolutionGuard {
public:
    WindowsTimerResolutionGuard() {
        RaiseWindowsProcessPriority();
        const MMRESULT result = ::timeBeginPeriod(1);
        if (result == TIMERR_NOERROR) {
            armed_ = true;
        } else {
            RT_LOG(RT_TAG_RUNTIME) << "timeBeginPeriod(1) failed: " << result << std::endl;
        }
    }

    ~WindowsTimerResolutionGuard() {
        if (armed_) {
            ::timeEndPeriod(1);
        }
    }

    WindowsTimerResolutionGuard(const WindowsTimerResolutionGuard&) = delete;
    WindowsTimerResolutionGuard& operator=(const WindowsTimerResolutionGuard&) = delete;

private:
    bool armed_ = false;
};
#endif
} // namespace

namespace {

std::string g_lastEntryLabel;
std::atomic_bool g_auroraInitialized{false};
std::atomic_flag g_abortSignalHandled = ATOMIC_FLAG_INIT;
std::atomic_bool g_fatalErrorReported{false};
std::atomic_bool g_fatalPopupShown{false};
std::atomic<int> g_lastExitCode{0};
std::atomic_bool g_exitCodeSet{false};

struct ProcessTranscriptState {
    bool enabled = false;
    std::filesystem::path path;
    std::ofstream file;
    std::mutex fileMutex;
    std::atomic_bool initialized{false};
    int savedStdoutFd = -1;
    int savedStderrFd = -1;
    int stdoutPipeReadFd = -1;
    int stdoutPipeWriteFd = -1;
    int stderrPipeReadFd = -1;
    int stderrPipeWriteFd = -1;
    std::thread stdoutThread;
    std::thread stderrThread;
};

// Android: the app sets RE4_LOG_DIR to /sdcard/RE4Wii(-Beta) when it may write there.
const char* SharedLogDirectory() {
#if defined(__ANDROID__)
    const char* dir = std::getenv("RE4_LOG_DIR");
    return dir != nullptr && *dir != '\0' ? dir : nullptr;
#else
    return nullptr;
#endif
}

std::filesystem::path GetDefaultRuntimeLogDirectory() {
    if (const char* shared = SharedLogDirectory()) {
        std::error_code ec;
        std::filesystem::create_directories(shared, ec);
        if (std::filesystem::is_directory(shared, ec)) {
            return shared;
        }
    }
    return RuntimeConfigFile::ApplicationDataDirectory() / "Logs";
}

// Every entry in the Logs root - both the per-run folders written by this
// scheme and any flat .log files left over from the previous one - is removed
// once it is older than the retention window.
void PruneOldRunLogs(const std::filesystem::path& logRoot) {
    constexpr auto kRetention = std::chrono::hours(24 * 4);

    std::error_code ec;
    const auto now = std::filesystem::file_time_type::clock::now();
    for (const auto& entry : std::filesystem::directory_iterator(logRoot, ec)) {
        std::error_code entryEc;
        const auto writeTime = std::filesystem::last_write_time(entry.path(), entryEc);
        if (entryEc) {
            continue;
        }
        if (now - writeTime > kRetention) {
            std::filesystem::remove_all(entry.path(), entryEc);
        }
    }
}

// Logs/<product>_<epochSeconds>_pid<pid>/ - one folder per run. The console
// transcript and every crash artifact for the run land in here, so "zip this
// folder" is a complete diagnostic. Created lazily so even a crash before
// transcript setup still has somewhere to write.
const std::filesystem::path& GetRunLogDirectory() {
    static const std::filesystem::path runDirectory = [] {
        const std::filesystem::path logRoot = GetDefaultRuntimeLogDirectory();

        std::error_code ec;
        std::filesystem::create_directories(logRoot, ec);
#if defined(__ANDROID__)
        // Android with "All files access": the app made Logs/<start time>/log for this run and
        // keeps the newest runs, so it is used as is.
        if (SharedLogDirectory() != nullptr && logRoot == std::filesystem::path(SharedLogDirectory())) {
            return logRoot;
        }
        // Without it: one Android/data/.../files/Logs/console.log, replaced on every start, with
        // the previous run's folders and crash reports cleared.
        for (const auto& entry : std::filesystem::directory_iterator(logRoot, ec)) {
            std::error_code entryEc;
            const std::string name = entry.path().filename().string();
            if (entry.is_directory(entryEc) ||
                (name.rfind("crash_", 0) == 0 && !entry.is_directory(entryEc))) {
                std::filesystem::remove_all(entry.path(), entryEc);
            }
        }
        return logRoot;
#endif
        PruneOldRunLogs(logRoot);

#if defined(_WIN32)
        const unsigned long pid = ::GetCurrentProcessId();
#else
        const auto pid = static_cast<unsigned long>(::getpid());
#endif
        const auto now = std::chrono::system_clock::now();
        const auto secs = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();

        std::ostringstream name;
        name << (RuntimeProduct::IsRetroRewind() ? "retro_rewind" : "base")
             << "_" << secs << "_pid" << pid;
        const std::filesystem::path directory = logRoot / name.str();
        std::filesystem::create_directories(directory, ec);
        return directory;
    }();
    return runDirectory;
}

// Crash artifacts: the run's crash/ folder next to log/ when the app made one, else the log folder.
std::filesystem::path GetRunCrashDirectory() {
#if defined(__ANDROID__)
    if (SharedLogDirectory() != nullptr && GetRunLogDirectory() == std::filesystem::path(SharedLogDirectory())) {
        const std::filesystem::path crash = GetRunLogDirectory().parent_path() / "crash";
        std::error_code ec;
        std::filesystem::create_directories(crash, ec);
        if (std::filesystem::is_directory(crash, ec)) return crash;
    }
#endif
    return GetRunLogDirectory();
}

ProcessTranscriptState& GetProcessTranscriptState() {
    static ProcessTranscriptState state;
    return state;
}

void WriteProcessTranscriptChunk(ProcessTranscriptState& state, const char* data, size_t size) {
    if (!state.enabled || !state.file || size == 0) {
        return;
    }

    // Some Xiaomi firmware loads a vendor library into the process that prints "get scene" to
    // stdout a few times a second (20,000 lines a session). It is not ours, so it stays out of the log.
    static constexpr std::string_view kVendorNoise = "get scene\n";
    const std::string_view chunk(data, size);
    std::string filtered;
    if (chunk.find(kVendorNoise) != std::string_view::npos) {
        filtered.reserve(size);
        size_t pos = 0;
        while (pos < chunk.size()) {
            const size_t end = chunk.find('\n', pos);
            const size_t next = end == std::string_view::npos ? chunk.size() : end + 1;
            const std::string_view line = chunk.substr(pos, next - pos);
            if (line != kVendorNoise) {
                filtered.append(line);
            }
            pos = next;
        }
        if (filtered.empty()) {
            return;
        }
        data = filtered.data();
        size = filtered.size();
    }

    std::lock_guard<std::mutex> lock(state.fileMutex);
    state.file.write(data, static_cast<std::streamsize>(size));
    state.file.flush();
}

void PumpTranscriptPipe(ProcessTranscriptState& state, int readFd, int mirrorFd) {
    std::array<char, 4096> buffer{};
    for (;;) {
#if defined(_WIN32)
        const int bytesRead = _read(readFd, buffer.data(), static_cast<unsigned int>(buffer.size()));
#else
        const ssize_t bytesRead = ::read(readFd, buffer.data(), buffer.size());
#endif
        if (bytesRead <= 0) {
            break;
        }

        if (mirrorFd >= 0) {
            size_t offset = 0;
            while (offset < static_cast<size_t>(bytesRead)) {
#if defined(_WIN32)
                const int written = _write(mirrorFd,
                                           buffer.data() + offset,
                                           static_cast<unsigned int>(static_cast<size_t>(bytesRead) - offset));
#else
                const ssize_t written = ::write(mirrorFd,
                                                buffer.data() + offset,
                                                static_cast<size_t>(bytesRead) - offset);
#endif
                if (written <= 0) {
                    break;
                }
                offset += static_cast<size_t>(written);
            }
        }

        WriteProcessTranscriptChunk(state, buffer.data(), static_cast<size_t>(bytesRead));
    }
}

#if defined(_WIN32)
int GetFileDescriptor(FILE* file) {
    return _fileno(file);
}

int DuplicateFileDescriptor(int fd) {
    return _dup(fd);
}

int DuplicateFileDescriptorTo(int sourceFd, int targetFd) {
    return _dup2(sourceFd, targetFd);
}

void CloseFileDescriptor(int fd) {
    _close(fd);
}
#else
int GetFileDescriptor(FILE* file) {
    return fileno(file);
}

int DuplicateFileDescriptor(int fd) {
    return ::dup(fd);
}

int DuplicateFileDescriptorTo(int sourceFd, int targetFd) {
    return ::dup2(sourceFd, targetFd);
}

void CloseFileDescriptor(int fd) {
    ::close(fd);
}
#endif

bool InstallTranscriptPipe(int& outReadFd, int& outWriteFd, int targetFd) {
#if defined(_WIN32)
    int pipeFds[2]{-1, -1};
    if (_pipe(pipeFds, 8192, _O_BINARY) != 0) {
        return false;
    }
#else
    int pipeFds[2]{-1, -1};
    if (::pipe(pipeFds) != 0) {
        return false;
    }
#endif

    outReadFd = pipeFds[0];
    outWriteFd = pipeFds[1];
    if (targetFd == GetFileDescriptor(stdout)) {
        std::fflush(stdout);
    } else if (targetFd == GetFileDescriptor(stderr)) {
        std::fflush(stderr);
    }

    if (DuplicateFileDescriptorTo(outWriteFd, targetFd) < 0) {
        CloseFileDescriptor(outReadFd);
        CloseFileDescriptor(outWriteFd);
        outReadFd = -1;
        outWriteFd = -1;
        return false;
    }
    return true;
}

#if defined(_WIN32)
void AttachParentConsoleForDiagnostics() {
    // GUI-subsystem products get no console and no bound stdout/stderr unless a parent already
    // redirected them (pipe/file: leave alone) or has a console to attach to (bind only the
    // streams still unbound). With no parent console, fall back to NUL rather than leaving
    // _fileno(stdout) == -2, which would stop InitializeProcessTranscript from redirecting into
    // the log file at all.
    const HANDLE outHandle = ::GetStdHandle(STD_OUTPUT_HANDLE);
    const HANDLE errHandle = ::GetStdHandle(STD_ERROR_HANDLE);
    const bool haveOut = outHandle != nullptr && outHandle != INVALID_HANDLE_VALUE;
    const bool haveErr = errHandle != nullptr && errHandle != INVALID_HANDLE_VALUE;
    if (haveOut && haveErr) {
        return;
    }

    const bool attached =
        ::GetConsoleWindow() != nullptr || ::AttachConsole(ATTACH_PARENT_PROCESS) != 0;
    const char* const sink = attached ? "CONOUT$" : "NUL";
    if (!haveOut) {
        (void)std::freopen(sink, "w", stdout);
    }
    if (!haveErr) {
        (void)std::freopen(sink, "w", stderr);
    }
    std::cout.clear();
    std::cerr.clear();
}
#else
void AttachParentConsoleForDiagnostics() {}
#endif

// The setup writes build-fingerprint.json beside every product executable; its SetupVersion is
// the only version identity the runtime has (products are compiled locally, so nothing is baked
// into the binary). Surface it at the top of the transcript so every attached log self-identifies.
std::string ReadInstalledSetupVersion() {
    const auto directory = RuntimeConfigFile::ExecutableDirectory();
    if (!directory) {
        return {};
    }
    std::ifstream file(*directory / "build-fingerprint.json", std::ios::binary);
    if (!file) {
        return {};
    }
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    constexpr std::string_view kKey = "\"SetupVersion\"";
    const auto keyPos = text.find(kKey);
    if (keyPos == std::string::npos) {
        return {};
    }
    const auto colon = text.find(':', keyPos + kKey.size());
    const auto open = colon == std::string::npos ? std::string::npos : text.find('"', colon + 1);
    const auto close = open == std::string::npos ? std::string::npos : text.find('"', open + 1);
    if (close == std::string::npos) {
        return {};
    }
    return text.substr(open + 1, close - open - 1);
}

void InitializeProcessTranscript(int argc, char** argv) {
    auto& state = GetProcessTranscriptState();
    if (state.initialized.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    const std::filesystem::path path = GetRunLogDirectory() / "console.log";
    state.file.open(path, std::ios::out | std::ios::trunc | std::ios::binary);
    if (!state.file) {
        return;
    }

    state.enabled = true;
    state.path = path;

#if defined(_WIN32)
    const unsigned long pid = ::GetCurrentProcessId();
#else
    const auto pid = static_cast<unsigned long>(::getpid());
#endif

    const std::string setupVersion = ReadInstalledSetupVersion();

    {
        std::lock_guard<std::mutex> lock(state.fileMutex);
        state.file << "[runtime] WiiCompiled "
                   << (setupVersion.empty() ? "version unknown" : setupVersion) << "\n";
        state.file << "[runtime] process transcript started\n";
        state.file << "[runtime] pid=" << pid << "\n";
        state.file << "[runtime] argv=";
        for (int i = 0; i < argc; ++i) {
            if (i != 0) {
                state.file << ' ';
            }
            state.file << argv[i];
        }
        state.file << "\n";
        state.file.flush();
    }

    state.savedStdoutFd = DuplicateFileDescriptor(GetFileDescriptor(stdout));
    state.savedStderrFd = DuplicateFileDescriptor(GetFileDescriptor(stderr));

    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);

    auto restoreFailedSetup = [&state]() {
        if (state.savedStdoutFd >= 0) {
            DuplicateFileDescriptorTo(state.savedStdoutFd, GetFileDescriptor(stdout));
        }
        if (state.savedStderrFd >= 0) {
            DuplicateFileDescriptorTo(state.savedStderrFd, GetFileDescriptor(stderr));
        }
        if (state.stdoutPipeReadFd >= 0) {
            CloseFileDescriptor(state.stdoutPipeReadFd);
            state.stdoutPipeReadFd = -1;
        }
        if (state.stdoutPipeWriteFd >= 0) {
            CloseFileDescriptor(state.stdoutPipeWriteFd);
            state.stdoutPipeWriteFd = -1;
        }
        if (state.stderrPipeReadFd >= 0) {
            CloseFileDescriptor(state.stderrPipeReadFd);
            state.stderrPipeReadFd = -1;
        }
        if (state.stderrPipeWriteFd >= 0) {
            CloseFileDescriptor(state.stderrPipeWriteFd);
            state.stderrPipeWriteFd = -1;
        }
        if (state.savedStdoutFd >= 0) {
            CloseFileDescriptor(state.savedStdoutFd);
            state.savedStdoutFd = -1;
        }
        if (state.savedStderrFd >= 0) {
            CloseFileDescriptor(state.savedStderrFd);
            state.savedStderrFd = -1;
        }
        state.enabled = false;
        state.file.close();
    };

    if (!InstallTranscriptPipe(state.stdoutPipeReadFd, state.stdoutPipeWriteFd, GetFileDescriptor(stdout)) ||
        !InstallTranscriptPipe(state.stderrPipeReadFd, state.stderrPipeWriteFd, GetFileDescriptor(stderr))) {
        restoreFailedSetup();
        return;
    }

    state.stdoutThread = std::thread([&state]() {
        PumpTranscriptPipe(state, state.stdoutPipeReadFd, state.savedStdoutFd);
    });
    state.stderrThread = std::thread([&state]() {
        PumpTranscriptPipe(state, state.stderrPipeReadFd, state.savedStderrFd);
    });
}

void ShutdownProcessTranscript() {
    auto& state = GetProcessTranscriptState();
    if (!state.enabled) {
        return;
    }

    std::fflush(stdout);
    std::fflush(stderr);
    std::cout.flush();
    std::cerr.flush();

    if (state.savedStdoutFd >= 0) {
        DuplicateFileDescriptorTo(state.savedStdoutFd, GetFileDescriptor(stdout));
    }
    if (state.savedStderrFd >= 0) {
        DuplicateFileDescriptorTo(state.savedStderrFd, GetFileDescriptor(stderr));
    }

    if (state.stdoutPipeWriteFd >= 0) {
        CloseFileDescriptor(state.stdoutPipeWriteFd);
        state.stdoutPipeWriteFd = -1;
    }
    if (state.stderrPipeWriteFd >= 0) {
        CloseFileDescriptor(state.stderrPipeWriteFd);
        state.stderrPipeWriteFd = -1;
    }

    if (state.stdoutThread.joinable()) {
        state.stdoutThread.join();
    }
    if (state.stderrThread.joinable()) {
        state.stderrThread.join();
    }

    if (state.stdoutPipeReadFd >= 0) {
        CloseFileDescriptor(state.stdoutPipeReadFd);
        state.stdoutPipeReadFd = -1;
    }
    if (state.stderrPipeReadFd >= 0) {
        CloseFileDescriptor(state.stderrPipeReadFd);
        state.stderrPipeReadFd = -1;
    }
    if (state.savedStdoutFd >= 0) {
        CloseFileDescriptor(state.savedStdoutFd);
        state.savedStdoutFd = -1;
    }
    if (state.savedStderrFd >= 0) {
        CloseFileDescriptor(state.savedStderrFd);
        state.savedStderrFd = -1;
    }

    {
        std::lock_guard<std::mutex> lock(state.fileMutex);
        state.file << "\n[runtime] process transcript ended\n";
        state.file.flush();
    }
    state.file.close();
    state.enabled = false;
}

// The one host stack walker. Every caller - the CRT report hook, the fatal log
// and the stderr crash dump - goes through this, so the log and the console see
// exactly the same frames, including the TranslatedFunctionRegistry fallback for
// addresses DbgHelp cannot name.
std::string FormatHostStackTrace(unsigned framesToSkip) {
#if defined(_WIN32)
    static std::atomic_bool s_symbolsReady{false};
    HANDLE process = GetCurrentProcess();
    if (!s_symbolsReady.load(std::memory_order_acquire)) {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
        if (SymInitialize(process, nullptr, TRUE)) {
            s_symbolsReady.store(true, std::memory_order_release);
        }
    }
    const bool symbolsReady = s_symbolsReady.load(std::memory_order_acquire);

    void* frames[64]{};
    const USHORT captured = CaptureStackBackTrace(static_cast<DWORD>(framesToSkip),
                                                  static_cast<DWORD>(std::size(frames)), frames, nullptr);
    std::ostringstream out;
    if (captured == 0) {
        out << "[runtime] host stack trace unavailable (CaptureStackBackTrace returned 0)\n";
        return out.str();
    }
    out << "[runtime] host stack trace (most recent call first):\n";
    for (USHORT i = 0; i < captured; ++i) {
        const DWORD64 addr = reinterpret_cast<DWORD64>(frames[i]);
        HMODULE module = nullptr;
        std::string modulePath = "?";
        DWORD64 moduleBase = 0;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(frames[i]),
                               &module) != 0 &&
            module != nullptr) {
            moduleBase = reinterpret_cast<DWORD64>(module);
            std::wstring modulePathBuffer(MAX_PATH, L'\0');
            for (;;) {
                const DWORD length =
                    GetModuleFileNameW(module, modulePathBuffer.data(), static_cast<DWORD>(modulePathBuffer.size()));
                if (length == 0) {
                    break;
                }
                if (length < modulePathBuffer.size()) {
                    modulePathBuffer.resize(length);
                    modulePath = RuntimeConfigFile::PathToUtf8(std::filesystem::path(modulePathBuffer));
                    break;
                }
                // Truncated; retry with a larger buffer up to the extended path limit.
                if (modulePathBuffer.size() >= 32768) {
                    break;
                }
                modulePathBuffer.resize(modulePathBuffer.size() * 2);
            }
        }

        const char* symbolName = "?";
        std::string translatedFuncName;
        uint32_t ppcAddress = 0;
        DWORD64 symbolDisp = 0;
        std::array<char, sizeof(SYMBOL_INFO) + MAX_SYM_NAME> symbolBuffer{};
        auto* symbol = reinterpret_cast<SYMBOL_INFO*>(symbolBuffer.data());
        symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
        symbol->MaxNameLen = MAX_SYM_NAME;
        if (symbolsReady && SymFromAddr(process, addr, &symbolDisp, symbol)) {
            symbolName = symbol->Name;
        } else if (auto info = TranslatedFunctionRegistry::FindByHostAddress(static_cast<uintptr_t>(addr))) {
            // DbgHelp could not name it; the translated-function registry can.
            translatedFuncName = info->name;
            ppcAddress = info->address;
            if (!translatedFuncName.empty()) {
                symbolName = translatedFuncName.c_str();
                symbolDisp = addr - reinterpret_cast<DWORD64>(info->entryPoint);
            }
        }

        IMAGEHLP_LINE64 line{};
        line.SizeOfStruct = sizeof(line);
        DWORD lineDisp = 0;
        const char* fileName = nullptr;
        DWORD lineNumber = 0;
        if (symbolsReady && SymGetLineFromAddr64(process, addr, &lineDisp, &line)) {
            fileName = line.FileName;
            lineNumber = line.LineNumber;
        }

        out << "  ["
            << std::setw(2) << std::setfill('0') << static_cast<unsigned>(i)
            << std::setfill(' ') << "] "
            << modulePath << "!" << symbolName
            << " + 0x" << std::hex << std::uppercase << symbolDisp
            << " (0x" << addr;
        if (moduleBase != 0) {
            out << ", module+0x" << (addr - moduleBase);
        }
        if (ppcAddress != 0) {
            out << ", PPC:0x" << std::setw(8) << std::setfill('0') << ppcAddress << std::setfill(' ');
        }
        out << std::dec << std::nouppercase;
        if (fileName) {
            out << ", " << fileName << ":" << lineNumber;
        }
        out << ")\n";
    }
    return out.str();
#else
    (void)framesToSkip;
    return {};
#endif
}

void WriteFatalLogImpl(std::string_view reason, std::string_view extraDetails = {},
                       const uint32_t* missingGuestTarget = nullptr) {
    CustomCheats::OnNativeCrash();
    const std::filesystem::path runDirectory = GetRunCrashDirectory();
    std::string fileName = "crash_";
    fileName.append(reason);
    fileName.append(".txt");
    std::ofstream out(runDirectory / fileName, std::ios::out | std::ios::trunc);
    if (!out) {
        return;
    }

    const auto now = std::chrono::system_clock::now();
    const auto nowSecs = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();

    out << "[runtime] fatal log" << std::endl;
    out << "[runtime] reason: " << reason << std::endl;
    out << "[runtime] timestamp(seconds): " << nowSecs << std::endl;
    out << "[runtime] entry: " << (g_lastEntryLabel.empty() ? "<unknown>" : g_lastEntryLabel) << std::endl;
    if (!extraDetails.empty()) {
        out << "[runtime] details: " << extraDetails << std::endl;
    }
    if (missingGuestTarget) {
        out << "[runtime] guest jump target: 0x" << std::hex << std::uppercase
            << *missingGuestTarget << std::dec << std::endl;
    }

    const CpuContext* cpu = TryGetCpuContext();
    if (!cpu) {
        // Exceptions can unwind CpuContextScope before we get here.
        // Fall back to the persistent CPU context snapshot so fatal logs still include registers.
        cpu = &GetPersistentCpuContext();
    }
    if (cpu) {
        SystemBridge::DumpCrashHeuristics(out, cpu, missingGuestTarget);
        SystemBridge::DumpCpuState(out, cpu);
    } else {
        out << "[runtime] CPU context unavailable." << std::endl;
    }

    // Guest memory snapshots so the heap/object state can be walked offline.
    // Written once per process: several fatal paths can fire in sequence
    // (e.g. an exception followed by the exit-code report) and the snapshots
    // are large.
    static std::atomic_bool s_memorySnapshotWritten{false};
    if (!s_memorySnapshotWritten.exchange(true, std::memory_order_acq_rel)) {
        SystemBridge::WriteGuestMemorySnapshot(out, runDirectory / "mem1.bin");
    }

    out.flush();
    RT_LOG(RT_TAG_RUNTIME) << "crash artifacts written to "
                           << RuntimeConfigFile::PathToUtf8(runDirectory) << std::endl;
}

void SetRuntimeExitCodeImpl(int code) {
    g_lastExitCode.store(code, std::memory_order_relaxed);
    g_exitCodeSet.store(true, std::memory_order_relaxed);
}

} // namespace

// This run's log folder, for other runtime files that write next to console.log (guest_profiler.cpp).
std::filesystem::path RuntimeRunLogDirectory() {
    return GetRunLogDirectory();
}

namespace {

void DumpHostStackTrace() {
#if defined(_WIN32)
    static std::atomic_flag s_inProgress = ATOMIC_FLAG_INIT;
    if (s_inProgress.test_and_set()) {
        return;
    }
    const std::string trace = FormatHostStackTrace(1);
    std::fputs(trace.c_str(), stderr);
    std::fflush(stderr);
    s_inProgress.clear();
#else
    RT_LOGF(RT_TAG_RUNTIME, "Host stack trace unavailable on this platform\n");
    std::fflush(stderr);
#endif
}

} // namespace

extern "C" void DumpHostStackTraceForRuntimeHelper() {
    DumpHostStackTrace();
}

void MarkFatalErrorReported() {
    g_fatalErrorReported.store(true, std::memory_order_release);
}

void ShowRuntimeFatalPopup(std::string_view category, std::string_view details) noexcept {
    if (g_fatalPopupShown.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    try {
        std::string message;
        message.reserve(category.size() + details.size() + 220);
        message.append("The game stopped because ");
        message.append(category.empty() ? "a fatal error occurred." : category);
        message.append(".\n\n");
        if (details.empty()) {
            message.append("No additional details were available.");
        } else {
            constexpr size_t kMaxPopupDetails = 4096;
            message.append(details.data(), std::min(details.size(), kMaxPopupDetails));
            if (details.size() > kMaxPopupDetails) {
                message.append("\n\n[Additional details were written to the crash log.]");
            }
        }
        message.append("\n\nSee the WiiCompiled Logs folder for the full diagnostic.");
#if defined(_WIN32)
        ::MessageBoxA(nullptr, message.c_str(), "WiiCompiled - Fatal Error",
                      MB_OK | MB_ICONERROR | MB_SETFOREGROUND | MB_TASKMODAL);
#else
        // The console keeps the diagnostic; a Linux desktop also gets a dialog (SDL's, through X11,
        // or zenity / kdialog on Wayland), since a game started from a file manager has no console.
        RT_LOGF(RT_TAG_RUNTIME, "fatal dialog: %s\n", message.c_str());
#if defined(__linux__) && !defined(__ANDROID__)
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "RE4 - Fatal Error", message.c_str(), nullptr);
#endif
#endif
    } catch (...) {
        // Reporting a crash must never throw or mask the original failure.
    }
}

namespace RuntimeCrash {

void WriteCrashArtifacts(std::string_view reason, std::string_view extraDetails,
                         const uint32_t* missingGuestTarget) noexcept {
    try {
        WriteFatalLogImpl(reason, extraDetails, missingGuestTarget);
    } catch (...) {
        // Crash reporting must never mask the original failure.
    }
}

[[noreturn]] void FatalMissingGuestTarget(uint32_t target, CpuContext* cpu) noexcept {
    RT_LOG(RT_TAG_RUNTIME) << "InvokeIndirectCpu: target 0x" << std::hex << target
              << " not translated (missing function)" << std::dec << std::endl;
    RT_LOG(RT_TAG_RUNTIME) << "Caller LR = 0x" << std::hex << (cpu ? cpu->lr : 0u)
              << std::dec << std::endl;
    try {
        SystemBridge::DumpCrashHeuristics(std::cerr, cpu, &target);
        SystemBridge::DumpCpuState(cpu);
    } catch (...) {
    }
    std::fflush(stderr);

    std::ostringstream message;
    message << "The game stopped because it tried to execute guest address 0x"
            << std::hex << target
            << ", but that function was not translated or registered.\n\n"
            << "Caller LR: 0x" << (cpu ? cpu->lr : 0u);
    if (target == 0) {
        message << "\n\nA jump to address 0 usually means a virtual call through a bad "
                   "object pointer; the crash log heuristics have details.";
    }
    WriteCrashArtifacts("missing_target", message.str(), &target);
    ShowRuntimeFatalPopup("Missing translated function", message.str());
    MarkFatalErrorReported();
    std::exit(EXIT_FAILURE);
}

} // namespace RuntimeCrash


namespace {

#if defined(__linux__) && !defined(__ANDROID__)
// What a Linux PC is missing when the renderer can't start, in words a player can act on.
constexpr const char* kNoDisplayHint =
    "No desktop display was found (X11 or Wayland). Start the game from your desktop, not from a "
    "text console or over SSH.\n\n"
    "On a minimal install, add the display libraries:\n"
    "  Fedora: sudo dnf install libX11 libXcursor libXext libXi libXrandr libwayland-client "
    "libwayland-cursor libxkbcommon libdecor\n"
    "  Ubuntu, Debian: sudo apt install libx11-6 libxcursor1 libxext6 libxi6 libxrandr2 "
    "libwayland-client0 libwayland-cursor0 libxkbcommon0 libdecor-0-0";
constexpr const char* kNoVulkanHint =
    "No Vulkan driver was found. The game draws with Vulkan, so install your graphics card's "
    "Vulkan driver:\n"
    "  Fedora: sudo dnf install mesa-vulkan-drivers vulkan-loader\n"
    "  Ubuntu, Debian: sudo apt install mesa-vulkan-drivers libvulkan1\n"
    "  NVIDIA: the NVIDIA driver includes it (on Fedora, RPM Fusion's akmod-nvidia).";
std::atomic<const char*> g_auroraLinuxHint{nullptr};
#endif

void RuntimeAuroraLogCallback(AuroraLogLevel level, const char* module,
                              const char* message, unsigned int len) {
    const std::string_view moduleView = module != nullptr ? std::string_view(module) : std::string_view{};
    const std::string_view messageView = message != nullptr ? std::string_view(message, len) : std::string_view{};
    std::cerr << "[aurora] [" << static_cast<int>(level) << "] [" << moduleView << "] "
              << messageView << std::endl;
#if defined(__linux__) && !defined(__ANDROID__)
    if (messageView.find("No available video device") != std::string_view::npos) {
        g_auroraLinuxHint.store(kNoDisplayHint);
    } else if (messageView.find("VK_KHR_surface") != std::string_view::npos ||
               messageView.find("Null backend") != std::string_view::npos) {
        g_auroraLinuxHint.store(kNoVulkanHint);
    }
    if (level == LOG_FATAL) {
        if (const char* hint = g_auroraLinuxHint.load()) {
            ShowRuntimeFatalPopup("the graphics could not start", hint);
            return;
        }
    }
#endif
    if (level == LOG_FATAL) {
        ShowRuntimeFatalPopup("Aurora reported a fatal renderer error", messageView);
    }
}

const TranslatedFunctionInfo* ResolveEntry() {
    const auto* entry = TranslatedFunctionRegistry::FindByAddressPtr(kDefaultEntryAddress);
    if (!entry) {
        std::ostringstream oss;
        oss << "No translated function registered at address 0x" << std::hex << kDefaultEntryAddress;
        throw std::runtime_error(oss.str());
    }
    return entry;
}

void SeedCpuContext(CpuContext& cpu) {
    cpu.gpr[1] = 0x81700000u;
}

void DumpAccessViolationReport(const Memory::AccessViolation& ex,
                               std::string_view entryLabel) {
    const uint32_t address = ex.address();
    const size_t length = ex.length();
    const CpuContext* cpu = TryGetCpuContext();

    RT_LOG(RT_TAG_RUNTIME) << "===== Memory Access Violation =====" << std::endl;
    RT_LOG(RT_TAG_RUNTIME) << "Reason : " << ex.reason() << std::endl;
    std::cerr << std::hex << std::uppercase;
    RT_LOG(RT_TAG_RUNTIME) << "Address: 0x" << std::setw(8) << std::setfill('0') << address
              << " (+0x" << length << ")" << std::dec << std::setfill(' ') << std::endl;
    RT_LOG(RT_TAG_RUNTIME) << "Entry  : " << (entryLabel.empty() ? "(unknown)" : std::string(entryLabel)) << std::endl;
    RT_LOG(RT_TAG_RUNTIME) << "Mode   : strict (trap on unmapped)" << std::endl;
    RT_LOG(RT_TAG_RUNTIME) << "r1 seed: 0x81700000" << std::endl;
    if (cpu) {
        RT_LOG(RT_TAG_RUNTIME) << "CurrentCpuContext: " << cpu << "  r1=0x"
                  << std::hex << std::uppercase << cpu->gpr[1] << std::dec << std::nouppercase << std::endl;
        RT_LOG(RT_TAG_RUNTIME) << "Last recorded PC : 0x" << std::hex << std::uppercase << cpu->pc
                  << std::dec << std::nouppercase << std::endl;
    } else {
        RT_LOG(RT_TAG_RUNTIME) << "CurrentCpuContext: (null)" << std::endl;
    }

    SystemBridge::DumpCpuState(cpu);

    const auto regions = Memory::DescribeRegions();
    if (regions.empty()) {
        RT_LOG(RT_TAG_RUNTIME) << "Memory not initialized; no regions mapped." << std::endl;
        return;
    }

    RT_LOG(RT_TAG_RUNTIME) << "Mapped regions:" << std::endl;
    uint64_t bestDistance = std::numeric_limits<uint64_t>::max();
    std::string bestRegion;
    bool insideRegion = false;

    for (const auto& region : regions) {
        const uint64_t base = region.baseAddress;
        const uint64_t end = base + region.sizeBytes;
        const bool contains = address >= base && address < end;
        if (contains) {
            insideRegion = true;
            bestDistance = 0;
            bestRegion = region.name;
        } else {
            const uint64_t distance = address < base ? base - address : address - end + 1;
            if (distance < bestDistance) {
                bestDistance = distance;
                bestRegion = region.name;
            }
        }

        std::cerr << "  - " << region.name
                  << " 0x" << std::hex << std::setw(8) << std::setfill('0') << region.baseAddress
                  << " .. 0x" << std::setw(8) << (end - 1)
                  << std::dec << std::setfill(' ')
                  << " (" << region.sizeBytes / 1024 << " KiB";
        if (contains) {
            std::cerr << ", <-- access landed here";
        }
        std::cerr << ")" << std::endl;
    }

    if (!bestRegion.empty() && !insideRegion) {
        RT_LOG(RT_TAG_RUNTIME) << "Nearest region: " << bestRegion << " (" << bestDistance << " bytes away)" << std::endl;
    }

    RT_LOG(RT_TAG_RUNTIME) << "Verify that the installed game data and runtime build match." << std::endl;
}

#if defined(_WIN32)
PVOID g_vectoredSehHandle = nullptr;
constexpr DWORD kCppExceptionCodeGcc = 0x20474343; // "GCC" exception code
constexpr DWORD kCppExceptionCodeMsvc = 0xE06D7363;
// AddressSanitizer uses STATUS_FATAL_APP_EXIT when it detects an error and wants to report it.
// We must let ASan's handler run so it can print file/line information.
constexpr DWORD kAsanFatalAppExit = 0x40000015; // STATUS_FATAL_APP_EXIT
LONG ReportFatalSehAndExit(EXCEPTION_POINTERS* info);

void ReportStructuredException(EXCEPTION_POINTERS* info) {
    if (!info || !info->ExceptionRecord) {
        RT_LOG(RT_TAG_RUNTIME) << "Structured exception occurred, but no diagnostic info was captured." << std::endl;
        return;
    }

    const auto* record = info->ExceptionRecord;
    const auto code = record->ExceptionCode;
    std::cerr << std::hex << std::uppercase;
    RT_LOG(RT_TAG_RUNTIME) << "Structured exception 0x" << code;
    if (!g_lastEntryLabel.empty()) {
        std::cerr << " while executing " << g_lastEntryLabel;
    }
    std::cerr << std::dec << std::nouppercase << std::endl;

    const auto faultAddress = reinterpret_cast<uintptr_t>(record->ExceptionAddress);
    std::cerr << std::hex << std::uppercase;
    RT_LOG(RT_TAG_RUNTIME) << "Fault address: 0x" << faultAddress << std::dec << std::nouppercase << std::endl;

    if (code == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2) {
        const auto accessType = record->ExceptionInformation[0];
        const auto accessed = record->ExceptionInformation[1];
        RT_LOG(RT_TAG_RUNTIME) << "Access type: " << (accessType ? "write" : "read")
                  << " at 0x" << std::hex << std::uppercase << accessed << std::dec << std::nouppercase << std::endl;

        // Guardrail: flag raw GX gather pipe touches (0xCC00_8xxx) which must be routed through HLE.
        // Direct stores to this MMIO region (e.g., translated stfs/stb -0x8000(r4) with r4=0xCC010000)
        // will fault on the host. Emit an explicit hint so we know to fix the translation/HLE path instead
        // of chasing generic access violations.
        constexpr uintptr_t kGxGatherLo = 0xCC008000;
        constexpr uintptr_t kGxGatherHi = 0xCC009000; // one page past the 0x100-byte gather range for clarity
        if (accessed >= kGxGatherLo && accessed < kGxGatherHi) {
            RT_LOG(RT_TAG_RUNTIME) << "HINT: guest attempted a direct GX gather pipe write (0xCC00_8xxx)." << std::endl;
            RT_LOG(RT_TAG_RUNTIME) << "      These must go through GX_HLE_FIFO_Write*; check the translated function for" << std::endl;
            RT_LOG(RT_TAG_RUNTIME) << "      literal stores to -0x8000(r4) after lis r4,0xCC01 and route them via HLE." << std::endl;
        }
    }

#if defined(_M_X64) || defined(__x86_64__)
    const auto rip = info->ContextRecord ? info->ContextRecord->Rip : 0;
    const auto rsp = info->ContextRecord ? info->ContextRecord->Rsp : 0;
    std::cerr << std::hex << std::uppercase;
    RT_LOG(RT_TAG_RUNTIME) << "RIP=0x" << rip << " RSP=0x" << rsp << std::dec << std::nouppercase << std::endl;
#elif defined(_M_IX86)
    const auto eip = info->ContextRecord ? info->ContextRecord->Eip : 0;
    const auto esp = info->ContextRecord ? info->ContextRecord->Esp : 0;
    std::cerr << std::hex << std::uppercase;
    RT_LOG(RT_TAG_RUNTIME) << "EIP=0x" << eip << " ESP=0x" << esp << std::dec << std::nouppercase << std::endl;
#endif

    // Always dump CPU state on crash.
    RT_LOG(RT_TAG_RUNTIME) << "===== DUMPING CPU STATE =====" << std::endl;
    SystemBridge::DumpCpuState(TryGetCpuContext());
    std::cerr.flush();

    RT_LOG(RT_TAG_RUNTIME) << "Enable /DEBUG builds or capture a dump for full stack details." << std::endl;
    std::cerr.flush();
}



LONG CALLBACK SehLogger(EXCEPTION_POINTERS* info) {
    // Guest-space faults are the flat memory interception mechanism (MMIO,
    // deferred EFB reads, the executable-write guard, unmapped pages). The
    // flat module registers its own handler first, but registration order is
    // not guaranteed once another VEH is installed later, so consult it here
    // too - resolving a fault twice is a no-op.
    if (GuestFlat::HandleWriteWatch(info)) {
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (info->ExceptionRecord != nullptr &&
        info->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
        info->ExceptionRecord->NumberParameters >= 2 &&
        GuestFlat::HandleAccessViolation(
            reinterpret_cast<void*>(info->ExceptionRecord->ExceptionInformation[1]),
            info->ExceptionRecord->ExceptionInformation[0] != 0)) {
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (g_suppressSehReporting && g_sehJumpTarget) {
        g_sehLastExceptionCode = info->ExceptionRecord->ExceptionCode;
        g_sehLastExceptionAddress = reinterpret_cast<uintptr_t>(info->ExceptionRecord->ExceptionAddress);
        g_sehLastAccessType = 0;
        g_sehLastAccessedAddress = 0;
        if (g_sehLastExceptionCode == EXCEPTION_ACCESS_VIOLATION && info->ExceptionRecord->NumberParameters >= 2) {
            g_sehLastAccessType = static_cast<uint32_t>(info->ExceptionRecord->ExceptionInformation[0]);
            g_sehLastAccessedAddress = static_cast<uintptr_t>(info->ExceptionRecord->ExceptionInformation[1]);
        }
        longjmp(*g_sehJumpTarget, 1);
    }
    if (g_suppressSehReporting) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    // Let C++ exceptions propagate to std::terminate so we can log their what().
    if (info->ExceptionRecord->ExceptionCode == kCppExceptionCodeGcc ||
        info->ExceptionRecord->ExceptionCode == kCppExceptionCodeMsvc) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (info->ExceptionRecord->ExceptionCode == 0x40010006 || // DBG_PRINTEXCEPTION_C
        info->ExceptionRecord->ExceptionCode == 0x4001000A || // DBG_PRINTEXCEPTION_WIDE_C (OutputDebugStringW)
        info->ExceptionRecord->ExceptionCode == 0x406D1388 || // SetThreadName
        info->ExceptionRecord->ExceptionCode == kAsanFatalAppExit) { // ASan reporting - let it print first
        return EXCEPTION_CONTINUE_SEARCH;
    }
    // Software-raised exceptions (customer bit set) are used for internal control flow by
    // system DLLs (e.g. msxml6 while mscms parses a display colour profile) and are caught
    // by their own frame handlers. Only hardware faults are fatal at first chance; anything
    // else that truly goes unhandled reaches UnhandledSehFilter.
    if ((info->ExceptionRecord->ExceptionCode & 0x20000000u) != 0) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    // Likewise anything that isn't a processor fault: RPC raises its Win32 errors as exceptions and
    // handles them itself (the folder picker's shell raises RPC_S_SERVER_UNAVAILABLE, 0x6BA, on
    // some PCs). Faults are NTSTATUS errors of facility 0 (0xC000xxxx) or a misalignment.
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    if ((code & 0xFFFF0000u) != 0xC0000000u && code != EXCEPTION_DATATYPE_MISALIGNMENT) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    return ReportFatalSehAndExit(info);
}

LONG WINAPI UnhandledSehFilter(EXCEPTION_POINTERS* info) {
    if (info == nullptr || info->ExceptionRecord == nullptr) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    if (code == kCppExceptionCodeGcc || code == kCppExceptionCodeMsvc || code == kAsanFatalAppExit) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    return ReportFatalSehAndExit(info);
}

LONG ReportFatalSehAndExit(EXCEPTION_POINTERS* info) {
    // Guard against re-entrancy: if we crash while reporting, don't recurse
    static std::atomic_flag s_inCrashHandler = ATOMIC_FLAG_INIT;
    if (s_inCrashHandler.test_and_set()) {
        std::_Exit(EXIT_FAILURE);
    }
    CustomCheats::OnNativeCrash();

    // Report the structured exception with detailed information
    ReportStructuredException(info);
    const auto* record = info->ExceptionRecord;
    const DWORD code = record != nullptr ? record->ExceptionCode : 0;
    std::ostringstream popupDetails;
    popupDetails << "A native Windows exception (0x" << std::hex << std::uppercase << code << ") occurred";
    if (!g_lastEntryLabel.empty()) {
        popupDetails << " while executing " << g_lastEntryLabel;
    }
    if (code == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2) {
        popupDetails << ".\n\nThe game attempted a "
                     << (record->ExceptionInformation[0] ? "write" : "read")
                     << " at host address 0x" << record->ExceptionInformation[1];
    }
    popupDetails << ".\n\nThe process transcript and crash log contain the full CPU and stack diagnostics.";
    ShowRuntimeFatalPopup("a native crash occurred", popupDetails.str());
    DumpHostStackTrace();

    WriteFatalLogImpl("seh");
    
    // CRITICAL: Explicitly flush all output to ensure visibility with PowerShell redirection
    std::cerr << '\n';
    RT_LOG(RT_TAG_RUNTIME) << "===== FLUSHING OUTPUT BEFORE EXIT =====" << std::endl;
    std::cerr.flush();
    std::cout.flush();
    std::fflush(stdout);
    std::fflush(stderr);
    
    std::_Exit(EXIT_FAILURE);
}

void InstallSehLogger() {
    if (!g_vectoredSehHandle) {
        g_vectoredSehHandle = AddVectoredExceptionHandler(1, SehLogger);
        SetUnhandledExceptionFilter(UnhandledSehFilter);
    }
}
#else
// POSIX counterpart to SehLogger above. Unlike Windows' AddVectoredExceptionHandler, which lets
// GuestFlat and this module each install their own handler and defensively re-check each other,
// sigaction only allows one handler per signal - the second registration replaces the first
// instead of chaining. So this is the single SIGSEGV/SIGBUS handler for the whole process, and it
// owns checking GuestFlat's fault-interception logic first, exactly mirroring the order SehLogger
// already uses on Windows.
void ReportUnhandledSignalFault(int sig, void* faultAddress) {
    RT_LOG(RT_TAG_RUNTIME) << "Signal " << sig << " (fault address 0x" << std::hex
              << reinterpret_cast<uintptr_t>(faultAddress) << std::dec << ")";
    if (!g_lastEntryLabel.empty()) {
        std::cerr << " while executing " << g_lastEntryLabel;
    }
    std::cerr << std::endl;
    if (const CpuContext* cpu = TryGetCpuContext()) {
        RT_LOG(RT_TAG_RUNTIME) << "===== DUMPING CPU STATE =====" << std::endl;
        SystemBridge::DumpCpuState(cpu);
    }
    std::cerr.flush();
}

void PosixMemoryFaultHandler(int sig, siginfo_t* info, void* ucontextVoid) {
    void* faultAddress = info != nullptr ? info->si_addr : nullptr;
    bool isWrite = false;
#if defined(__x86_64__)
    // Standard glibc technique for a POSIX fastmem-style handler: bit 1 (0x2) of the hardware
    // error code x86 pushes on a page fault records whether it was a write.
    if (ucontextVoid != nullptr) {
        auto* uc = static_cast<ucontext_t*>(ucontextVoid);
#if defined(__APPLE__)
        isWrite = uc->uc_mcontext != nullptr && (uc->uc_mcontext->__es.__err & 0x2) != 0;
#else
        isWrite = (uc->uc_mcontext.gregs[REG_ERR] & 0x2) != 0;
#endif
    }
#endif

    // Guest-space faults are the flat memory interception mechanism (MMIO, deferred EFB reads,
    // the executable-write guard, unmapped pages). Resolving one here means resuming the
    // faulting instruction, which just returning from the handler does.
    if (faultAddress != nullptr && GuestFlat::HandleAccessViolation(faultAddress, isWrite)) {
        return;
    }

    if (g_suppressSehReporting && g_sehJumpTarget) {
        g_sehLastExceptionCode = static_cast<uint32_t>(sig);
        g_sehLastExceptionAddress = reinterpret_cast<uintptr_t>(faultAddress);
        g_sehLastAccessType = isWrite ? 1u : 0u;
        g_sehLastAccessedAddress = reinterpret_cast<uintptr_t>(faultAddress);
        siglongjmp(*g_sehJumpTarget, 1);
    }
    if (g_suppressSehReporting) {
        // Reporting suppressed but nobody armed a recovery jump: restore the default disposition
        // and re-raise so the process still terminates, instead of returning into the same fault.
        signal(sig, SIG_DFL);
        raise(sig);
        return;
    }

    // Guard against re-entrancy: if we crash while reporting, don't recurse.
    static std::atomic_flag s_inCrashHandler = ATOMIC_FLAG_INIT;
    if (s_inCrashHandler.test_and_set()) {
        std::_Exit(EXIT_FAILURE);
    }
    CustomCheats::OnNativeCrash();

    ReportUnhandledSignalFault(sig, faultAddress);
#if defined(__ANDROID__) && defined(__aarch64__)
    // Android has no host stack trace: log the faulting pc, lr and the frame-pointer chain, each as
    // module+offset, so a tester's crash can be symbolized against the same build's libmain.so.
    if (ucontextVoid != nullptr) {
        const auto& mc = static_cast<ucontext_t*>(ucontextVoid)->uc_mcontext;
        const auto where = [](uintptr_t address) {
            std::ostringstream text;
            text << "0x" << std::hex << address;
            Dl_info dl{};
            if (address != 0 && dladdr(reinterpret_cast<void*>(address), &dl) != 0 && dl.dli_fname != nullptr) {
                const char* slash = std::strrchr(dl.dli_fname, '/');
                text << " " << (slash != nullptr ? slash + 1 : dl.dli_fname) << "+0x"
                     << (address - reinterpret_cast<uintptr_t>(dl.dli_fbase));
            }
            return text.str();
        };
        RT_LOG(RT_TAG_RUNTIME) << "host pc " << where(mc.pc) << ", lr " << where(mc.regs[30]) << std::endl;
        uintptr_t fp = mc.regs[29];
        const uintptr_t sp = mc.sp;
        for (int depth = 0; depth < 32 && fp != 0 && (fp & 0xF) == 0 && fp >= sp && fp - sp < (8u << 20); ++depth) {
            const auto* frame = reinterpret_cast<const uintptr_t*>(fp);
            const uintptr_t next = frame[0];
            const uintptr_t ret = frame[1];
            if (ret == 0) break;
            RT_LOG(RT_TAG_RUNTIME) << "host #" << depth << " " << where(ret) << std::endl;
            if (next <= fp) break;
            fp = next;
        }
    }
#endif
    std::ostringstream popupDetails;
    popupDetails << "A native signal (" << sig << ") occurred";
    if (!g_lastEntryLabel.empty()) {
        popupDetails << " while executing " << g_lastEntryLabel;
    }
    if (faultAddress != nullptr) {
        popupDetails << ".\n\nThe game attempted a " << (isWrite ? "write" : "read")
                     << " at host address 0x" << std::hex
                     << reinterpret_cast<uintptr_t>(faultAddress) << std::dec;
    }
    popupDetails << ".\n\nThe process transcript and crash log contain the full CPU and stack "
                    "diagnostics.";
    ShowRuntimeFatalPopup("a native crash occurred", popupDetails.str());
    DumpHostStackTrace();
    WriteFatalLogImpl(sig == SIGBUS ? "sigbus" : "sigsegv");

    std::cerr.flush();
    std::cout.flush();
    std::fflush(stdout);
    std::fflush(stderr);
    std::_Exit(EXIT_FAILURE);
}

void InstallPosixMemoryFaultHandler() {
    struct sigaction action {};
    action.sa_sigaction = PosixMemoryFaultHandler;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    sigaction(SIGSEGV, &action, nullptr);
    // A touch beyond a memfd-backed mapping's ftruncate()'d size raises SIGBUS rather than
    // SIGSEGV on Linux; region sizing should make this unreachable, but routing it to the same
    // handler costs nothing and avoids a silent gap if it ever isn't.
    sigaction(SIGBUS, &action, nullptr);
}
#endif

void AbortSignalHandler(int signum) {
    // Guard against re-entrancy if multiple aborts are raised in quick succession
    if (g_abortSignalHandled.test_and_set()) {
        std::_Exit(EXIT_FAILURE);
    }
    CustomCheats::OnNativeCrash();

    // abort() bypasses atexit, so the guest-memory fault summary has to be
    // emitted here too. It is idempotent, so a later AtExitHandler is a no-op.
    GuestFlat::LogFaultSummary();

    ShowRuntimeFatalPopup("a fatal internal error occurred",
                          "The process called abort while running the game or Aurora renderer.\n\n"
                          "This usually means an unimplemented function, failed renderer assertion, "
                          "or another unrecoverable runtime condition was reached.");

    // Skip detailed dump if already reported by another handler
    if (g_fatalErrorReported.load(std::memory_order_acquire)) {
        std::fflush(stderr);
        std::fflush(stdout);
        std::_Exit(EXIT_FAILURE);
    }

    WriteFatalLogImpl("sigabrt");

    std::fflush(stderr);
    std::fflush(stdout);
    std::_Exit(EXIT_FAILURE);
}

} // namespace

// Retained as the thin public wrapper over WriteFatalLogImpl (declared in
// system_bridge.h); it has no in-tree callers because every fatal path now goes
// through RuntimeCrash::WriteCrashArtifacts.
void WriteFatalLog(std::string_view reason) {
    WriteFatalLogImpl(reason);
}

void SetRuntimeExitCode(int code) {
    SetRuntimeExitCodeImpl(code);
}

// Global handler called via atexit() to flush buffers before any exit
static void AtExitHandler() {
    // End-of-run guest memory report. This runs before the fatal-report check
    // below because the counters describe the whole session and are just as
    // interesting after a crash as after a clean exit.
    GuestFlat::LogFaultSummary();

    // Skip if already reported by another handler
    if (g_fatalErrorReported.load(std::memory_order_acquire)) {
        return;
    }
    if (g_exitCodeSet.load(std::memory_order_relaxed) &&
        g_lastExitCode.load(std::memory_order_relaxed) != 0) {
        ShowRuntimeFatalPopup("the runtime exited with an error",
                              "The game stopped after reporting a fatal error. Check the process transcript and crash log for details.");
        WriteFatalLogImpl("exitcode");
    }

    std::cerr.flush();
    std::cout.flush();
    std::fflush(stdout);
    std::fflush(stderr);
}

// Global terminate handler for uncaught exceptions
static void TerminateHandler() {
    // Skip detailed dump if already reported
    if (g_fatalErrorReported.load(std::memory_order_acquire)) {
        std::fflush(stderr);
        std::_Exit(EXIT_FAILURE);
    }
    std::string terminateDetails;
    if (auto ex = std::current_exception()) {
        try {
            std::rethrow_exception(ex);
        } catch (const std::exception& e) {
            terminateDetails = std::string("Unhandled C++ exception: ") + e.what();
            RT_LOG(RT_TAG_RUNTIME) << "Unhandled C++ exception: " << e.what() << std::endl;
        } catch (...) {
            terminateDetails = "Unhandled non-std C++ exception.";
            RT_LOG(RT_TAG_RUNTIME) << "Unhandled non-std C++ exception." << std::endl;
        }
    } else {
        terminateDetails = "std::terminate() without current exception.";
    }
    ShowRuntimeFatalPopup("an unhandled C++ exception occurred", terminateDetails);
    const std::string hostStackSummary = FormatHostStackTrace(1);
    if (!hostStackSummary.empty()) {
        terminateDetails.append("\n");
        terminateDetails.append(hostStackSummary);
    }
    WriteFatalLogImpl("terminate", terminateDetails);
    RT_LOG(RT_TAG_RUNTIME) << "std::terminate() called - program exiting" << std::endl;
    std::cerr.flush();
    DumpHostStackTrace();
    if (const CpuContext* cpu = TryGetCpuContext()) {
        RT_LOG(RT_TAG_RUNTIME) << "CPU state at terminate:" << std::endl;
        SystemBridge::DumpCpuState(cpu);
    }
    std::fflush(stderr);
    std::_Exit(EXIT_FAILURE);
}

// Runtime entry point: loads the configuration, brings up aurora and runs the game.
// Shader wait ([video] wait_for_shaders, AppSettings.waitShaders): before the game's first instruction runs, wait
// until the boot prewarm has rebuilt every cached shader, with every compile worker on it. The game
// thread has not started, so no VI retrace or audio waits on this (Beta 3's per-room wait ran on
// the retrace path and stalled gameplay). Android shows the progress (GameActivity, nativeShaderWait).
namespace ShaderWait {
std::atomic<uint32_t> g_state{0};      // 0 not reached yet, 1 waiting, 2 game started
std::atomic<uint32_t> g_total{0};
std::atomic<uint32_t> g_remaining{0};

static void Run() {
    // PowerVR BXM keeps no driver pipeline cache (vk_webgpu.cpp), so there the wait compiled all ~14K
    // pipelines on every start (~15 a second on a BXM-8-256): BXM skips the wait. The game starts at
    // once; the shaders a room draws go to the front of the queue (the pipeline cache's room record,
    // aurora_set_pipeline_room) and the rest build in the background, so a new room can miss some objects
    // for a moment. 1.2 skipped it on every PowerVR, and a Rogue (driver cache saved) then drew the case
    // and the rooms with holes while ~14K pipelines compiled one at a time (1.2 report, GM9446: brown
    // blocks in the case, more of them on picking ammo). A Rogue waits again, as every other GPU: the
    // first start builds the cache, the next ones load it (GE8320 1.0: 13866 in 97 s).
    // RE4_PVR_SHADER_WAIT=1 keeps the wait on BXM too.
    // RE4_PVR_ROOM_WAIT=1 (test mode on any GPU) skips the boot wait like BXM so room transitions
    // exercise the per-room shader wait against unready prewarm pipelines.
    const bool forcePvrRoomWait = [] {
        const char* v = std::getenv("RE4_PVR_ROOM_WAIT");
        return v != nullptr && v[0] == '1';
    }();
    if (RuntimeConfigFile::WaitForShaders() &&
        ((aurora_gpu_is_powervr() && !aurora_pipeline_cache_saved()) || forcePvrRoomWait)) {
        static const bool s_keepWait = [] {
            const char* v = std::getenv("RE4_PVR_SHADER_WAIT");
            return v != nullptr && v[0] == '1';
        }();
        if (!s_keepWait) {
            RT_LOG(RT_TAG_RUNTIME) << "shader wait: skipped "
                                   << (forcePvrRoomWait ? "(RE4_PVR_ROOM_WAIT=1)"
                                                        : "on PowerVR without a saved driver cache")
                                   << ", shaders compile while playing (" << aurora_get_queued_pipeline_count()
                                   << " queued)" << std::endl;
            g_state.store(2, std::memory_order_release);
            return;
        }
    }
    if (!aurora_pipeline_cache_saved() && RuntimeConfigFile::WaitForShaders()) {
        RT_LOG(RT_TAG_RUNTIME) << "shader wait: driver pipeline cache not saved on this GPU, every start compiles" << std::endl;
    }
    // OpenGL ES has no compile worker: queued pipelines build only at the end of a drawn frame, and this
    // wait draws none, so it stayed at 0 / 13932 forever (1.1 report: renderer switched to OpenGL on a
    // phone whose Vulkan runs had filled the cache). There the game builds them a few per frame instead.
    if (RuntimeConfigFile::WaitForShaders() && !aurora_pipelines_compile_in_background()) {
        RT_LOG(RT_TAG_RUNTIME) << "shader wait: skipped, this renderer compiles shaders only while drawing ("
                               << aurora_get_queued_pipeline_count() << " queued)" << std::endl;
        g_state.store(2, std::memory_order_release);
        return;
    }
    const uint32_t total = RuntimeConfigFile::WaitForShaders() ? aurora_get_queued_pipeline_count() : 0;
    if (total == 0) {
        g_state.store(2, std::memory_order_release);
        return;
    }
    g_total.store(total, std::memory_order_relaxed);
    g_remaining.store(total, std::memory_order_relaxed);
    g_state.store(1, std::memory_order_release);
    aurora_set_pipeline_loading_boost(true);
    const auto start = std::chrono::steady_clock::now();
    auto lastLog = start;
    for (;;) {
        UpdateAuroraAndProcessEvents();
        const uint32_t remaining = aurora_get_queued_pipeline_count();
        g_remaining.store(remaining, std::memory_order_relaxed);
        if (remaining == 0) break;
        // The GPU driver ran out of memory making a pipeline (Infinix X656, PowerVR GE8320): the
        // prewarm stops there and the rest build while playing, instead of a fatal renderer error.
        if (aurora_pipelines_out_of_memory()) {
            RT_LOG(RT_TAG_RUNTIME) << "shader wait: stopped at " << (total - remaining) << "/" << total
                                   << ", the GPU driver ran out of memory; the rest build while playing" << std::endl;
            break;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - lastLog >= std::chrono::seconds(5)) {
            lastLog = now;
            RT_LOG(RT_TAG_RUNTIME) << "shader wait: " << (total - remaining) << "/" << total << std::endl;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    aurora_set_pipeline_loading_boost(false);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    RT_LOG(RT_TAG_RUNTIME) << "shader wait: " << total << " shaders ready in " << ms.count() << " ms" << std::endl;
    g_state.store(2, std::memory_order_release);
}
}  // namespace ShaderWait

int RuntimeMain(int argc, char** argv) {
    // Must run before the transcript duplicates stdout/stderr: it decides what
    // those descriptors are mirrored to now that the products are GUI-subsystem.
    AttachParentConsoleForDiagnostics();
#if defined(_WIN32)
    ConfigureWindowsFatalDialogBehavior();
    InstallSehLogger();
    WindowsTimerResolutionGuard timerResolutionGuard;
#else
    InstallPosixMemoryFaultHandler();
#endif
    InitializeProcessTranscript(argc, argv);
    std::signal(SIGABRT, AbortSignalHandler);
    // Install exit/terminate handlers to ensure we get crash info
    std::atexit(AtExitHandler);
    std::set_terminate(TerminateHandler);
    
    std::string currentEntryLabel;

    try {
        if (argc != 1) {
            throw std::invalid_argument("The game runtime does not accept command-line options; use Config.toml through the installed host.");
        }
        RuntimeConfigFile::LogLoadedConfig();
        CustomCheats::CheckCrashRecoveryAtStartup();
#if !defined(__ANDROID__)
        RT_LOG(RT_TAG_RUNTIME) << "translation: " << RuntimeConfig::kTranslationModeLabel << std::endl;
#endif
        // The player's own extracted game (game_folder.h); on Windows it is asked for at first start.
        if (!GameFolder::EnsureConfigured()) {
            SetRuntimeExitCodeImpl(0);
            ShutdownProcessTranscript();
            return 0;
        }
#if defined(__ANDROID__)
        // Determinism testing on a phone: debug.re4.det=1 turns the lockstep timing on,
        // debug.re4.dethash / detdump set RE4_DET_HASH / RE4_DET_DUMP (det_hash.h) and
        // debug.re4.script[2|3] the scripted remote (RE4_INPUT_SCRIPT), 91 characters each.
        {
            const auto property = [](const char* name) {
                char value[PROP_VALUE_MAX] = {};
                return __system_property_get(name, value) > 0 ? std::string(value) : std::string();
            };
            if (property("debug.re4.det") == "1") {
                setenv("RE4_DETERMINISTIC", "1", 1);
            }
            // The device, for reports from phones nobody here can reach over adb.
            {
                std::string cpus;
                for (int cpu = 0; cpu < 16; ++cpu) {
                    char path[96];
                    std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
                    FILE* file = std::fopen(path, "r");
                    if (file == nullptr) continue;
                    long khz = 0;
                    if (std::fscanf(file, "%ld", &khz) == 1) {
                        cpus += cpus.empty() ? "" : " ";
                        cpus += std::to_string(cpu) + ":" + std::to_string(khz / 1000);
                    }
                    std::fclose(file);
                }
                RT_LOG(RT_TAG_RUNTIME) << "device: " << property("ro.product.manufacturer") << " "
                                       << property("ro.product.model") << ", soc "
                                       << property("ro.soc.manufacturer") << " " << property("ro.soc.model")
                                       << " (" << property("ro.board.platform") << "), Android "
                                       << property("ro.build.version.release") << " (SDK "
                                       << property("ro.build.version.sdk") << "), cpu max MHz " << cpus
                                       << ", display " << (std::getenv("RE4_DISPLAY_HZ") ? std::getenv("RE4_DISPLAY_HZ") : "?")
                                       << " Hz" << std::endl;
                RT_LOG(RT_TAG_RUNTIME) << "settings: fsr "
                                       << RuntimeConfigFile::Fsr() << ", texture filter " << RuntimeConfigFile::TextureFilter() << ", gx thread " << RuntimeConfigFile::GxThread()
                                       << ", resolution " << RuntimeConfigFile::Get().resolutionMultiplier.value_or(-1.0f)
                                       << ", dynamic " << RuntimeConfigFile::DynamicResolution()
                                       << ", thermal " << RuntimeConfigFile::ThermalControl()
                                       << ", hd textures " << RuntimeConfigFile::HdTextures() << ", texture keys " << RuntimeConfigFile::TextureKeyReport()
                                       << ", vsync " << RuntimeConfigFile::VSync(true) << ", gpu compat "
                                       << RuntimeConfigFile::GpuCompat() << ", 60 fps "
                                       << [] {
                                              // The launcher's switch reaches the runtime as RE4_60FPS, not
                                              // Config.toml, so reports said nothing about it (1.0 testers).
                                              const char* v = std::getenv("RE4_60FPS");
                                              return v == nullptr ? "unset" : v[0] == '1' ? "full" : v[0] == '2' ? "lite" : v[0] == '3' ? "adaptive" : "off";
                                          }() << std::endl;
                RT_LOG(RT_TAG_RUNTIME) << "translation: " << RuntimeConfig::kTranslationModeLabel << std::endl;
            }
            // Beta builds log frame timing every two seconds: testers' phones are out of adb's reach,
            // so their console.log has to carry the whole picture.
            {
                char cmdline[128] = {};
                if (FILE* file = std::fopen("/proc/self/cmdline", "r")) {
                    std::fread(cmdline, 1, sizeof(cmdline) - 1, file);
                    std::fclose(file);
                }
                // The game runs in "<package>:game".
                const std::string_view process(cmdline);
                if (process.find(".beta:") != std::string_view::npos && std::getenv("RE4_LOG_FPS") == nullptr) {
                    setenv("RE4_LOG_FPS", "1", 1);
                    RT_LOG(RT_TAG_RUNTIME) << "beta build: frame timing log on" << std::endl;
                }
            }
            for (const auto& [prop, env] : {std::pair{"debug.re4.dethash", "RE4_DET_HASH"},
                                            std::pair{"debug.re4.detdump", "RE4_DET_DUMP"},
                                            std::pair{"debug.re4.lobbytest", "RE4_LOBBY_TEST"},
                                            std::pair{"debug.re4.tsonly", "RE4_NET_TAILSCALE_ONLY"},
                                            std::pair{"debug.re4.tapscript", "RE4_TAP_SCRIPT"},
                                            std::pair{"debug.re4.warp", "RE4_WARP"},
                                            std::pair{"debug.re4.logfps", "RE4_LOG_FPS"},
                                            std::pair{"debug.re4.patchreadback", "RE4_PATCH_READBACK"}}) {
                if (const std::string value = property(prop); !value.empty()) {
                    setenv(env, value.c_str(), 1);
                }
            }
            std::string script = property("debug.re4.script") + property("debug.re4.script2") +
                                 property("debug.re4.script3");
            if (!script.empty()) {
                setenv("RE4_INPUT_SCRIPT", script.c_str(), 1);
            }
            if (const std::string session = property("debug.re4.sscript"); !session.empty()) {
                setenv("RE4_SESSION_SCRIPT", session.c_str(), 1);
            }
            // Any other variable for an experiment: debug.re4.env = "NAME=value;NAME=value".
            const std::string extra = property("debug.re4.env");
            for (size_t start = 0; start < extra.size();) {
                size_t end = extra.find(';', start);
                if (end == std::string::npos) end = extra.size();
                const std::string item = extra.substr(start, end - start);
                if (const size_t eq = item.find('='); eq != std::string::npos && eq > 0) {
                    setenv(item.substr(0, eq).c_str(), item.substr(eq + 1).c_str(), 1);
                }
                start = end + 1;
            }
            // Phones whose SELinux keeps debug.* properties from apps: env.txt in RE4_LOG_DIR (the
            // run's folder) or a folder above it, e.g. /sdcard/RE4Wii-Beta/env.txt (adb push),
            // one NAME=value a line, applied before the GPU driver loads.
            std::FILE* envFile = nullptr;
            if (const char* logDir = std::getenv("RE4_LOG_DIR"); logDir != nullptr) {
                for (std::filesystem::path dir(logDir); envFile == nullptr && !dir.empty() && dir != dir.parent_path();
                     dir = dir.parent_path()) {
                    envFile = std::fopen((dir / "env.txt").c_str(), "r");
                }
            }
            // Without "All files access" there is no RE4_LOG_DIR: Android/data/<app>/files/env.txt
            // (beside Config.toml), so testers can still use it with a file manager.
            if (envFile == nullptr) {
                envFile = std::fopen((RuntimeConfigFile::ApplicationDataDirectory() / "env.txt").c_str(), "r");
            }
            {
                if (std::FILE* file = envFile) {
                    char line[512];
                    while (std::fgets(line, sizeof(line), file) != nullptr) {
                        std::string item(line);
                        while (!item.empty() && (item.back() == '\n' || item.back() == '\r' || item.back() == ' ')) {
                            item.pop_back();
                        }
                        if (const size_t eq = item.find('='); eq != std::string::npos && eq > 0 && item[0] != '#') {
                            setenv(item.substr(0, eq).c_str(), item.substr(eq + 1).c_str(), 1);
                            RT_LOG(RT_TAG_RUNTIME) << "env.txt: " << item << std::endl;
                        }
                    }
                    std::fclose(file);
                }
            }
        }
#endif
        if (const char* deterministic = std::getenv("RE4_DETERMINISTIC");
            deterministic != nullptr && std::string(deterministic) == "1") {
            DetClock::Enable();
        }
        // Network play: the session settings turn deterministic mode on and feed every frame's
        // input from all players (netplay_session.h).
        // A restart out of a LAN room lands here: the session file names the players, and the NAND
        // switches to the session's copy of the host's save before anything reads it.
        {
            NetplaySession::Config netplay;
            int saveFile = 0;
            if (NetplayStart::TakePendingSession(netplay, saveFile)) {
                netplay.autopilot = true;
                netplay.saveFile = saveFile;
                NetplaySession::Start(netplay);
            } else if (NetplaySession::LoadConfigFromEnvironment(netplay)) {
                NetplaySession::Start(netplay);
            }
            NetplaySession::SetStallHandler(&NetplayUi::OnSessionStall);
        }
        if (RuntimeConfigFile::DiscordPresenceEnabled()) {
            DiscordPresence::Initialize(RuntimeConfigFile::DiscordClientId(), "Resident Evil 4 Wii");
        }
        SystemBridge::Initialize();
        TranslatedFunctionRegistry::Finalize();

        // Initialize Aurora (graphics backend)
        // We use auto backend (or specific if needed) and set a default window size.
        // This is required for GX commands (like texture loading) to work.
        AuroraConfig auroraConfig = {};
        auroraConfig.appName = RuntimeProduct::Active().displayName.data();
        const auto applicationDataDirectory = RuntimeConfigFile::ApplicationDataDirectory();
        const auto legacyCacheDirectory = applicationDataDirectory / "Cache";
        std::filesystem::path rendererCacheDirectory = legacyCacheDirectory;
        const char* externalCacheEnv = std::getenv("RE4_EXTERNAL_CACHE");
        const bool forceExternalCache =
            externalCacheEnv != nullptr && std::string_view(externalCacheEnv) == "1";
        if (!forceExternalCache) {
            if (const char* envCacheDir = std::getenv("WIICOMPILED_CACHE_DIR");
                envCacheDir != nullptr && *envCacheDir != '\0') {
                rendererCacheDirectory = std::filesystem::path(envCacheDir);
            }
        }
        std::error_code rendererPathError;
        std::filesystem::create_directories(rendererCacheDirectory, rendererPathError);
        if (rendererPathError) {
            RT_LOG(RT_TAG_RUNTIME) << "Unable to create renderer cache directory "
                      << RuntimeConfigFile::PathToUtf8(rendererCacheDirectory) << ": "
                      << rendererPathError.message() << std::endl;
        }
        // One-time move of SQLite shader caches from external dataDir/Cache to internal files/Cache
        // when the internal copy does not exist yet (Android storage cleaners wipe external Cache/).
        if (!rendererPathError && rendererCacheDirectory != legacyCacheDirectory) {
            std::error_code eqEc;
            const bool sameDir = std::filesystem::equivalent(rendererCacheDirectory, legacyCacheDirectory, eqEc);
            if (!sameDir) {
                for (const char* baseName : {"dawn_cache.db", "pipeline_cache.db"}) {
                    const std::string base(baseName);
                    const auto dstDb = rendererCacheDirectory / base;
                    const auto srcDb = legacyCacheDirectory / base;
                    std::error_code ec;
                    const bool dstPresent = std::filesystem::is_regular_file(dstDb, ec) && !ec &&
                                            std::filesystem::file_size(dstDb, ec) > 0 && !ec;
                    if (dstPresent) {
                        continue;
                    }
                    ec.clear();
                    if (!std::filesystem::is_regular_file(srcDb, ec) || ec) {
                        continue;
                    }
                    const auto srcSize = std::filesystem::file_size(srcDb, ec);
                    if (ec || srcSize == 0) {
                        continue;
                    }
                    const auto dstDbTmp = rendererCacheDirectory / (base + ".migrate.tmp");
                    const auto srcWal = legacyCacheDirectory / (base + "-wal");
                    const auto dstWal = rendererCacheDirectory / (base + "-wal");
                    const auto dstWalTmp = rendererCacheDirectory / (base + "-wal.migrate.tmp");
                    const auto srcShm = legacyCacheDirectory / (base + "-shm");
                    const auto dstShm = rendererCacheDirectory / (base + "-shm");

                    std::filesystem::copy_file(
                        srcDb, dstDbTmp, std::filesystem::copy_options::overwrite_existing, ec);
                    if (ec) {
                        RT_LOG(RT_TAG_RUNTIME) << "shader cache: failed to copy " << base << ": "
                                               << ec.message() << std::endl;
                        std::filesystem::remove(dstDbTmp, ec);
                        continue;
                    }
                    bool hasWal = false;
                    uintmax_t walSize = 0;
                    ec.clear();
                    if (std::filesystem::is_regular_file(srcWal, ec) && !ec) {
                        walSize = std::filesystem::file_size(srcWal, ec);
                        if (!ec && walSize > 0) {
                            std::filesystem::copy_file(
                                srcWal, dstWalTmp, std::filesystem::copy_options::overwrite_existing, ec);
                            if (ec) {
                                RT_LOG(RT_TAG_RUNTIME) << "shader cache: failed to copy " << base
                                                       << "-wal: " << ec.message() << std::endl;
                                std::filesystem::remove(dstWalTmp, ec);
                                std::filesystem::remove(dstDbTmp, ec);
                                continue;
                            }
                            hasWal = true;
                        }
                    }
                    std::filesystem::remove(dstShm, ec);
                    if (!hasWal) {
                        std::filesystem::remove(dstWal, ec);
                    } else {
                        ec.clear();
                        std::filesystem::rename(dstWalTmp, dstWal, ec);
                        if (ec) {
                            std::filesystem::remove(dstWalTmp, ec);
                            std::filesystem::remove(dstDbTmp, ec);
                            continue;
                        }
                    }
                    ec.clear();
                    std::filesystem::rename(dstDbTmp, dstDb, ec);
                    if (ec) {
                        std::filesystem::remove(dstDbTmp, ec);
                        continue;
                    }
                    std::filesystem::remove(srcDb, ec);
                    std::filesystem::remove(srcWal, ec);
                    std::filesystem::remove(srcShm, ec);
                    RT_LOG(RT_TAG_RUNTIME) << "shader cache: moved " << base << " (" << srcSize << " B"
                                           << (hasWal ? (", wal " + std::to_string(walSize) + " B") : "")
                                           << ") to " << RuntimeConfigFile::PathToUtf8(rendererCacheDirectory)
                                           << std::endl;
                }
                std::error_code rmEc;
                if (std::filesystem::is_directory(legacyCacheDirectory, rmEc) && !rmEc &&
                    std::filesystem::is_empty(legacyCacheDirectory, rmEc) && !rmEc) {
                    std::filesystem::remove(legacyCacheDirectory, rmEc);
                }
            }
        }
        const std::string auroraUserPath = RuntimeConfigFile::PathToUtf8(applicationDataDirectory);
        const std::string auroraCachePath = RuntimeConfigFile::PathToUtf8(rendererCacheDirectory);
        auroraConfig.userPath = auroraUserPath.c_str();
        auroraConfig.cachePath = auroraCachePath.c_str();
        // initial_pipeline_cache.db (optional, merged into the user's cache at startup)
        // sits beside the executable, or in the app's unpacked runtime folder on Android.
        const auto runtimeDirectory = RuntimeConfigFile::ExecutableDirectory();
        const std::string auroraResourcesPath =
            runtimeDirectory ? RuntimeConfigFile::PathToUtf8(*runtimeDirectory) : std::string();
        if (!auroraResourcesPath.empty()) {
            auroraConfig.resourcesPath = auroraResourcesPath.c_str();
        }
        auroraConfig.logCallback = &RuntimeAuroraLogCallback;
        auroraConfig.logLevel = LOG_DEBUG;
        // Display settings: aspect_mode, else the older widescreen/force_16_9 keys.
        DisplaySettings::Settings displaySettings;
        displaySettings.aspect = RuntimeConfigFile::AspectMode(
            RuntimeConfigFile::ForceAspect169Enabled()      ? DisplaySettings::kAspect16x9
            : !RuntimeConfigFile::WidescreenEnabled(true) ? DisplaySettings::kAspect4x3
                                                          : DisplaySettings::kAspectFill);
        displaySettings.renderScale = RuntimeConfigFile::ResolutionMultiplier(1.0f);
        DisplaySettings::Initialize(displaySettings);
        DisplaySettings::SetRealWidescreen(RuntimeConfigFile::RealWidescreen());
        DisplaySettings::SetDynamicResolution(RuntimeConfigFile::DynamicResolution());
        aurora_set_frameskip(RuntimeConfigFile::Frameskip());
        Thermal::SetEnabled(RuntimeConfigFile::ThermalControl());
        const bool configWidescreen = DisplaySettings::GameWidescreen();
        auroraConfig.windowWidth = configWidescreen ? 854 : 640;
        auroraConfig.windowHeight = 480;
        auroraConfig.windowWidth = RuntimeConfigFile::WindowWidth(auroraConfig.windowWidth);
        auroraConfig.windowHeight = RuntimeConfigFile::WindowHeight(auroraConfig.windowHeight);
        auroraConfig.hasWindowPosition = RuntimeConfigFile::WindowPosition(
            auroraConfig.windowPosX, auroraConfig.windowPosY);
        auroraConfig.allowJoystickBackgroundEvents = true;
        auroraConfig.disableCopyFilter = RuntimeConfigFile::DisableCopyFilter(true);
        // Dolphin-style custom textures. Aurora indexes <userPath>/texture_replacements
        // once during aurora_initialize, so both knobs only take effect on the next launch.
        // Dumps name each unmatched texture the way its replacement would have to be named,
        // which is only useful while the index is live - hence the conjunction.
        // HD Textures and the texture key report both work through the replacement index.
        auroraConfig.hdTextureMode = static_cast<uint8_t>(RuntimeConfigFile::HdTextures());
        auroraConfig.hdCacheMegabytes = RuntimeConfigFile::HdCacheMb();
        auroraConfig.reportTextureKeys = RuntimeConfigFile::TextureKeyReport();
        auroraConfig.allowTextureReplacements = RuntimeConfigFile::TextureReplacements(false) ||
                                                auroraConfig.hdTextureMode != 0 ||
                                                auroraConfig.reportTextureKeys;
        auroraConfig.allowTextureDumps = RuntimeConfigFile::TextureReplacements(false) &&
                                         RuntimeConfigFile::TextureDumps(false);
        // Android: /sdcard/RE4Wii[-Beta]/Textures (GameActivity), so a file manager can fill it.
        if (const char* textureDir = std::getenv("RE4_TEXTURE_DIR"); textureDir && *textureDir) {
            auroraConfig.textureRoot = textureDir;
        }
        // The packs ticked in Settings > Mods > Texture Packs, in order (set even when none is ticked).
        auroraConfig.texturePacks = std::getenv("RE4_TEXTURE_PACKS");
        if (const char* hdDir = std::getenv("RE4_HD_CACHE_DIR"); hdDir && *hdDir) {
            auroraConfig.hdCacheRoot = hdDir;
        }
        // No vsync knob: aurora always configures a non-blocking present mode.
        auroraConfig.desiredBackend = BACKEND_AUTO;
        // GPU driver workarounds: picked from the graphics adapter unless the player forced them.
        auroraConfig.gpuCompat = static_cast<AuroraGpuCompat>(RuntimeConfigFile::GpuCompat());
        // FSR1 sharpens the picture when it is drawn larger than the game rendered it.
        aurora_set_fsr(RuntimeConfigFile::Fsr());
        // Texture Detail: the Wii's mip level below native resolution + anisotropic filtering.
        aurora_set_texture_filter(RuntimeConfigFile::TextureFilter());
        // DisplaySettings applies the viewport policy and render height at the first frame boundary.
        // One table for both directions. RuntimeConfigFile::IsSupportedGraphicsApi
        // whitelists exactly these config names, so an unrecognised value has
        // already been rejected (and reported) at parse time.
        struct GraphicsBackendEntry {
            const char* configName;
            AuroraBackend backend;
        };
#if defined(__APPLE__)
        static constexpr std::array<GraphicsBackendEntry, 2> kGraphicsBackends{{
            {"auto", BACKEND_AUTO}, {"metal", BACKEND_METAL},
        }};
// only vulkan for linux
#elif defined(__linux__)
            static constexpr std::array<GraphicsBackendEntry, 2> kGraphicsBackends{{
            {"auto", BACKEND_AUTO}, {"vulkan", BACKEND_VULKAN},
        }};
#elif defined(_WIN32)
        static constexpr std::array<GraphicsBackendEntry, 3> kGraphicsBackends{{
            {"auto", BACKEND_AUTO}, {"d3d12", BACKEND_D3D12}, {"vulkan", BACKEND_VULKAN},
        }};

#endif
        const auto backendDisplayName = [](AuroraBackend value) -> const char* {
            for (const auto& entry : kGraphicsBackends) {
                if (entry.backend == value) {
                    return entry.configName;
                }
            }
            return "unknown";
        };

        const std::string backend = RuntimeConfigFile::GraphicsApi("auto");
        for (const auto& entry : kGraphicsBackends) {
            if (backend == entry.configName) {
                auroraConfig.desiredBackend = entry.backend;
                break;
            }
        }
        const AuroraBackend requestedBackend = auroraConfig.desiredBackend;

        // SDL only reads its Wii driver hint when the joystick subsystem starts, which
        // aurora_initialize does; a Bluetooth Wii Remote paired before launch must be
        // visible on that first scan.
        WiiRemoteInput::ConfigureSdlHints(RuntimeConfigFile::WiiRemotesEnabled(true));
#if defined(__ANDROID__)
        // Graphics debugging on a phone without a rebuild: `adb shell setprop debug.re4.gfx
        // validate,robust` reaches aurora's device setup as AURORA_GFX_FLAGS (webgpu/gpu.cpp).
        // A property holds 91 characters, so debug.re4.gfx2 and gfx3 continue the list.
        {
            std::string flags;
            for (const char* name : {"debug.re4.gfx", "debug.re4.gfx2", "debug.re4.gfx3"}) {
                char value[PROP_VALUE_MAX] = {};
                if (__system_property_get(name, value) > 0) {
                    flags += flags.empty() ? "" : ",";
                    flags += value;
                }
            }
            if (!flags.empty()) {
                setenv("AURORA_GFX_FLAGS", flags.c_str(), 1);
                RT_LOG(RT_TAG_RUNTIME) << "debug.re4.gfx flags: " << flags << std::endl;
            }
        }
#endif
        // [video] gx_thread: aurora reads RE4_GX_THREAD once, so set it before the first GX call.
        // An env value already set (debug.re4.env, shell) wins.
        if (std::getenv("RE4_GX_THREAD") == nullptr && RuntimeConfigFile::GxThread()) {
#if defined(_WIN32)
            _putenv_s("RE4_GX_THREAD", "1");
#else
            setenv("RE4_GX_THREAD", "1", 0);
#endif
        }


        // Apply V-Sync before aurora_initialize so the first wgpuSurfaceConfigure picks the final
        // present mode (Fifo/FifoRelaxed) instead of creating a Mailbox swapchain and rebuilding it
        // on frame 1. RE4_DEFER_BOOT_VSYNC=1 restores the old deferred behaviour for A/B testing.
        if (const char* deferVsync = std::getenv("RE4_DEFER_BOOT_VSYNC");
            deferVsync == nullptr || deferVsync[0] != '1') {
            aurora_set_vsync(RuntimeConfigFile::VSync(true));
        }

        const AuroraInfo auroraInfo = aurora_initialize(0, nullptr, &auroraConfig);
        if (auroraInfo.initializationStatus != AURORA_INITIALIZATION_SUCCESS) {
            throw std::runtime_error(auroraInfo.initializationError != nullptr
                ? auroraInfo.initializationError : "No supported graphics backend is available");
        }
        if (requestedBackend != BACKEND_AUTO && auroraInfo.backend != requestedBackend) {
            RT_LOG(RT_TAG_RUNTIME) << "graphics_api=\"" << backend
                      << "\" is not available on this system; aurora fell back to \""
                      << backendDisplayName(auroraInfo.backend)
                      << "\". See the [aurora::gpu] lines above for the reason." << std::endl;
        } else {
            RT_LOG(RT_TAG_RUNTIME) << "graphics backend: " << backendDisplayName(auroraInfo.backend)
                      << std::endl;
        }
#if defined(__linux__) && !defined(__ANDROID__)
        // Dawn falls back to its null adapter when there is no Vulkan driver; nothing would draw.
        if (auroraInfo.backend == BACKEND_NULL) {
            RT_LOG(RT_TAG_RUNTIME) << "no Vulkan driver: aurora fell back to the null backend" << std::endl;
            ShowRuntimeFatalPopup("the graphics could not start", kNoVulkanHint);
            MarkFatalErrorReported();
            std::exit(EXIT_FAILURE);
        }
#endif
        GraphicsInfo::Set(auroraInfo.gpuName != nullptr ? auroraInfo.gpuName : "", auroraInfo.gpuCompatActive);
        RT_LOG(RT_TAG_RUNTIME) << "graphics adapter: " << GraphicsInfo::Name() << ", compatibility fixes "
                  << (auroraInfo.gpuCompatActive ? "on" : "off") << std::endl;
        aurora_set_frame_worker_wait_callback(ServiceGuestTimingDuringAuroraFrameWait);
        GxGuestWrite::InstallAuroraHooks();
        // AxfxReverbNative::Install(): the earlier port's nw4r FxReverbHi at 0x8026C210; Basara has none.
        DisplaySettings::OnFrameBoundary(auroraInfo.windowSize.native_fb_width,
                                         auroraInfo.windowSize.native_fb_height);
        settings_overlay::InitializeRuntimeSettings();
#if !defined(__ANDROID__)
        VirtualRemote::LoadDeviceSensitivitiesFromConfig();
#endif
        static constexpr const char* kAspectNames[] = {"original 4:3", "16:9", "fill"};
        RT_LOG(RT_TAG_CONFIG) << "display aspect=" << kAspectNames[displaySettings.aspect]
                  << " SCGetAspectRatio=" << (configWidescreen ? 1 : 0)
                  << " render=" << DisplaySettings::LinesForScale(displaySettings.renderScale) << " lines ("
                  << displaySettings.renderScale << "x)"
                  << " window=" << auroraInfo.windowSize.width << "x" << auroraInfo.windowSize.height
                  << " native=" << auroraInfo.windowSize.native_fb_width << "x"
                  << auroraInfo.windowSize.native_fb_height << std::endl;
        g_auroraInitialized.store(true, std::memory_order_release);
        ShaderWait::Run();

        auto entry = ResolveEntry();
        InitializePersistentCpuContext();
        auto& cpu = GetPersistentCpuContext();
        SeedCpuContext(cpu);
        
        // Initialize the fiber-based threading system
        Fiber::GuestFiberManager::Initialize();

        // Deterministic mode: the controllers as boot sees them, until the first retrace latches.
        if (DetClock::Enabled()) {
            FrameInput::Latch(0);
        }
        
        CpuContextScope cpuScope(&cpu);

        std::string label = entry->name;
        if (label.empty()) {
            std::ostringstream oss;
            oss << "0x" << std::hex << entry->address;
            label = oss.str();
        }
        currentEntryLabel = label;
        g_lastEntryLabel = currentEntryLabel;

        InvokeIndirectCpu(entry->address, &cpu);
        const uint32_t result = cpu.gpr[3];
        RT_LOG(RT_TAG_RUNTIME) << label << " => 0x" << std::hex << result << std::dec << " (" << result << ")" << std::endl;
        
        // Shutdown fiber system
        Fiber::GuestFiberManager::Shutdown();
        WindowPlacementPersistence::Flush(true);
        aurora_shutdown();
        DiscordPresence::Shutdown();
        SetRuntimeExitCodeImpl(0);
        ShutdownProcessTranscript();
        return 0;
    } catch (const Memory::AccessViolation& ex) {
        std::cerr << "Runtime error: " << ex.what() << std::endl;
        DumpAccessViolationReport(ex, currentEntryLabel);
        std::ostringstream details;
        details << "addr=0x" << std::hex << std::uppercase << ex.address()
                << " len=0x" << ex.length()
                << std::dec << std::nouppercase
                << " reason=" << ex.reason();
        ShowRuntimeFatalPopup("a guest memory access was out of bounds", details.str());
        WriteFatalLogImpl("access_violation", details.str());
        SetRuntimeExitCodeImpl(1);
        Fiber::GuestFiberManager::Shutdown();
        WindowPlacementPersistence::Flush(true);
        aurora_shutdown();
        DiscordPresence::Shutdown();
        ShutdownProcessTranscript();
        return 1;
    } catch (const std::exception& ex) {
        std::cerr << "Runtime error: " << ex.what() << std::endl;
        SystemBridge::DumpCpuState(TryGetCpuContext());
        ShowRuntimeFatalPopup("a runtime exception occurred", ex.what());
        WriteFatalLogImpl("exception");
        SetRuntimeExitCodeImpl(1);
        Fiber::GuestFiberManager::Shutdown();
        WindowPlacementPersistence::Flush(true);
        aurora_shutdown();
        DiscordPresence::Shutdown();
        ShutdownProcessTranscript();
        return 1;
    }
}

#if defined(__ANDROID__)
// SDL's Android activity loads libmain.so and runs the game through its exported SDL_main.
extern "C" __attribute__((visibility("default"))) int SDL_main(int argc, char** argv) {
    // fdsan aborts apps targeting API 30+ on a close of a descriptor some other owner tagged. A tester's
    // PowerVR phone died that way after a room change (fd owned by a unique_fd, closer not found yet).
    // Warn once in logcat instead; the close itself goes through as it did before fdsan existed.
    android_fdsan_set_error_level(ANDROID_FDSAN_ERROR_LEVEL_WARN_ONCE);
    return RuntimeMain(argc, argv);
}
#else
int main(int argc, char** argv) {
    return RuntimeMain(argc, argv);
}
#endif
extern "C" bool g_dynamicAspectRatioEnabled = false;
