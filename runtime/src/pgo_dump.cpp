// Instrumented (MKW_PGO=generate) builds only: the game process is killed rather than exited on
// Android, so the profile runtime's atexit dump never runs. A background thread writes the
// counters every RE4_PGO_DUMP seconds (30 by default) to <log or data dir>/libmain.profraw;
// the counters are cumulative, so the last write holds the whole session.
#if defined(MKW_PGO_GENERATE)

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

extern "C" int __llvm_profile_write_file(void);
extern "C" void __llvm_profile_set_filename(const char*);

namespace {

const char* DumpDirectory() {
    for (const char* name : {"RE4_LOG_DIR", "WIICOMPILED_DATA_DIR"}) {
        const char* v = std::getenv(name);
        if (v && *v) return v;
    }
    return nullptr;
}

struct PgoDumper {
    PgoDumper() {
        std::thread([] {
            // The Java side sets the directories just before the library loads; give it a moment.
            const char* dir = nullptr;
            for (int i = 0; i < 60 && !(dir = DumpDirectory()); ++i) {
                std::this_thread::sleep_for(std::chrono::seconds(1));
            }
            static std::string path = std::string(dir ? dir : "/data/local/tmp") + "/libmain.profraw";
            __llvm_profile_set_filename(path.c_str());
            int seconds = 30;
            if (const char* v = std::getenv("RE4_PGO_DUMP")) seconds = std::max(5, std::atoi(v));
            std::fprintf(stderr, "[pgo] profile dump every %d s to %s\n", seconds, path.c_str());
            for (int n = 1;; ++n) {
                std::this_thread::sleep_for(std::chrono::seconds(seconds));
                // The profile runtime opens the file for append (it truncates only once, at
                // start-up), so every dump used to add a whole cumulative copy and llvm-profdata
                // summed them all (2026-11-26: 42 copies, 776 MB). Truncate first: the file then
                // holds one profile, the session so far.
                if (std::FILE* f = std::fopen(path.c_str(), "wb")) std::fclose(f);
                const int rc = __llvm_profile_write_file();
                long bytes = -1;
                if (std::FILE* f = std::fopen(path.c_str(), "rb")) {
                    std::fseek(f, 0, SEEK_END);
                    bytes = std::ftell(f);
                    std::fclose(f);
                }
                std::fprintf(stderr, "[pgo] dump %d (%d s): rc %d, %.1f MB\n", n, n * seconds, rc,
                             bytes / (1024.0 * 1024.0));
                std::fflush(stderr);
            }
        }).detach();
    }
} g_pgoDumper;

}  // namespace

#endif
