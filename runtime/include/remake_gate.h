#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

struct CpuContext;

// Single gate and switch for every RE4 Remake mod-pack code feature.
// Decided once at boot after the Mods folder scan in dvd.cpp, before any game hook runs:
//   On() == true  iff  switch is On (RE4_REMAKE != 0, setting On), RE4_MODS != 0, and
//                      at least one enabled mod pack provides a Remake file.
// All Remake hooks check `if (!Remake::On())` first and take the original game path untouched.
namespace Remake {
constexpr int kSettingLegacyAuto = 0;  // pre-2.0 Auto; migrated once on first start
constexpr int kSettingOff = 1;         // default
constexpr int kSettingOn = 2;

enum class FileKind : uint8_t {
    MoveDat = 0,
    FinishDat,
    MeleeDat,
    ReactDat,
    QuickSlotWav,
    Count,
};

void SetSetting(int mode);
int Setting();
bool SwitchAllowed();

void ResetScan();
void RecordFile(FileKind kind, const std::filesystem::path& path, const std::string& packName);
void Finalize(bool modsDisabled);

bool On();

// Quick Slots also work in the plain game (no mods). Decided once at boot in Finalize():
// env RE4_QUICK_SLOTS=1 forces on and =0 forces off; otherwise On() or the Quick Slots
// setting (Off/On, Android pref / desktop Config.toml [game] quick_slots).
void SetQuickSlotsSetting(bool on);
bool QuickSlotsOn();

std::filesystem::path FilePath(FileKind kind);
bool HasFile(FileKind kind);

inline std::filesystem::path MoveDatPath() { return FilePath(FileKind::MoveDat); }
inline std::filesystem::path FinishDatPath() { return FilePath(FileKind::FinishDat); }
inline std::filesystem::path MeleeDatPath() { return FilePath(FileKind::MeleeDat); }
inline std::filesystem::path ReactDatPath() { return FilePath(FileKind::ReactDat); }
inline std::filesystem::path QuickSlotWavPath() { return FilePath(FileKind::QuickSlotWav); }

inline bool HasMoveDat() { return HasFile(FileKind::MoveDat); }
inline bool HasFinishDat() { return HasFile(FileKind::FinishDat); }
inline bool HasMeleeDat() { return HasFile(FileKind::MeleeDat); }
inline bool HasReactDat() { return HasFile(FileKind::ReactDat); }
inline bool HasQuickSlotWav() { return HasFile(FileKind::QuickSlotWav); }
} // namespace Remake

namespace ModSound {
void PlayQuickSlot();
void Mix(int16_t* lr, size_t frames, uint32_t rate);
} // namespace ModSound

namespace RemakeReact {
// Called from MotionSetCore (0x8011C310) when Remake::On() is true.
void FilterMotionSet(uint32_t model, uint32_t motionPtr, uint32_t& m0, uint32_t& m1, uint32_t hokan, uint32_t& flag);
} // namespace RemakeReact

namespace RemakeMelee {
constexpr int kFinishPick = 103;
// The player side of the same hook: a kick prompt's motion becomes a melee.dat move (remake_melee.cpp).
void FilterPlayerMotionSet(uint32_t model, uint32_t motionPtr, uint32_t& m0, uint32_t& m1, uint32_t hokan,
                           uint32_t flag);
// Mixes melee.dat variants, the game's own kick (-1), and kFinishPick when allowFinish is true.
int DrawKickOrFinish(int kind, bool allowFinish);
void ForceNextPick(int kind, int pick);
} // namespace RemakeMelee

namespace RemakeFinish {
// Dm_NeckBreak's MotionSetCore hook (0x8011C310) swaps 0x2BA/0x2BB for the armed finisher's enemy motion and seq.
void FilterMotionSet(uint32_t model, uint32_t motionPtr, uint32_t& m0, uint32_t& m1, uint32_t hokan, uint32_t& flag);
// MotionMove hook (0x8011CCD8) offers the ground execute prompt for Ganados in DownWakeWait.
void OnEnemyMotionMove(CpuContext* ctx, uint32_t em);
// ActBtn.set hook (0x8007DF3C) notes kick prompts so SetPlDamage distinguishes kicks from enemy grabs.
void NotePrompt(uint32_t actId, uint32_t cb, uint32_t em);
} // namespace RemakeFinish

namespace RemakeCutscene {
// Returns kRemakeVanillaLeonAddr with the disc's original Leon archive for `costume` when Remake::On()
// and Leon's archive is replaced by a mod; returns 0 otherwise (no swap).
uint32_t VanillaLeonArchive(uint8_t costume);
} // namespace RemakeCutscene
