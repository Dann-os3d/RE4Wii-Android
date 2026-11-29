// RE4 Remake cutscenes (spec item 8): while the Remake gate is On and Leon's archive is replaced by
// a mod, real-time cutscenes (Event::ExeBeginEvt 0x800F4F2C) and the codec screen (tel00ModelInit
// 0x96DA2768) read the disc's original Leon archive from the fixed MEM2 slot kRemakeVanillaLeonAddr
// (0x94D80000, 2.5 MiB) so modded Leon stays in gameplay while cutscenes show the original Leon
// (model, textures, palettes, head/face). Loaded once per costume; never reloaded per frame.
#include "remake_gate.h"

#include "memory.h"
#include "runtime_log.h"
#include "system_bridge.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

bool DvdReadVanillaWholeFile(const std::string& dvdPath, std::vector<uint8_t>& out);  // hle/storage/dvd.cpp
bool DvdIsPathModded(const std::string& dvdPath);                                     // hle/storage/dvd.cpp
extern "C" void GxNotifyGuestRamDmaWrite(uint32_t addr, uint32_t size);               // hle/gx/gx_objects.cpp

namespace RemakeCutscene {
namespace {
uint32_t Be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

const char* LeonDrsPath(uint8_t costume) {
    switch (costume) {
    case 0: return "/Em/pl00.drs";  // Jacket
    case 1: return "/Em/pl08.drs";  // No jacket
    case 2: return "/Em/pl09.drs";  // Tactical vest
    case 3: return "/Em/pl10.drs";  // RPD
    case 4: return "/Em/pl16.drs";  // Mafia
    default: return "/Em/pl00.drs";
    }
}

int g_loadedCostume = -1;
int g_failedCostume = -1;
} // namespace

uint32_t VanillaLeonArchive(uint8_t costume) {
    if (!Remake::On()) return 0u;
    const char* path = LeonDrsPath(costume);
    if (!DvdIsPathModded(path)) return 0u;

    const int want = static_cast<int>(costume);
    if (g_loadedCostume == want) return kRemakeVanillaLeonAddr;
    if (g_failedCostume == want) return 0u;

    std::vector<uint8_t> bytes;
    if (!DvdReadVanillaWholeFile(path, bytes) || bytes.size() < 0x400u) {
        g_failedCostume = want;
        RT_LOGF(RT_TAG_RUNTIME, "remake cutscene: failed to read original disc %s\n", path);
        return 0u;
    }
    const uint32_t size = Be32(&bytes[0x24]);
    const uint32_t offset = Be32(&bytes[0x2C]);
    uint8_t* dst = nullptr;
    if (size == 0u || size > kRemakeVanillaLeonSize || offset < 0x400u || offset > bytes.size() ||
        size > bytes.size() - offset || (dst = Memory::GetPointer(kRemakeVanillaLeonAddr, size)) == nullptr) {
        g_failedCostume = want;
        RT_LOGF(RT_TAG_RUNTIME, "remake cutscene: original disc %s invalid (offset=0x%X size=%u)\n", path, offset,
                size);
        return 0u;
    }
    std::memcpy(dst, bytes.data() + offset, size);
    GxNotifyGuestRamDmaWrite(kRemakeVanillaLeonAddr, size);
    g_loadedCostume = want;
    g_failedCostume = -1;
    RT_LOGF(RT_TAG_RUNTIME, "remake cutscene: loaded original disc %s into 0x%08X (%u bytes)\n", path,
            kRemakeVanillaLeonAddr, size);
    return kRemakeVanillaLeonAddr;
}
} // namespace RemakeCutscene
