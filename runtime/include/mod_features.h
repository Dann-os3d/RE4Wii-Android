#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>

// Supported non-disc mod pack files resolved by dvd.cpp in the same pack priority order as disc files.
namespace DvdModExtras {
std::filesystem::path MoveDatPath();
std::filesystem::path QuickSlotWavPath();
bool HasMoveDat();
bool HasQuickSlotWav();
} // namespace DvdModExtras

namespace ModSound {
void PlayQuickSlot();
void Mix(int16_t* lr, size_t frames, uint32_t rate);
} // namespace ModSound

namespace QuickSlots {
// Setting mode: 0 Auto (on only when an enabled pack provides sound/quickslot.wav), 1 On, 2 Off.
constexpr int kModeAuto = 0;
constexpr int kModeOn = 1;
constexpr int kModeOff = 2;
void SetMode(int mode);
int Mode();
} // namespace QuickSlots
