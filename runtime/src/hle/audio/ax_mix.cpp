#include "ax_dsp.h"

#include "ax_internal.h"

#include "abi_bridge.h"
#include "audio_backend.h"
#include "ax_mix_kernels.h"
#include "hle_stubs.h"
#include "isa/big_endian.h"
#include "memory.h"
#include "music_attenuation.h"
#include "ppc_runtime.h"
#include "runtime_config.h"
#include "runtime_log.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#if defined(__linux__)
#include <sched.h>
#endif

namespace AxDspHle {
namespace {
// RE4_LOG_FPS: the mix worker's time mixing, the guest's time waiting for it, and its last CPU.
std::atomic<uint64_t> g_mixNanos{0}, g_mixWaitNanos{0};
std::atomic<uint32_t> g_mixes{0};
std::atomic<int> g_mixCpu{-1};
// RE4_LOG_FPS: mixed voice frames that came out as near-Nyquist noise, and the last such voice
// (sample format << 48 | SRC ratio << 16 | rms).
std::atomic<uint32_t> g_noisyVoiceFrames{0};
std::atomic<uint64_t> g_noisyVoiceKind{0};

std::filesystem::path FindDspCoefficientRom() {
    if (const auto executableDirectory = RuntimeConfigFile::ExecutableDirectory()) {
        const auto adjacent = *executableDirectory / "dsp_coef.bin";
        if (std::filesystem::is_regular_file(adjacent)) {
            return adjacent;
        }
    }

    for (auto base = std::filesystem::current_path(); !base.empty();) {
        const auto sourceTreeAsset = base / "runtime" / "assets" / "dsp" / "dsp_coef.bin";
        if (std::filesystem::is_regular_file(sourceTreeAsset)) {
            return sourceTreeAsset;
        }
        const auto parent = base.parent_path();
        if (parent == base) {
            break;
        }
        base = parent;
    }

    throw std::runtime_error("Missing bundled Wii DSP coefficient ROM (dsp_coef.bin)");
}

class AXWii {
public:
    AXWii() {
        m_lastMainVolume = 0x8000;
        m_lastAuxVolumes.fill(0x8000);
    }

    ~AXWii() { ShutdownMixWorker(); }

    void Initialize() {
        // Every entry point that resets or reconfigures mix state joins the
        // worker first: the mix owns those members outright while it runs.
        JoinMix();
        RefreshMixMemoryMap();
        std::lock_guard<std::mutex> lock(m_mutex);
        m_mixWorkerEnabled = RuntimeConfigFile::AudioMixWorkerEnabled(true);
        MarkDspInitialized();
        ResetDspTaskGlobals();
        m_mailState = MailState::WaitingForCmdListSize;
        m_cmdListSize = 0;
        m_toDspBusy = false;
        m_cpuMails.clear();
        m_compressorPos = 0;
        m_deferredResumeCallbacks = 0;
        // Both layouts are re-derived from the ucode CRC by ConfigureFromTask;
        // until one arrives, the PB layout is detected per parameter block and
        // the command layout is probed per command list.
        m_pbLayout = PBLayout::Unknown;
        m_commandLayout = AXCommandLayout::Auto;
        m_ucodeCrc = 0;
        m_auxOutCount = 0;
        m_auxInCount = 0;
        m_deferredAux = false;
        LoadResamplingCoefficients();
        PushMail(kDspInit);
    }

    void Stop() {
        JoinMix();
        std::lock_guard<std::mutex> lock(m_mutex);
        m_mailState = MailState::WaitingForCmdListSize;
        m_cmdListSize = 0;
        m_toDspBusy = false;
        m_cpuMails.clear();
        m_lastCpuMail = 0;
        m_compressorPos = 0;
        m_deferredResumeCallbacks = 0;
        m_ucodeCrc = 0;
    }

    void ConfigureFromTask(uint32_t taskPtr) {
        // ConfigureFromTaskLocked rewrites the ucode CRC and the PB/command
        // layouts, all of which the mix reads.
        JoinMix();
        std::lock_guard<std::mutex> lock(m_mutex);
        ConfigureFromTaskLocked(taskPtr);
    }

    static bool ClockOptEnabled() noexcept {
        static const bool enabled = [] {
            const char* v = std::getenv("RE4_CLOCK_OPT");
            return v == nullptr || v[0] != '0';
        }();
        return enabled;
    }

    void JoinMix() {
        if (m_mixThread.joinable()) {
            const bool timeWait = !ClockOptEnabled() || VI_HLE_IdleTimingEnabled();
            const auto start = timeWait ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            std::unique_lock<std::mutex> lock(m_mixMutex);
            if (m_mixPending && !m_mixBusy) {
                m_mixWake.notify_one();  // queued while the worker polls: no need to wait out its slice
            }
            m_mixIdle.wait(lock, [this] { return !m_mixPending && !m_mixBusy; });
            if (timeWait) {
                g_mixWaitNanos.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - start).count()), std::memory_order_relaxed);
            }
        }
        PublishAuxOutputs();
    }

    bool MixBusy() {
        if (!m_mixThread.joinable()) {
            return false;
        }
        std::lock_guard<std::mutex> lock(m_mixMutex);
        return m_mixPending || m_mixBusy;
    }

    void ShutdownMixWorker() {
        if (!m_mixThread.joinable()) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(m_mixMutex);
            m_mixStop = true;
        }
        m_mixWake.notify_all();
        m_mixThread.join();
    }

    void SetMixWorkerEnabled(bool enabled) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_mixWorkerEnabled = enabled;
    }

    void SendMail(uint32_t mail) {
        std::lock_guard<std::mutex> lock(m_mutex);
        HandleMail(mail);
        m_toDspBusy = false;
    }

    void QueueResumeCallback() {
        std::lock_guard<std::mutex> lock(m_mutex);
        ++m_deferredResumeCallbacks;
    }

    void ServiceDeferredCallbacks() {
        while (true) {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_deferredResumeCallbacks == 0) {
                    break;
                }
                --m_deferredResumeCallbacks;
            }
            InvokeAxTaskCallback(0x2cu, false);
        }
        ServiceTaskCancel();
    }

    // DSPCancelTask only sets DSP_TASK_FLAG_CANCEL (task+8, bit 1); the DSP then ends the task and
    // its done callback (__AXDSPDoneCallback) wakes __AXOutQuit, which sleeps until it runs (AXQuit
    // in RE4's soft reset). Here that happens on the next AI block, after the quitting thread slept.
    void ServiceTaskCancel() {
        constexpr uint32_t kTaskFlagCancel = 2u;
        constexpr uint32_t kTaskStateDone = 3u;
        const uint32_t task = g_axTaskPtr;
        if (task == 0 || (ReadGuestU32OrZero(task + 0x08u) & kTaskFlagCancel) == 0 ||
            ReadGuestU32OrZero(task + 0x00u) == kTaskStateDone) {
            return;
        }
        Memory::TryWrite32(task + 0x00u, kTaskStateDone);
        if (ReadGuestU32OrZero(kDspFirstTaskAddr) == task && ReadGuestU32OrZero(task + 0x38u) == 0) {
            Memory::TryWrite32(kDspFirstTaskAddr, 0);
            Memory::TryWrite32(kDspCurrentTaskAddr, 0);
            Memory::TryWrite32(kDspRunningTaskAddr, 0);
        }
        RT_LOG(RT_TAG_AUDIO) << "DSP task 0x" << std::hex << task << std::dec << " cancelled; running its done callback"
                             << std::endl;
        InvokeAxTaskCallback(0x30u, true);
    }

    uint32_t CheckMailToDSP() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_toDspBusy ? 1u : 0u;
    }

    uint32_t CheckMailFromDSP() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_cpuMails.empty() ? 0u : 1u;
    }

    uint32_t ReadMailFromDSP() {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_cpuMails.empty()) {
            return m_lastCpuMail & 0x7fffffffu;
        }
        m_lastCpuMail = m_cpuMails.front();
        m_cpuMails.pop_front();
        return m_lastCpuMail;
    }

private:
    // What DispatchCommandList has to know about a command list before it is
    // allowed to leave the guest thread.
    struct CommandListScan {
        uint32_t outputCommands = 0;
        uint32_t auxInputCount = 0;
        // Three blocks per MIX_AUX* (x3) plus four per UPL_AUX* (x2) = 17.
        std::array<uint32_t, 24> auxInputAddrs{};
    };

    struct AuxBlock {
        uint32_t addr = 0;
        std::array<int32_t, kAxSamplesPerFrame> data{};
    };

    enum Cmd : uint16_t {
        CMD_SETUP = 0x00,
        CMD_ADD_TO_LR = 0x01,
        CMD_SUB_TO_LR = 0x02,
        CMD_ADD_SUB_TO_LR = 0x03,
        CMD_PROCESS = 0x04,
        CMD_MIX_AUXA = 0x05,
        CMD_MIX_AUXB = 0x06,
        CMD_MIX_AUXC = 0x07,
        CMD_UPL_AUXA_MIX_LRSC = 0x08,
        CMD_UPL_AUXB_MIX_LRSC = 0x09,
        CMD_COMPRESSOR = 0x0a,
        CMD_OUTPUT = 0x0b,
        CMD_OUTPUT_DPL2 = 0x0c,
        CMD_WM_OUTPUT = 0x0d,
        CMD_END = 0x0e,
    };


    static constexpr uint16_t kCmdSetPbAddressOld = 0x04;

    struct DecodedCommand {
        Cmd cmd = CMD_SETUP;
        bool setsPbAddress = false;
    };

    static DecodedCommand DecodeCommand(uint16_t raw, AXCommandLayout layout) {
        if (layout != AXCommandLayout::Old) {
            return {static_cast<Cmd>(raw), false};
        }
        if (raw == kCmdSetPbAddressOld) {
            return {CMD_SETUP, true};
        }
        return {static_cast<Cmd>(raw > kCmdSetPbAddressOld ? raw - 1u : raw), false};
    }

    // The old layout runs the PB chain the previous SET_PB_ADDRESS stashed, and
    // ProcessPBList applies the old per-millisecond PB update walk for it.
    static bool UsesStashedPbAddress(AXCommandLayout layout) {
        return layout == AXCommandLayout::Old;
    }

    // Only the plain New encoding puts a volume halfword in front of OUTPUT's
    // two addresses; Old and NewNoOutputVolume both imply 0x8000.
    static bool OutputCarriesVolume(AXCommandLayout layout) {
        return layout != AXCommandLayout::Old && layout != AXCommandLayout::NewNoOutputVolume;
    }

    void PushMail(uint32_t mail) {
        m_cpuMails.push_back(mail);
    }

    void HandleMail(uint32_t mail) {
        switch (m_mailState) {
        case MailState::WaitingForCmdListSize:
            if ((mail & kMailCmdListMask) == kMailCmdList) {
                m_cmdListSize = mail & 0xffffu;
                m_mailState = MailState::WaitingForCmdListAddress;
            } else if ((mail & 0xffff0000u) == kTaskMailToDsp) {
                HandleTaskMail(mail);
            }
            break;
        case MailState::WaitingForCmdListAddress:
            // The previous mix owns m_cmdList, the mix buses and the PB chain
            // until it finishes. In practice this join is free
            JoinMix();
            CopyCmdList(mail, m_cmdListSize);
            DispatchCommandList();
            m_cmdListSize = 0;
            //  yield mail and the deferred resume callback are still raised synchronously at mail time,
            PushMail(kDspYield);
            ++m_deferredResumeCallbacks;
            m_mailState = MailState::WaitingForNextTask;
            break;
        case MailState::WaitingForNextTask:
            if ((mail & kMailCmdListMask) == kMailCmdList) {
                m_cmdListSize = mail & 0xffffu;
                m_mailState = MailState::WaitingForCmdListAddress;
            } else {
                HandleTaskMail(mail);
            }
            break;
        }
    }

    void HandleTaskMail(uint32_t mail) {
        switch (mail) {
        case kMailResume:
            PushMail(kDspResume);
            m_mailState = MailState::WaitingForCmdListSize;
            break;
        case kMailNewUCode:
        case kMailContinue:
            m_mailState = MailState::WaitingForCmdListSize;
            break;
        case kMailReset:
            PushMail(kDspDone);
            m_mailState = MailState::WaitingForCmdListSize;
            break;
        default:
            m_mailState = MailState::WaitingForCmdListSize;
            break;
        }
    }

    void CopyCmdList(uint32_t addr, uint32_t sizeWords) {
        if (sizeWords > m_cmdList.size()) {
            // Truncating a command list drops whole commands
            if (!m_loggedCmdListTruncated.exchange(true, std::memory_order_relaxed)) {
                RT_LOGF(RT_TAG_AUDIO,
                             "command list of %u words exceeds the %zu-word buffer; truncating\n",
                             sizeWords, m_cmdList.size());
                std::fflush(stderr);
            }
            sizeWords = static_cast<uint32_t>(m_cmdList.size());
        }
        for (uint32_t i = 0; i < sizeWords; ++i) {
            m_cmdList[i] = Memory::Read16(addr + i * 2);
        }
    }

    // Everything that must be observed at mail time happens here, before the mix leaves the
    // guest thread: the DSP sync mails OUTPUT commands raise (so the mail sequence doesn't
    // depend on where the mix runs)
    void DispatchCommandList() {
        AXCommandLayout layout = m_commandLayout;
        if (layout == AXCommandLayout::Auto) {
            const bool validNew = ScanCommandList(AXCommandLayout::New, nullptr);
            const bool validNewNoOutputVolume = ScanCommandList(AXCommandLayout::NewNoOutputVolume, nullptr);
            const bool validOld = ScanCommandList(AXCommandLayout::Old, nullptr);
            layout = validNew ? AXCommandLayout::New :
                     (validNewNoOutputVolume ? AXCommandLayout::NewNoOutputVolume :
                      (validOld ? AXCommandLayout::Old : AXCommandLayout::New));
        }

        CommandListScan scan{};
        ScanCommandList(layout, &scan);
        for (uint32_t i = 0; i < scan.outputCommands; ++i) {
            PushMail(kDspSync);
        }

        const bool deferred = m_mixWorkerEnabled && EnsureMixWorker();
        m_deferredAux = deferred;
        m_auxInCount = 0;
        if (deferred) {
            for (uint32_t i = 0; i < scan.auxInputCount && m_auxInCount < m_auxIn.size(); ++i) {
                AuxBlock& block = m_auxIn[m_auxInCount++];
                block.addr = scan.auxInputAddrs[i];
                ReadGuestS32Buffer(block.addr, block.data.data(), kAxSamplesPerFrame);
            }
        }

        m_mixLayout = layout;
        m_mixCmdListSize = m_cmdListSize;
        if (deferred) {
            bool wake = true;
            {
                std::lock_guard<std::mutex> lock(m_mixMutex);
                m_mixPending = true;
                wake = m_mixDeepSleep || !MixPollEnabled();
            }
            if (wake) {
                m_mixWake.notify_one();
            }
            return;
        }

        ExecuteCommandList(m_mixLayout, m_mixCmdListSize);
    }

    bool CanReadWords(uint32_t idx, uint32_t count) const {
        return idx <= m_cmdListSize && count <= m_cmdListSize - idx;
    }

    // Walks the command list for a candidate layout
    bool ScanCommandList(AXCommandLayout layout, CommandListScan* scan) const {
        uint32_t idx = 0;
        bool end = false;
        auto addAuxInput = [&](uint32_t addr, uint32_t blocks) {
            if (!scan) {
                return;
            }
            for (uint32_t block = 0; block < blocks; ++block) {
                if (scan->auxInputCount >= scan->auxInputAddrs.size()) {
                    return;
                }
                scan->auxInputAddrs[scan->auxInputCount++] =
                    addr + block * kAxSamplesPerFrame * static_cast<uint32_t>(sizeof(int32_t));
            }
        };
        auto wordAddress = [&](uint32_t base) {
            return Hilo(m_cmdList[base], m_cmdList[base + 1]);
        };

        while (!end) {
            if (!CanReadWords(idx, 1)) {
                return false;
            }
            const uint16_t cmd = m_cmdList[idx++];
            const uint32_t operandBase = idx;
            auto skip = [&](uint32_t words) {
                if (!CanReadWords(idx, words)) {
                    return false;
                }
                idx += words;
                return true;
            };

            const DecodedCommand decoded = DecodeCommand(cmd, layout);
            if (decoded.setsPbAddress) {
                if (!skip(2)) return false;
                continue;
            }

            switch (decoded.cmd) {
            case CMD_SETUP:
            case CMD_ADD_TO_LR:
            case CMD_SUB_TO_LR:
            case CMD_ADD_SUB_TO_LR:
                if (!skip(2)) return false;
                break;
            case CMD_PROCESS:
                if (!UsesStashedPbAddress(layout) && !skip(2)) return false;
                break;
            case CMD_MIX_AUXA:
            case CMD_MIX_AUXB:
            case CMD_MIX_AUXC:
                if (!skip(5)) return false;
                // volume, write address, read address; the mix reads three
                // consecutive 96-word blocks from the read address.
                addAuxInput(wordAddress(operandBase + 3), 3);
                break;
            case CMD_UPL_AUXA_MIX_LRSC:
            case CMD_UPL_AUXB_MIX_LRSC:
                if (!skip(13)) return false;
                // volume then six addresses; [2..5] are read back.
                for (uint32_t slot = 2; slot < 6; ++slot) {
                    addAuxInput(wordAddress(operandBase + 1 + slot * 2), 1);
                }
                break;
            case CMD_COMPRESSOR:
                if (!skip(4)) return false;
                break;
            case CMD_OUTPUT:
            case CMD_OUTPUT_DPL2:
                if (!skip(OutputCarriesVolume(layout) ? 5 : 4)) return false;
                if (scan) ++scan->outputCommands;
                break;
            case CMD_WM_OUTPUT:
                if (!skip(8)) return false;
                break;
            case CMD_END:
                end = true;
                break;
            default:
                return false;
            }
        }
        return idx <= m_cmdListSize;
    }

    void ExecuteCommandList(AXCommandLayout layout, uint32_t cmdListSize) {
        uint32_t idx = 0;
        uint32_t oldPbAddr = 0;
        const bool newFilter = m_ucodeCrc != 0 ? UCodeUsesNewFilter(m_ucodeCrc) : layout != AXCommandLayout::Old;
        bool end = false;
        m_auxOutCount = 0;
        while (!end && idx < cmdListSize) {
            const uint16_t cmd = m_cmdList[idx++];
            uint16_t volume = 0;
            uint16_t frames = 0;
            uint32_t addr = 0;
            uint32_t addr2 = 0;
            const DecodedCommand decoded = DecodeCommand(cmd, layout);
            if (decoded.setsPbAddress) {
                oldPbAddr = ReadAddress(idx);
                continue;
            }

            switch (decoded.cmd) {
            case CMD_SETUP:
                addr = ReadAddress(idx);
                SetupProcessing(addr);
                break;
            case CMD_ADD_TO_LR:
            case CMD_SUB_TO_LR:
                addr = ReadAddress(idx);
                AddToLR(addr, decoded.cmd == CMD_SUB_TO_LR);
                break;
            case CMD_ADD_SUB_TO_LR:
                addr = ReadAddress(idx);
                AddSubToLR(addr);
                break;
            case CMD_PROCESS:
                if (UsesStashedPbAddress(layout)) {
                    ProcessPBList(oldPbAddr, newFilter, true);
                } else {
                    addr = ReadAddress(idx);
                    ProcessPBList(addr, newFilter, false);
                }
                break;
            case CMD_MIX_AUXA:
            case CMD_MIX_AUXB:
            case CMD_MIX_AUXC:
                volume = m_cmdList[idx++];
                addr = ReadAddress(idx);
                addr2 = ReadAddress(idx);
                MixAUXSamples(decoded.cmd - CMD_MIX_AUXA, addr, addr2, volume);
                break;
            case CMD_UPL_AUXA_MIX_LRSC:
            case CMD_UPL_AUXB_MIX_LRSC: {
                volume = m_cmdList[idx++];
                std::array<uint32_t, 6> addresses{};
                for (uint32_t& out : addresses) {
                    out = ReadAddress(idx);
                }
                UploadAUXMixLRSC(decoded.cmd == CMD_UPL_AUXB_MIX_LRSC ? 1 : 0, addresses.data(), volume);
                break;
            }
            case CMD_COMPRESSOR:
                volume = m_cmdList[idx++];
                frames = m_cmdList[idx++];
                addr = ReadAddress(idx);
                RunCompressor(volume, frames, addr);
                break;
            case CMD_OUTPUT:
            case CMD_OUTPUT_DPL2:
                volume = OutputCarriesVolume(layout) ? m_cmdList[idx++] : 0x8000u;
                addr = ReadAddress(idx);
                addr2 = ReadAddress(idx);
                OutputSamples(addr2, addr, volume, decoded.cmd == CMD_OUTPUT_DPL2);
                break;
            case CMD_WM_OUTPUT: {
                std::array<uint32_t, 4> addresses{};
                for (uint32_t& out : addresses) {
                    out = ReadAddress(idx);
                }
                OutputWMSamples(addresses.data());
                break;
            }
            case CMD_END:
                end = true;
                break;
            default:
                ReportUnknownCommand(cmd, idx - 1);
                end = true;
                break;
            }
        }
    }

    void ReportUnknownCommand(uint16_t cmd, uint32_t word) {
        if (m_loggedUnknownCommand.exchange(true, std::memory_order_relaxed)) {
            return;
        }
        RT_LOGF(RT_TAG_AUDIO,
                     "unknown AX command 0x%04X at word %u; abandoning the command list\n",
                     cmd, word);
        std::fflush(stderr);
    }

    uint32_t ReadAddress(uint32_t& idx) const {
        const uint16_t hi = m_cmdList[idx++];
        const uint16_t lo = m_cmdList[idx++];
        return Hilo(hi, lo);
    }

    // Head-of-frame pointer for every bus, in AxBus order. This is the only
    // place the 20 buses are enumerated.
    AXBuffers MixBuffers() {
        AXBuffers buffers{};
        for (size_t i = 0; i < kAxRegularBusCount; ++i) {
            buffers[i] = m_bus[i].data();
        }
        for (size_t i = 0; i < kAxWiimoteBusCount; ++i) {
            buffers[kAxRegularBusCount + i] = m_wmBus[i].data();
        }
        return buffers;
    }

    void SetupProcessing(uint32_t initAddr) {
        // A frame starts here: the music share of the main buses starts empty, and is kept at
        // all only while Music and Sound Effects differ from 100%.
        m_musicVolume = MusicAttenuation::MusicVolume();
        m_effectsVolume = MusicAttenuation::SoundEffectsVolume();
        m_splitMix = m_musicVolume != 1.0f || m_effectsVolume != 1.0f;
        if (m_splitMix) {
            m_musicL.fill(0);
            m_musicR.fill(0);
        }
        const AXBuffers buffers = MixBuffers();
        for (size_t i = 0; i < buffers.size(); ++i) {
            const uint32_t value = (MixRead16(initAddr + static_cast<uint32_t>(i * 6)) << 16) |
                                   MixRead16(initAddr + static_cast<uint32_t>(i * 6 + 2));
            const int16_t delta = static_cast<int16_t>(MixRead16(initAddr + static_cast<uint32_t>(i * 6 + 4)));
            const int count = (i < kAxRegularBusCount ? 32 : 6) * 3;
            if (value == 0) {
                std::fill(buffers[i], buffers[i] + count, 0);
            } else {
                const int32_t start = static_cast<int32_t>(value);
                for (int j = 0; j < count; ++j) {
                    buffers[i][j] = start + j * delta;
                }
            }
        }
    }

    void AddToLR(uint32_t addr, bool neg) {
        for (uint32_t i = 0; i < kAxSamplesPerFrame; ++i) {
            int32_t value = static_cast<int32_t>(MixRead32(addr + i * 4));
            if (neg) {
                value = -value;
            }
            m_bus[kBusMainL][i] += value;
            m_bus[kBusMainR][i] += value;
        }
    }

    void AddSubToLR(uint32_t addr) {
        for (uint32_t i = 0; i < kAxSamplesPerFrame; ++i) {
            m_bus[kBusMainL][i] += static_cast<int32_t>(MixRead32(addr + i * 4));
        }
        for (uint32_t i = 0; i < kAxSamplesPerFrame; ++i) {
            m_bus[kBusMainR][i] -= static_cast<int32_t>(MixRead32(addr + (kAxSamplesPerFrame + i) * 4));
        }
    }

    static AXMixControl ConvertMixerControl(uint32_t mixerControl) {
        uint32_t ret = 0;
        if (mixerControl & 0x00000001) ret |= MIX_MAIN_L;
        if (mixerControl & 0x00000002) ret |= MIX_MAIN_R;
        if (mixerControl & 0x00000004) ret |= MIX_MAIN_L | MIX_MAIN_R | MIX_MAIN_L_RAMP | MIX_MAIN_R_RAMP;
        if (mixerControl & 0x00000008) ret |= MIX_MAIN_S;
        if (mixerControl & 0x00000010) ret |= MIX_MAIN_S | MIX_MAIN_S_RAMP;
        if (mixerControl & 0x00010000) ret |= MIX_AUXA_L;
        if (mixerControl & 0x00020000) ret |= MIX_AUXA_R;
        if (mixerControl & 0x00040000) ret |= MIX_AUXA_L | MIX_AUXA_R | MIX_AUXA_L_RAMP | MIX_AUXA_R_RAMP;
        if (mixerControl & 0x00080000) ret |= MIX_AUXA_S;
        if (mixerControl & 0x00100000) ret |= MIX_AUXA_S | MIX_AUXA_S_RAMP;
        if (mixerControl & 0x00200000) ret |= MIX_AUXB_L;
        if (mixerControl & 0x00400000) ret |= MIX_AUXB_R;
        if (mixerControl & 0x00800000) ret |= MIX_AUXB_L | MIX_AUXB_R | MIX_AUXB_L_RAMP | MIX_AUXB_R_RAMP;
        if (mixerControl & 0x01000000) ret |= MIX_AUXB_S;
        if (mixerControl & 0x02000000) ret |= MIX_AUXB_S | MIX_AUXB_S_RAMP;
        if (mixerControl & 0x04000000) ret |= MIX_AUXC_L;
        if (mixerControl & 0x08000000) ret |= MIX_AUXC_R;
        if (mixerControl & 0x10000000) ret |= MIX_AUXC_L | MIX_AUXC_R | MIX_AUXC_L_RAMP | MIX_AUXC_R_RAMP;
        if (mixerControl & 0x20000000) ret |= MIX_AUXC_S;
        if (mixerControl & 0x40000000) ret |= MIX_AUXC_S | MIX_AUXC_S_RAMP;
        return static_cast<AXMixControl>(ret);
    }

    static void GenerateVolumeRamp(uint16_t* output, uint16_t from, uint16_t to, size_t count) {
        float current = static_cast<float>(from);
        const float delta = (static_cast<float>(to) - static_cast<float>(from)) / static_cast<float>(count);
        for (size_t i = 0; i < count; ++i) {
            current += delta;
            output[i] = static_cast<uint16_t>(current);
        }
    }

    static bool FastPBEnabled() {
        static const bool s_enabled = [] {
            const char* env = std::getenv("RE4_AX_FAST_PB");
            return env == nullptr || env[0] != '0';
        }();
        return s_enabled;
    }

    static bool AxBenchEnabled() {
        static const bool s_enabled = [] {
            const char* env = std::getenv("RE4_AX_BENCH");
            return env != nullptr && env[0] != '\0' && env[0] != '0';
        }();
        return s_enabled;
    }

    static bool AxVerifyEnabled() {
        static const bool s_enabled = [] {
            const char* env = std::getenv("RE4_AX_VERIFY");
            return env != nullptr && env[0] != '\0' && env[0] != '0';
        }();
        return s_enabled;
    }

    static std::FILE* AxHashFile() {
        static std::FILE* s_file = []() -> std::FILE* {
            const char* path = std::getenv("RE4_AX_HASH");
            return (path != nullptr && path[0] != '\0') ? std::fopen(path, "w") : nullptr;
        }();
        return s_file;
    }

    static uint64_t Fnv1a64(uint64_t h, const void* data, size_t bytes) {
        const auto* p = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < bytes; ++i) {
            h ^= p[i];
            h *= 1099511628211ull;
        }
        return h;
    }

    uint64_t HashMixBuses() const {
        uint64_t h = 14695981039346656037ull;
        for (size_t i = 0; i < kAxRegularBusCount; ++i) {
            h = Fnv1a64(h, m_bus[i].data(), m_bus[i].size() * sizeof(int));
        }
        for (size_t i = 0; i < kAxWiimoteBusCount; ++i) {
            h = Fnv1a64(h, m_wmBus[i].data(), m_wmBus[i].size() * sizeof(int));
        }
        if (m_splitMix) {
            h = Fnv1a64(h, m_musicL.data(), m_musicL.size() * sizeof(int));
            h = Fnv1a64(h, m_musicR.data(), m_musicR.size() * sizeof(int));
        }
        return h;
    }

    // One run of halfwords that is present in both the guest parameter block and
    // AXPBWii, possibly at different offsets because the guest layout omits a
    // field this struct carries.
    struct PBSegment {
        size_t guestOffset;
        size_t structOffset;
        size_t byteCount;
    };

    static size_t GuestBytesForLayout(PBLayout layout, const std::array<PBSegment, 3>& segments,
                                      size_t segCount) {
        (void)layout;
        if (segCount == 0) {
            return sizeof(AXPBWii);
        }
        const PBSegment& last = segments[segCount - 1];
        return last.guestOffset + last.byteCount;
    }

    static void ZeroSkippedPBFields(AXPBWii& pb, PBLayout layout) {
        constexpr size_t updatesBegin = offsetof(AXPBWii, updates);
        constexpr size_t gapBegin = offsetof(AXPBWii, hpf) + sizeof(PBHighPassFilter);
        constexpr size_t gapEnd = offsetof(AXPBWii, biquad) + sizeof(PBBiquadFilter);
        char* dst = reinterpret_cast<char*>(&pb);
        if (layout == PBLayout::SkipUpdatesOnly || layout == PBLayout::SkipUpdatesAndBiquadGap) {
            std::memset(dst + updatesBegin, 0, sizeof(PBUpdatesWii));
        }
        if (layout == PBLayout::SkipBiquadGapOnly || layout == PBLayout::SkipUpdatesAndBiquadGap) {
            std::memset(dst + gapBegin, 0, gapEnd - gapBegin);
        }
    }

    void ProcessPBListLegacy(uint32_t pbAddr, bool newFilter, bool oldAxLayout,
                             uint32_t* outTotalPbs = nullptr, uint32_t* outActivePbs = nullptr) {
        uint32_t guard = 0;
        uint32_t totalPbs = 0;
        uint32_t activePbs = 0;
        while (pbAddr && guard++ < 256) {
            AXPBWii pb{};
            ReadPB(pbAddr, pb);
            ++totalPbs;
            if (pb.running == 1) {
                ++activePbs;
            }
            AXBuffers buffers = MixBuffers();
            const AXMixControl control = ConvertMixerControl(Hilo(pb.mixer_control_hi, pb.mixer_control_lo));
            if (oldAxLayout && (pb.updates.num_updates[0] | pb.updates.num_updates[1] | pb.updates.num_updates[2]) != 0) {
                const auto updates = LoadPBUpdates(pb);
                for (uint32_t ms = 0; ms < 3; ++ms) {
                    ApplyPBUpdatesForMs(pb, updates, ms);
                    ProcessVoice(pb, buffers, 32, control, BaseCoefficients(), newFilter);
                    AdvanceBuffers(buffers, 32, 6);
                }
            } else {
                ProcessVoice(pb, buffers, kAxSamplesPerFrame, control, BaseCoefficients(), newFilter);
            }
            WritePB(pbAddr, pb);
            pbAddr = Hilo(pb.next_pb_hi, pb.next_pb_lo);
        }
        if (outTotalPbs) *outTotalPbs = totalPbs;
        if (outActivePbs) *outActivePbs = activePbs;
    }

    void ProcessPBListFast(uint32_t pbAddr, bool newFilter, bool oldAxLayout,
                           uint32_t* outTotalPbs = nullptr, uint32_t* outActivePbs = nullptr) {
        const AXBuffers baseBuffers = MixBuffers();
        const int16_t* const baseCoeffs = BaseCoefficients();
        PBLayout layout = m_pbLayout;
        std::array<PBSegment, 3> segments{};
        size_t segCount = 0;
        size_t pbGuestBytes = sizeof(AXPBWii);
        if (layout != PBLayout::Unknown) {
            segCount = PBSegmentsForLayout(layout, segments);
            pbGuestBytes = GuestBytesForLayout(layout, segments, segCount);
        }

        uint32_t guard = 0;
        uint32_t totalPbs = 0;
        uint32_t activePbs = 0;
        while (pbAddr && guard++ < 256) {
            ++totalPbs;
            if (layout != PBLayout::Unknown) {
                if (uint8_t* guestPb = MixResolveRange(pbAddr, pbGuestBytes)) {
                    const uint16_t running = BigEndian::Read16(guestPb + offsetof(AXPBWii, running));
                    if (running != 1) {
                        bool hasUpdates = false;
                        if (oldAxLayout && layout == PBLayout::SkipBiquadGapOnly) {
                            const uint8_t* upd = guestPb + offsetof(AXPBWii, updates);
                            hasUpdates = (upd[0] | upd[1] | upd[2] | upd[3] | upd[4] | upd[5]) != 0;
                        }
                        if (!hasUpdates) {
                            const uint16_t nextHi = BigEndian::Read16(guestPb);
                            const uint16_t nextLo = BigEndian::Read16(guestPb + 2);
                            pbAddr = Hilo(nextHi, nextLo);
                            continue;
                        }
                    }

                    AXPBWii pb;
                    ZeroSkippedPBFields(pb, layout);
                    char* dst = reinterpret_cast<char*>(&pb);
                    for (size_t s = 0; s < segCount; ++s) {
                        AxMixKernels::SwapBytes16Bulk(dst + segments[s].structOffset,
                                                      guestPb + segments[s].guestOffset,
                                                      segments[s].byteCount);
                    }
                    if (pb.running == 1) {
                        ++activePbs;
                    }
                    const AXMixControl control =
                        ConvertMixerControl(Hilo(pb.mixer_control_hi, pb.mixer_control_lo));
                    if (oldAxLayout &&
                        (pb.updates.num_updates[0] | pb.updates.num_updates[1] | pb.updates.num_updates[2]) != 0) {
                        AXBuffers buffers = baseBuffers;
                        const auto updates = LoadPBUpdates(pb);
                        for (uint32_t ms = 0; ms < 3; ++ms) {
                            ApplyPBUpdatesForMs(pb, updates, ms);
                            ProcessVoiceFast(pb, buffers, 32, control, baseCoeffs, newFilter);
                            AdvanceBuffers(buffers, 32, 6);
                        }
                    } else {
                        ProcessVoiceFast(pb, baseBuffers, kAxSamplesPerFrame, control, baseCoeffs, newFilter);
                    }
                    const char* src = reinterpret_cast<const char*>(&pb);
                    for (size_t s = 0; s < segCount; ++s) {
                        AxMixKernels::SwapBytes16Bulk(guestPb + segments[s].guestOffset,
                                                      src + segments[s].structOffset,
                                                      segments[s].byteCount);
                    }
                    pbAddr = Hilo(pb.next_pb_hi, pb.next_pb_lo);
                    continue;
                }
            }

            AXPBWii pb{};
            ReadPB(pbAddr, pb);
            if (m_pbLayout != layout) {
                layout = m_pbLayout;
                if (layout != PBLayout::Unknown) {
                    segCount = PBSegmentsForLayout(layout, segments);
                    pbGuestBytes = GuestBytesForLayout(layout, segments, segCount);
                }
            }
            if (pb.running == 1) {
                ++activePbs;
            }
            const AXMixControl control = ConvertMixerControl(Hilo(pb.mixer_control_hi, pb.mixer_control_lo));
            if (oldAxLayout && (pb.updates.num_updates[0] | pb.updates.num_updates[1] | pb.updates.num_updates[2]) != 0) {
                AXBuffers buffers = baseBuffers;
                const auto updates = LoadPBUpdates(pb);
                for (uint32_t ms = 0; ms < 3; ++ms) {
                    ApplyPBUpdatesForMs(pb, updates, ms);
                    ProcessVoiceFast(pb, buffers, 32, control, baseCoeffs, newFilter);
                    AdvanceBuffers(buffers, 32, 6);
                }
            } else {
                ProcessVoiceFast(pb, baseBuffers, kAxSamplesPerFrame, control, baseCoeffs, newFilter);
            }
            WritePB(pbAddr, pb);
            pbAddr = Hilo(pb.next_pb_hi, pb.next_pb_lo);
        }
        if (outTotalPbs) *outTotalPbs = totalPbs;
        if (outActivePbs) *outActivePbs = activePbs;
    }

    void ProcessPBListVerify(uint32_t pbAddr, bool newFilter, bool oldAxLayout) {
        struct SavedPb {
            uint8_t* host;
            std::array<uint8_t, sizeof(AXPBWii)> bytes;
            size_t size;
        };
        const PBLayout savedLayout = m_pbLayout;
        std::array<PBSegment, 3> segments{};
        size_t pbGuestBytes = sizeof(AXPBWii);
        if (savedLayout != PBLayout::Unknown) {
            const size_t segCount = PBSegmentsForLayout(savedLayout, segments);
            pbGuestBytes = GuestBytesForLayout(savedLayout, segments, segCount);
        }
        std::vector<SavedPb> savedPbs;
        if (savedLayout != PBLayout::Unknown) {
            uint32_t addr = pbAddr;
            uint32_t guard = 0;
            while (addr && guard++ < 256) {
                uint8_t* host = MixResolveRange(addr, pbGuestBytes);
                if (!host) {
                    break;
                }
                SavedPb entry{host, {}, pbGuestBytes};
                std::memcpy(entry.bytes.data(), host, pbGuestBytes);
                savedPbs.push_back(entry);
                const uint16_t nextHi = BigEndian::Read16(host);
                const uint16_t nextLo = BigEndian::Read16(host + 2);
                addr = Hilo(nextHi, nextLo);
            }
        }
        const auto savedBus = m_bus;
        const auto savedWmBus = m_wmBus;
        const auto savedMusicL = m_musicL;
        const auto savedMusicR = m_musicR;

        ProcessPBListLegacy(pbAddr, newFilter, oldAxLayout);
        const uint64_t legacyBusHash = HashMixBuses();
        uint64_t legacyPbHash = 14695981039346656037ull;
        for (const auto& entry : savedPbs) {
            legacyPbHash = Fnv1a64(legacyPbHash, entry.host, entry.size);
        }

        // Restore pre-call state and re-run through ProcessPBListFast.
        m_pbLayout = savedLayout;
        m_bus = savedBus;
        m_wmBus = savedWmBus;
        m_musicL = savedMusicL;
        m_musicR = savedMusicR;
        for (const auto& entry : savedPbs) {
            std::memcpy(entry.host, entry.bytes.data(), entry.size);
        }

        ProcessPBListFast(pbAddr, newFilter, oldAxLayout);
        const uint64_t fastBusHash = HashMixBuses();
        uint64_t fastPbHash = 14695981039346656037ull;
        for (const auto& entry : savedPbs) {
            fastPbHash = Fnv1a64(fastPbHash, entry.host, entry.size);
        }

        static uint64_t s_verifyFrames = 0;
        static uint64_t s_verifyMismatches = 0;
        ++s_verifyFrames;
        if (legacyBusHash != fastBusHash || legacyPbHash != fastPbHash) {
            ++s_verifyMismatches;
            if (s_verifyMismatches <= 8) {
                RT_LOGF(RT_TAG_AUDIO,
                        "ax verify MISMATCH frame=%llu bus=%016llx/%016llx pb=%016llx/%016llx\n",
                        static_cast<unsigned long long>(s_verifyFrames),
                        static_cast<unsigned long long>(legacyBusHash),
                        static_cast<unsigned long long>(fastBusHash),
                        static_cast<unsigned long long>(legacyPbHash),
                        static_cast<unsigned long long>(fastPbHash));
                std::fflush(stderr);
            }
        }
        if (s_verifyFrames % 1000 == 0) {
            RT_LOGF(RT_TAG_AUDIO, "ax verify: frames=%llu mismatches=%llu\n",
                    static_cast<unsigned long long>(s_verifyFrames),
                    static_cast<unsigned long long>(s_verifyMismatches));
            std::fflush(stderr);
        }
    }

    void ProcessPBList(uint32_t pbAddr, bool newFilter, bool oldAxLayout) {
        if (AxVerifyEnabled()) {
            ProcessPBListVerify(pbAddr, newFilter, oldAxLayout);
        } else if (AxBenchEnabled()) {
            uint32_t totalPbs = 0;
            uint32_t activePbs = 0;
            const bool fast = FastPBEnabled();
            const auto t0 = std::chrono::steady_clock::now();
            if (fast) {
                ProcessPBListFast(pbAddr, newFilter, oldAxLayout, &totalPbs, &activePbs);
            } else {
                ProcessPBListLegacy(pbAddr, newFilter, oldAxLayout, &totalPbs, &activePbs);
            }
            const auto dt = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - t0)
                    .count());
            static uint64_t s_calls = 0;
            static uint64_t s_nanos = 0;
            static uint64_t s_totalPbs = 0;
            static uint64_t s_activePbs = 0;
            ++s_calls;
            s_nanos += dt;
            s_totalPbs += totalPbs;
            s_activePbs += activePbs;
            if (s_calls % 1000 == 0) {
                RT_LOGF(RT_TAG_AUDIO,
                        "ax bench: calls=%llu avg_ns=%.1f total_ms=%.2f active_pbs=%llu/%llu fast_pb=%d\n",
                        static_cast<unsigned long long>(s_calls),
                        static_cast<double>(s_nanos) / static_cast<double>(s_calls),
                        static_cast<double>(s_nanos) / 1e6,
                        static_cast<unsigned long long>(s_activePbs),
                        static_cast<unsigned long long>(s_totalPbs),
                        fast ? 1 : 0);
                std::fflush(stderr);
            }
        } else if (FastPBEnabled()) {
            ProcessPBListFast(pbAddr, newFilter, oldAxLayout);
        } else {
            ProcessPBListLegacy(pbAddr, newFilter, oldAxLayout);
        }

        if (std::FILE* hf = AxHashFile()) {
            static uint64_t s_pbFrame = 0;
            const uint64_t h = HashMixBuses();
            std::fprintf(hf, "pb %llu %016llx\n",
                         static_cast<unsigned long long>(s_pbFrame++),
                         static_cast<unsigned long long>(h));
            if ((s_pbFrame & 255u) == 0u) {
                std::fflush(hf);
            }
        }
    }

    // Four consecutive 0x200-halfword polyphase banks; only the voice resample selects a
    // bank (VoiceCoefficients). Wiimote downsample always uses bank 0 at its fixed ratio.
    const int16_t* BaseCoefficients() const {
        return m_hasCoeffs ? m_coeffs.data() : nullptr;
    }

    // Mirrors GetInputSamples' coeffs += pb.coef_select * 0x200, but bounds-checked since
    // coef_select is a guest halfword; a corrupt PB degrades to linear interpolation instead
    // of an out-of-bounds read.
    static const int16_t* VoiceCoefficients(const int16_t* base, uint16_t coefSelect) {
        if (base == nullptr) {
            return nullptr;
        }
        const uint32_t offset = static_cast<uint32_t>(coefSelect) * 0x200u;
        if (offset + 0x200u > kResamplingCoefficientCount) {
            return nullptr;
        }
        return base + offset;
    }

    void LoadResamplingCoefficients() {
        if (m_triedLoadCoeffs) {
            return;
        }
        m_triedLoadCoeffs = true;

        const auto path = FindDspCoefficientRom();
        std::ifstream stream(path, std::ios::binary | std::ios::ate);
        if (!stream || stream.tellg() != static_cast<std::streamoff>(m_coeffs.size() * 2)) {
            throw std::runtime_error("Bundled Wii DSP coefficient ROM has an invalid size: " +
                                     RuntimeConfigFile::PathToUtf8(path));
        }
        stream.seekg(0);
        std::array<uint8_t, kResamplingCoefficientCount * 2> bytes{};
        if (!stream.read(reinterpret_cast<char*>(bytes.data()), bytes.size())) {
            throw std::runtime_error("Failed to read bundled Wii DSP coefficient ROM: " +
                                     RuntimeConfigFile::PathToUtf8(path));
        }
        for (size_t i = 0; i < m_coeffs.size(); ++i) {
            const uint16_t word = static_cast<uint16_t>(bytes[i * 2]) << 8 |
                                  static_cast<uint16_t>(bytes[i * 2 + 1]);
            m_coeffs[i] = static_cast<int16_t>(word);
        }
        m_hasCoeffs = true;
    }

    static std::array<PBUpdate, 32> LoadPBUpdates(const AXPBWii& pb) {
        std::array<PBUpdate, 32> updates{};
        const uint32_t addr = Hilo(pb.updates.data_hi, pb.updates.data_lo);
        if (addr == 0) {
            return updates;
        }
        for (size_t i = 0; i < updates.size(); ++i) {
            updates[i].pb_offset = MixRead16(addr + static_cast<uint32_t>(i * sizeof(PBUpdate)));
            updates[i].new_value = MixRead16(addr + static_cast<uint32_t>(i * sizeof(PBUpdate) + sizeof(uint16_t)));
        }
        return updates;
    }

    void ApplyPBUpdatesForMs(AXPBWii& pb, const std::array<PBUpdate, 32>& updates, uint32_t ms) {
        uint32_t start = 0;
        for (uint32_t i = 0; i < ms; ++i) {
            start += pb.updates.num_updates[i];
        }
        const uint32_t count = pb.updates.num_updates[ms];
        uint16_t* words = reinterpret_cast<uint16_t*>(&pb);
        constexpr uint32_t wordCount = sizeof(AXPBWii) / sizeof(uint16_t);
        for (uint32_t i = start; i < start + count && i < updates.size(); ++i) {
            if (updates[i].pb_offset >= wordCount) {
                continue;
            }
            words[updates[i].pb_offset] = updates[i].new_value;
        }
    }

    static void AdvanceBuffers(AXBuffers& buffers, uint32_t regular, uint32_t wiimote) {
        for (size_t i = 0; i < kAxRegularBusCount; ++i) {
            buffers[i] += regular;
        }
        for (size_t i = kAxRegularBusCount; i < buffers.size(); ++i) {
            buffers[i] += wiimote;
        }
    }

    // Both directions take their offsets in the same order - guest side first,
    // then host side - so a mirrored read/write pair reads the same way round.
    static void CopyGuestToStruct(uint32_t addr, size_t guestOffset, char* dst, size_t structOffset,
                                  size_t byteCount) {
        if (const uint8_t* guest =
                MixResolveRange(addr + static_cast<uint32_t>(guestOffset), byteCount)) {
            for (size_t i = 0; i < byteCount; i += sizeof(uint16_t)) {
                uint16_t value = 0;
                std::memcpy(&value, guest + i, sizeof(value));
                *reinterpret_cast<uint16_t*>(dst + structOffset + i) = MemoryInline::ByteSwap16(value);
            }
            return;
        }
        for (size_t i = 0; i < byteCount; i += sizeof(uint16_t)) {
            *reinterpret_cast<uint16_t*>(dst + structOffset + i) =
                MixRead16(addr + static_cast<uint32_t>(guestOffset + i));
        }
    }

    static void CopyStructToGuest(uint32_t addr, size_t guestOffset, const char* src, size_t structOffset,
                                  size_t byteCount) {
        if (uint8_t* guest =
                MixResolveRange(addr + static_cast<uint32_t>(guestOffset), byteCount)) {
            for (size_t i = 0; i < byteCount; i += sizeof(uint16_t)) {
                BigEndian::Write16(
                    guest + i, *reinterpret_cast<const uint16_t*>(src + structOffset + i));
            }
            return;
        }
        for (size_t i = 0; i < byteCount; i += sizeof(uint16_t)) {
            MixWrite16(addr + static_cast<uint32_t>(guestOffset + i),
                       *reinterpret_cast<const uint16_t*>(src + structOffset + i));
        }
    }

    // The segmentation is a property of the ucode's PB layout, not of the
    // direction of travel, so reads and writes share this one table. Returns the
    // number of segments written into `out`.
    static size_t PBSegmentsForLayout(PBLayout layout, std::array<PBSegment, 3>& out) {
        constexpr size_t pbBytes = sizeof(AXPBWii);
        constexpr size_t updatesBegin = offsetof(AXPBWii, updates);
        constexpr size_t updatesEnd = offsetof(AXPBWii, updates) + sizeof(PBUpdatesWii);
        constexpr size_t gapBegin = offsetof(AXPBWii, hpf) + sizeof(PBHighPassFilter);
        constexpr size_t gapEnd = offsetof(AXPBWii, biquad) + sizeof(PBBiquadFilter);

        switch (layout) {
        case PBLayout::SkipBiquadGapOnly:
            out[0] = {0, 0, gapBegin};
            out[1] = {gapBegin, gapEnd, pbBytes - gapEnd};
            return 2;
        case PBLayout::SkipUpdatesAndBiquadGap:
            out[0] = {0, 0, updatesBegin};
            out[1] = {updatesBegin, updatesEnd, gapBegin - updatesEnd};
            out[2] = {gapBegin, gapEnd, pbBytes - gapEnd};
            return 3;
        case PBLayout::SkipUpdatesOnly:
        case PBLayout::Unknown:
        default:
            // Unknown means detection has not settled yet. ReadPB deliberately
            // falls back to the SkipUpdatesOnly shape so it has something to
            // score candidates against; WritePBWithLayout refuses instead,
            // because guessing a segmentation on the way back out would corrupt
            // the guest's parameter block.
            out[0] = {0, 0, updatesBegin};
            out[1] = {updatesBegin, updatesEnd, pbBytes - updatesEnd};
            return 2;
        }
    }

    static void ReadPBWithLayout(uint32_t addr, AXPBWii& pb, PBLayout layout) {
        std::memset(&pb, 0, sizeof(pb));
        char* dst = reinterpret_cast<char*>(&pb);
        std::array<PBSegment, 3> segments{};
        const size_t count = PBSegmentsForLayout(layout, segments);
        for (size_t i = 0; i < count; ++i) {
            CopyGuestToStruct(addr, segments[i].guestOffset, dst, segments[i].structOffset,
                              segments[i].byteCount);
        }
    }

    static void WritePBWithLayout(uint32_t addr, const AXPBWii& pb, PBLayout layout) {
        if (layout == PBLayout::Unknown) {
            // See PBSegmentsForLayout: no segmentation is known to be correct,
            // so nothing is written back. WritePB refuses earlier for the same
            // reason; this is the guard that makes it safe on its own.
            return;
        }
        const char* src = reinterpret_cast<const char*>(&pb);
        std::array<PBSegment, 3> segments{};
        const size_t count = PBSegmentsForLayout(layout, segments);
        for (size_t i = 0; i < count; ++i) {
            CopyStructToGuest(addr, segments[i].guestOffset, src, segments[i].structOffset,
                              segments[i].byteCount);
        }
    }

    static bool LooksLikeMainRamPointer(uint32_t addr) {
        return addr == 0 || MixContains(addr, sizeof(uint16_t) * 8);
    }

    static bool LooksLikeAxSampleFormat(uint16_t format) {
        return format == 0 || format == 0x19 || format == 0x0a;
    }

    static int ScorePBLayout(uint32_t addr, const AXPBWii& pb) {
        int score = 0;
        const uint32_t next = Hilo(pb.next_pb_hi, pb.next_pb_lo);
        const uint32_t self = Hilo(pb.this_pb_hi, pb.this_pb_lo);
        const uint32_t ratio = Hilo(pb.src.ratio_hi, pb.src.ratio_lo);
        const uint32_t loop = Hilo(pb.audio_addr.loop_addr_hi, pb.audio_addr.loop_addr_lo);
        const uint32_t end = Hilo(pb.audio_addr.end_addr_hi, pb.audio_addr.end_addr_lo);
        const uint32_t current = Hilo(pb.audio_addr.cur_addr_hi, pb.audio_addr.cur_addr_lo);

        score += LooksLikeMainRamPointer(next) ? 8 : -16;
        score += self == addr ? 12 : (LooksLikeMainRamPointer(self) ? 2 : -8);
        score += pb.running <= 1 ? 8 : -16;
        score += pb.running == 1 ? 16 : 0;
        score += pb.is_stream <= 1 ? 3 : -4;
        score += pb.src_type <= 2 ? 8 : -10;
        score += LooksLikeAxSampleFormat(pb.audio_addr.sample_format) ? 14 : -12;
        score += ratio > 0 && ratio <= 0x00040000u ? 12 : (pb.running == 1 ? -12 : 0);
        score += (loop & 0xfc000000u) == 0 ? 5 : -5;
        score += (end & 0xfc000000u) == 0 ? 5 : -5;
        score += (current & 0xc0000000u) == 0 || (current & 0xc0000000u) == 0x80000000u ? 5 : -5;
        score += end >= loop ? 4 : -4;
        return score;
    }

    PBLayout DetectPBLayout(uint32_t addr) {
        struct Candidate {
            PBLayout layout;
            AXPBWii pb;
            int score;
        };
        std::array<Candidate, 3> candidates{{
            {PBLayout::SkipUpdatesOnly, {}, 0},
            {PBLayout::SkipUpdatesAndBiquadGap, {}, 0},
            {PBLayout::SkipBiquadGapOnly, {}, 0},
        }};
        Candidate* best = nullptr;
        for (Candidate& candidate : candidates) {
            ReadPBWithLayout(addr, candidate.pb, candidate.layout);
            candidate.score = ScorePBLayout(addr, candidate.pb);
            if (candidate.pb.running == 1 && (!best || candidate.score > best->score)) {
                best = &candidate;
            }
        }
        if (!best || best->score < 40) {
            return PBLayout::Unknown;
        }
        return best->layout;
    }

    void ReadPB(uint32_t addr, AXPBWii& pb) {
        PBLayout layout = m_pbLayout;
        if (layout == PBLayout::Unknown) {
            layout = DetectPBLayout(addr);
            if (layout != PBLayout::Unknown) {
                m_pbLayout = layout;
            } else {
                layout = PBLayout::SkipUpdatesOnly;
            }
        }
        ReadPBWithLayout(addr, pb, layout);
    }

    void ConfigureFromTaskLocked(uint32_t taskPtr) {
        if (taskPtr == 0) {
            return;
        }

        const uint32_t iramAddr = ReadGuestU32OrZero(taskPtr + 0x0cu);
        const uint32_t iramLength = ReadGuestU32OrZero(taskPtr + 0x10u);
        const uint32_t crc = HashEctorGuest(iramAddr, iramLength);
        if (crc == 0) {
            return;
        }

        m_ucodeCrc = crc;
        const PBLayout derivedPBLayout = PBLayoutForUCode(crc);
        if (derivedPBLayout != PBLayout::Unknown) {
            m_pbLayout = derivedPBLayout;
        }
        m_commandLayout = CommandLayoutForUCode(crc);
    }

    // PB write-back goes straight into guest memory even from the worker, deliberately:
    // the CPU's only PB chain access is __AXServiceVPB, reached from __AXSyncPBs before
    // the mail that starts a mix (and after the previous mix was joined), so guest and mix
    // never touch a PB concurrently. Shadowing it would only risk a stale-snapshot clobber.
    void WritePB(uint32_t addr, const AXPBWii& pb) const {
        if (m_pbLayout == PBLayout::Unknown) {
            return;
        }
        WritePBWithLayout(addr, pb, m_pbLayout);
    }

    void RunCompressor(uint16_t threshold, uint16_t releaseFrames, uint32_t tableAddr) {
        bool triggered = false;
        for (uint32_t i = 0; i < kAxSamplesPerFrame; ++i) {
            const int64_t left = m_bus[kBusMainL][i];
            const int64_t right = m_bus[kBusMainR][i];
            if ((left < 0 ? -left : left) > threshold || (right < 0 ? -right : right) > threshold) {
                triggered = true;
                break;
            }
        }

        constexpr uint32_t kAttackEntryCount = 11;
        const uint32_t frameByteSize = kAxSamplesPerFrame * sizeof(uint16_t);
        uint32_t tableOffset = 0;
        if (triggered) {
            tableOffset = m_compressorPos * frameByteSize;
            m_compressorPos = releaseFrames;
        } else if (m_compressorPos != 0) {
            --m_compressorPos;
            tableOffset = (kAttackEntryCount + m_compressorPos) * frameByteSize;
        } else {
            return;
        }

        for (uint32_t i = 0; i < kAxSamplesPerFrame; ++i) {
            const uint16_t coef = MixRead16(tableAddr + tableOffset + i * sizeof(uint16_t));
            m_bus[kBusMainL][i] =
                static_cast<int>((static_cast<int64_t>(m_bus[kBusMainL][i]) * coef) >> 15);
            m_bus[kBusMainR][i] =
                static_cast<int>((static_cast<int64_t>(m_bus[kBusMainR][i]) * coef) >> 15);
            if (m_splitMix) {
                m_musicL[i] = static_cast<int>((static_cast<int64_t>(m_musicL[i]) * coef) >> 15);
                m_musicR[i] = static_cast<int>((static_cast<int64_t>(m_musicR[i]) * coef) >> 15);
            }
        }
    }

    // RE4_LOG_VOICES=1: each new kind of voice (sample format, resampler, filters), up to 96 kinds.
    static void LogVoiceKind(const AXPBWii& pb) {
        static const bool enabled = [] {
            const char* value = std::getenv("RE4_LOG_VOICES");
            return value && *value && *value != '0';
        }();
        if (!enabled) {
            return;
        }
        static std::mutex mutex;
        static std::vector<uint64_t> seen;
        const uint32_t ratio = Hilo(pb.src.ratio_hi, pb.src.ratio_lo);
        const uint64_t key = static_cast<uint64_t>(pb.audio_addr.sample_format) |
                             static_cast<uint64_t>(pb.src_type & 0xf) << 8 |
                             static_cast<uint64_t>(pb.coef_select & 0xf) << 12 |
                             static_cast<uint64_t>(pb.lpf.on & 1) << 16 |
                             static_cast<uint64_t>(pb.biquad.on & 1) << 17 |
                             static_cast<uint64_t>(pb.audio_addr.looping & 1) << 18 |
                             static_cast<uint64_t>(pb.is_stream & 1) << 19 |
                             static_cast<uint64_t>(ratio) << 24;
        std::lock_guard<std::mutex> lock(mutex);
        if (seen.size() >= 96 || std::find(seen.begin(), seen.end(), key) != seen.end()) {
            return;
        }
        seen.push_back(key);
        RT_LOGF(RT_TAG_AUDIO,
                "voice kind: format %#x src_type %u ratio %#x (%.0f Hz) coef_select %u lpf %u (a0 %#x b0 %d) "
                "biquad %u looping %u stream %u gain %#x\n",
                pb.audio_addr.sample_format, pb.src_type, ratio, ratio * 32000.0 / 65536.0, pb.coef_select,
                pb.lpf.on, pb.lpf.a0, pb.lpf.b0, pb.biquad.on, pb.audio_addr.looping, pb.is_stream,
                static_cast<uint16_t>(pb.adpcm.gain));
    }

    void ProcessVoice(AXPBWii& pb, const AXBuffers& buffers, uint32_t count, AXMixControl control,
                      const int16_t* coeffs, bool newFilter) {
        if (pb.running != 1) {
            return;
        }
        LogVoiceKind(pb);
        Accelerator accel;
        accel.Setup(&pb);
        std::array<int16_t, kAxSamplesPerFrame> samples{};
        // RE4_VOICE_DUMP=prefix: the first PCM16 voice's source samples (prefix.src) and its
        // resampled output (prefix.out), little-endian mono.
        static std::FILE* s_src = nullptr;
        static std::FILE* s_out = nullptr;
        static uint32_t s_loop = 0;
        static const char* s_prefix = std::getenv("RE4_VOICE_DUMP");
        const uint32_t loop = Hilo(pb.audio_addr.loop_addr_hi, pb.audio_addr.loop_addr_lo);
        // Latched by the near-Nyquist detector below on the first voice it flags, or, with
        // RE4_VOICE_DUMP_RATIO=hex, on the first voice resampled at that ratio.
        static const uint32_t s_ratio = [] {
            const char* value = std::getenv("RE4_VOICE_DUMP_RATIO");
            return value && *value ? static_cast<uint32_t>(std::strtoul(value, nullptr, 16)) : 0u;
        }();
        if (s_loop == 0 && s_ratio != 0 && s_prefix && *s_prefix &&
            Hilo(pb.src.ratio_hi, pb.src.ratio_lo) == s_ratio) {
            s_loop = loop;
            RT_LOGF(RT_TAG_AUDIO, "voice dump: ratio %#x format %#x loop %#x end %#x looping %u\n", s_ratio,
                    pb.audio_addr.sample_format, loop, Hilo(pb.audio_addr.end_addr_hi, pb.audio_addr.end_addr_lo),
                    pb.audio_addr.looping);
        }
        const bool dump = s_loop != 0 && s_loop == loop;
        if (dump) {
            if (!s_src) {
                s_src = std::fopen((std::string(s_prefix) + ".src").c_str(), "wb");
                s_out = std::fopen((std::string(s_prefix) + ".out").c_str(), "wb");
            }
            std::array<int16_t, 256> src{};
            uint32_t srcCount = 0;
            pb.src.cur_addr_frac = static_cast<uint16_t>(ResampleAudio(
                [&](uint32_t) {
                    const int16_t v = accel.ReadSample();
                    if (srcCount < src.size()) src[srcCount++] = v;
                    return v;
                },
                samples.data(), count, pb.src.last_samples, pb.src.cur_addr_frac,
                Hilo(pb.src.ratio_hi, pb.src.ratio_lo), pb.src_type, VoiceCoefficients(coeffs, pb.coef_select)));
            if (s_src) std::fwrite(src.data(), 2, srcCount, s_src);
            if (s_out) std::fwrite(samples.data(), 2, count, s_out);
        } else {
            Resample(accel, pb, samples.data(), count, coeffs);
        }
        static const bool s_stats = std::getenv("RE4_LOG_FPS") != nullptr;
        if ((s_prefix && *s_prefix) || s_stats) {
            // Near-Nyquist detector: first-difference energy against signal energy (about 4x for a
            // signal at 16 kHz, well under 1 for normal audio). A loud voice above 2.5 is noise, as
            // the CRI AHX voices were while the translator mangled their DCT.
            double e = 0.0, d = 0.0;
            for (uint32_t i = 1; i < count; ++i) {
                e += static_cast<double>(samples[i]) * samples[i];
                const double diff = static_cast<double>(samples[i]) - samples[i - 1];
                d += diff * diff;
            }
            const bool noisy = e > count * 2000.0 * 2000.0 && d > 2.5 * e;
            if (noisy) {
                g_noisyVoiceFrames.fetch_add(1, std::memory_order_relaxed);
                g_noisyVoiceKind.store(static_cast<uint64_t>(pb.audio_addr.sample_format) << 48 |
                                           static_cast<uint64_t>(Hilo(pb.src.ratio_hi, pb.src.ratio_lo)) << 16 |
                                           static_cast<uint64_t>(std::min(std::sqrt(e / count), 65535.0)),
                                       std::memory_order_relaxed);
            }
            static int s_reports = 0;
            const bool dumping = s_prefix && *s_prefix;
            if (e > count * 300.0 * 300.0 && d > 2.0 * e && (dumping ? s_reports < 60 : noisy && s_reports < 8)) {
                ++s_reports;
                if (dumping && s_loop == 0 && s_ratio == 0) {
                    s_loop = loop;
                }
                RT_LOGF(RT_TAG_AUDIO,
                        "nyquist voice: diff/energy %.2f rms %.0f format %#x src_type %u ratio %#x pred_scale %#x "
                        "loop %#x end %#x cur %#x coefs %d %d gain %#x looping %u\n",
                        d / e, std::sqrt(e / count), pb.audio_addr.sample_format, pb.src_type,
                        Hilo(pb.src.ratio_hi, pb.src.ratio_lo), pb.adpcm.pred_scale, loop,
                        Hilo(pb.audio_addr.end_addr_hi, pb.audio_addr.end_addr_lo),
                        Hilo(pb.audio_addr.cur_addr_hi, pb.audio_addr.cur_addr_lo), pb.adpcm.coefs[0],
                        pb.adpcm.coefs[1], static_cast<uint16_t>(pb.adpcm.gain), pb.audio_addr.looping);
            }
        }
        // Same wrapping 16-bit ramp as MixAdd, minus the accumulate. The two's
        // complement wrap of the int16 envelope is bit-identical to the uint16
        // wrap the kernel performs, so the value stored back is unchanged.
        pb.vol_env.cur_volume = static_cast<int16_t>(AxMixKernels::ScaleRamp(
            samples.data(), count, static_cast<uint16_t>(pb.vol_env.cur_volume),
            static_cast<uint16_t>(pb.vol_env.cur_volume_delta)));
        if (pb.lpf.on) {
            LowPassFilter(samples.data(), count, pb.lpf);
        }
        if (newFilter && pb.biquad.on) {
            BiquadFilter(samples.data(), count, pb.biquad);
        }

        auto mix = [&](uint32_t bit, uint32_t rampBit, int* out, VolumeData& vd, int16_t& dpop) {
            if ((control & bit) == 0) {
                return;
            }
            MixAdd(out, samples.data(), count, vd, dpop, (control & rampBit) != 0);
        };
        // A music voice (a stream: the earlier port's music is all streamed) mixes its main left and right
        // into a zeroed block first, then adds that to the bus and to the music share. MixAdd adds
        // each clamped sample to what is there, so the bus ends up exactly as without the split.
        auto mixMain = [&](uint32_t bit, uint32_t rampBit, int* out, int* music, VolumeData& vd, int16_t& dpop) {
            if (!m_splitMix || pb.is_stream != 1 || (control & bit) == 0) {
                mix(bit, rampBit, out, vd, dpop);
                return;
            }
            std::array<int, kAxSamplesPerFrame> voice{};
            MixAdd(voice.data(), samples.data(), count, vd, dpop, (control & rampBit) != 0);
            for (uint32_t i = 0; i < count; ++i) {
                out[i] += voice[i];
                music[i] += voice[i];
            }
        };
        const size_t busOffset = static_cast<size_t>(buffers[kBusMainL] - m_bus[kBusMainL].data());
        mixMain(MIX_MAIN_L, MIX_MAIN_L_RAMP, buffers[kBusMainL], m_musicL.data() + busOffset, pb.mixer.main_left,
                pb.dpop.main_left);
        mixMain(MIX_MAIN_R, MIX_MAIN_R_RAMP, buffers[kBusMainR], m_musicR.data() + busOffset, pb.mixer.main_right,
                pb.dpop.main_right);
        mix(MIX_MAIN_S, MIX_MAIN_S_RAMP, buffers[kBusMainS], pb.mixer.main_surround, pb.dpop.main_surround);
        mix(MIX_AUXA_L, MIX_AUXA_L_RAMP, buffers[kBusAuxAL], pb.mixer.auxA_left, pb.dpop.auxA_left);
        mix(MIX_AUXA_R, MIX_AUXA_R_RAMP, buffers[kBusAuxAR], pb.mixer.auxA_right, pb.dpop.auxA_right);
        mix(MIX_AUXA_S, MIX_AUXA_S_RAMP, buffers[kBusAuxAS], pb.mixer.auxA_surround, pb.dpop.auxA_surround);
        mix(MIX_AUXB_L, MIX_AUXB_L_RAMP, buffers[kBusAuxBL], pb.mixer.auxB_left, pb.dpop.auxB_left);
        mix(MIX_AUXB_R, MIX_AUXB_R_RAMP, buffers[kBusAuxBR], pb.mixer.auxB_right, pb.dpop.auxB_right);
        mix(MIX_AUXB_S, MIX_AUXB_S_RAMP, buffers[kBusAuxBS], pb.mixer.auxB_surround, pb.dpop.auxB_surround);
        mix(MIX_AUXC_L, MIX_AUXC_L_RAMP, buffers[kBusAuxCL], pb.mixer.auxC_left, pb.dpop.auxC_left);
        mix(MIX_AUXC_R, MIX_AUXC_R_RAMP, buffers[kBusAuxCR], pb.mixer.auxC_right, pb.dpop.auxC_right);
        mix(MIX_AUXC_S, MIX_AUXC_S_RAMP, buffers[kBusAuxCS], pb.mixer.auxC_surround, pb.dpop.auxC_surround);

        if (pb.remote) {
            if (newFilter && pb.remote_iir.on) {
                if (pb.remote_iir.on == 2) {
                    BiquadFilter(samples.data(), count, pb.remote_iir.biquad);
                } else {
                    LowPassFilter(samples.data(), count, pb.remote_iir.lpf);
                }
            }

            const uint32_t wmCount = count == kAxSamplesPerFrame ? 18u : 6u;
            std::array<int16_t, 18> wmSamples{};
            pb.remote_src.cur_addr_frac = static_cast<uint16_t>(ResampleAudio(
                [&samples, count](uint32_t index) {
                    return samples[std::min<uint32_t>(index, count - 1)];
                },
                wmSamples.data(), wmCount, pb.remote_src.last_samples, pb.remote_src.cur_addr_frac,
                0x00055555u, 0, coeffs));

            auto mixRemote = [&](uint32_t channel, int* out, VolumeData& vd, int16_t& dpop) {
                const uint16_t mode = static_cast<uint16_t>((pb.remote_mixer_control >> (channel * 2)) & 3u);
                if (mode == 0) {
                    return;
                }
                MixAdd(out, wmSamples.data(), wmCount, vd, dpop, (mode & 2u) != 0);
            };
            mixRemote(0, buffers[kBusWm0Main], pb.remote_mixer.main0, pb.remote_dpop.main0);
            mixRemote(1, buffers[kBusWm0Aux], pb.remote_mixer.aux0, pb.remote_dpop.aux0);
            mixRemote(2, buffers[kBusWm1Main], pb.remote_mixer.main1, pb.remote_dpop.main1);
            mixRemote(3, buffers[kBusWm1Aux], pb.remote_mixer.aux1, pb.remote_dpop.aux1);
            mixRemote(4, buffers[kBusWm2Main], pb.remote_mixer.main2, pb.remote_dpop.main2);
            mixRemote(5, buffers[kBusWm2Aux], pb.remote_mixer.aux2, pb.remote_dpop.aux2);
            mixRemote(6, buffers[kBusWm3Main], pb.remote_mixer.main3, pb.remote_dpop.main3);
            mixRemote(7, buffers[kBusWm3Aux], pb.remote_mixer.aux3, pb.remote_dpop.aux3);
        }
    }

    template <typename Reader>
    static uint32_t ResampleAudio(Reader&& readSample, int16_t* out, uint32_t count, int16_t* lastSamples,
                                  uint32_t pos, uint32_t ratio, uint16_t srcType,
                                  const int16_t* coeffs = nullptr) {
        if (coeffs && srcType == 0) {
            std::array<int16_t, 4> temp{};
            std::memcpy(temp.data(), lastSamples, sizeof(int16_t) * 4);
            uint32_t idx = 4;
            uint32_t readSamples = 0;
            for (uint32_t i = 0; i < count; ++i) {
                pos += ratio;
                while (pos >= 0x10000u) {
                    temp[idx++ & 3] = readSample(readSamples++);
                    pos -= 0x10000u;
                }

                const uint16_t fracIndex = static_cast<uint16_t>(((pos & 0xffffu) >> 9) << 2);
                const int16_t* c = coeffs + fracIndex;
                const int64_t t0 = temp[idx++ & 3];
                const int64_t t1 = temp[idx++ & 3];
                const int64_t t2 = temp[idx++ & 3];
                const int64_t t3 = temp[idx++ & 3];
                out[i] = ClampS16((t0 * c[0] + t1 * c[1] + t2 * c[2] + t3 * c[3]) >> 15);
            }
            lastSamples[3] = temp[--idx & 3];
            lastSamples[2] = temp[--idx & 3];
            lastSamples[1] = temp[--idx & 3];
            lastSamples[0] = temp[--idx & 3];
            return pos & 0xffffu;
        }

        // SRCTYPE_POLYPHASE (0) without a table and SRCTYPE_LINEAR (1) both degrade to
        // LINEAR; anything else (SRCTYPE_NEAREST or undefined) reads the accelerator 1:1
        // and ignores the ratio, matching DSPHLE's ResampleAudio branch order.
        if (srcType != 0 && srcType != 1) {
            for (uint32_t i = 0; i < count; ++i) {
                out[i] = readSample(i);
            }
            if (count >= 4) {
                std::memcpy(lastSamples, out + count - 4, sizeof(int16_t) * 4);
            }
            return pos;
        }

        std::array<int16_t, 4> temp{};
        std::memcpy(temp.data(), lastSamples, sizeof(int16_t) * 4);
        uint32_t idx = 4;
        uint32_t readSamples = 0;
        for (uint32_t i = 0; i < count; ++i) {
            pos += ratio;
            while (pos >= 0x10000u) {
                temp[idx++ & 3] = readSample(readSamples++);
                pos -= 0x10000u;
            }
            const uint16_t frac = pos & 0xffffu;
            if (frac == 0) {
                out[i] = temp[idx++ & 3];
                idx += 3;
            } else {
                const int32_t s0 = temp[idx++ & 3];
                const int32_t s1 = temp[idx++ & 3];
                idx += 2;
                out[i] = static_cast<int16_t>((s0 * static_cast<uint16_t>(-frac) + s1 * frac) >> 16);
            }
        }
        lastSamples[3] = temp[--idx & 3];
        lastSamples[2] = temp[--idx & 3];
        lastSamples[1] = temp[--idx & 3];
        lastSamples[0] = temp[--idx & 3];
        return pos & 0xffffu;
    }

    // `coeffs` is the DROM base; the bank is selected here, per voice, exactly
    // where GetInputSamples selects it.
    static void Resample(Accelerator& accel, AXPBWii& pb, int16_t* out, uint32_t count,
                         const int16_t* coeffs) {
        pb.src.cur_addr_frac = static_cast<uint16_t>(ResampleAudio(
            [&accel](uint32_t) {
                return accel.ReadSample();
            },
            out, count, pb.src.last_samples, pb.src.cur_addr_frac,
            Hilo(pb.src.ratio_hi, pb.src.ratio_lo), pb.src_type,
            VoiceCoefficients(coeffs, pb.coef_select)));
    }

    static void MixAddFast(int* out, const int16_t* input, uint32_t count, VolumeData& vd,
                           int16_t& dpop, bool ramp) {
        const uint16_t delta = ramp ? vd.volume_delta : 0;
        if (vd.volume == 0 && delta == 0) {
            if (count > 0) {
                dpop = 0;
            }
            return;
        }
        vd.volume = AxMixKernels::MixAddRamp(out, input, count, vd.volume, delta, dpop);
    }

    static void ResampleFast(AXPBWii& pb, int16_t* out, uint32_t count, const int16_t* coeffs) {
        Accelerator accel;
        accel.SetupFast(&pb);
        const uint32_t ratio = Hilo(pb.src.ratio_hi, pb.src.ratio_lo);
        const int16_t* const voiceCoeffs = VoiceCoefficients(coeffs, pb.coef_select);

        if (pb.src_type != 0 && pb.src_type != 1) {
            accel.ReadSamplesFast(out, count);
            accel.Flush();
            if (count >= 4) {
                std::memcpy(pb.src.last_samples, out + count - 4, sizeof(int16_t) * 4);
            }
            return;
        }

        uint32_t pos = pb.src.cur_addr_frac;
        const uint64_t totalReads64 = (static_cast<uint64_t>(pos) + static_cast<uint64_t>(ratio) * count) >> 16;
        constexpr uint32_t kMaxBatchReads = 512;
        if (totalReads64 <= kMaxBatchReads) {
            const uint32_t totalReads = static_cast<uint32_t>(totalReads64);
            int16_t srcBuf[kMaxBatchReads + 4];
            std::memcpy(srcBuf, pb.src.last_samples, sizeof(int16_t) * 4);
            if (totalReads > 0) {
                accel.ReadSamplesFast(srcBuf + 4, totalReads);
                accel.Flush();
            }
            uint32_t sIdx = 0;
            if (voiceCoeffs && pb.src_type == 0) {
                if ((ratio & 0xffffu) == 0u) {
                    const int16_t* const c = voiceCoeffs + (((pos & 0xffffu) >> 9) << 2);
                    const int64_t c0 = c[0];
                    const int64_t c1 = c[1];
                    const int64_t c2 = c[2];
                    const int64_t c3 = c[3];
                    const uint32_t step = ratio >> 16;
                    for (uint32_t i = 0; i < count; ++i) {
                        sIdx += step;
                        const int16_t* s = srcBuf + sIdx;
                        out[i] = ClampS16((s[0] * c0 + s[1] * c1 + s[2] * c2 + s[3] * c3) >> 15);
                    }
                } else {
                    for (uint32_t i = 0; i < count; ++i) {
                        const uint32_t p = pos + ratio;
                        sIdx += p >> 16;
                        pos = p & 0xffffu;
                        const int16_t* s = srcBuf + sIdx;
                        const int16_t* c = voiceCoeffs + ((pos >> 9) << 2);
                        out[i] = ClampS16((static_cast<int64_t>(s[0]) * c[0] +
                                           static_cast<int64_t>(s[1]) * c[1] +
                                           static_cast<int64_t>(s[2]) * c[2] +
                                           static_cast<int64_t>(s[3]) * c[3]) >> 15);
                    }
                }
            } else {
                for (uint32_t i = 0; i < count; ++i) {
                    const uint32_t p = pos + ratio;
                    sIdx += p >> 16;
                    pos = p & 0xffffu;
                    const int16_t* s = srcBuf + sIdx;
                    if (pos == 0) {
                        out[i] = s[0];
                    } else {
                        out[i] = static_cast<int16_t>(
                            (static_cast<int32_t>(s[0]) * static_cast<uint16_t>(-pos) +
                             static_cast<int32_t>(s[1]) * pos) >> 16);
                    }
                }
            }
            std::memcpy(pb.src.last_samples, srcBuf + sIdx, sizeof(int16_t) * 4);
            pb.src.cur_addr_frac = static_cast<uint16_t>(pos & 0xffffu);
            return;
        }

        pb.src.cur_addr_frac = static_cast<uint16_t>(ResampleAudio(
            [&accel](uint32_t) {
                return accel.ReadSampleFastOne();
            },
            out, count, pb.src.last_samples, pb.src.cur_addr_frac, ratio, pb.src_type, voiceCoeffs));
        accel.Flush();
    }

    void ProcessVoiceFast(AXPBWii& pb, const AXBuffers& buffers, uint32_t count, AXMixControl control,
                          const int16_t* coeffs, bool newFilter) {
        if (pb.running != 1) {
            return;
        }
        LogVoiceKind(pb);
        std::array<int16_t, kAxSamplesPerFrame> samples;
        static const char* s_prefix = std::getenv("RE4_VOICE_DUMP");
        static const bool s_stats = std::getenv("RE4_LOG_FPS") != nullptr;
        if (s_prefix && *s_prefix) {
            ProcessVoice(pb, buffers, count, control, coeffs, newFilter);
            return;
        }

        ResampleFast(pb, samples.data(), count, coeffs);

        if (s_stats) {
            double e = 0.0, d = 0.0;
            for (uint32_t i = 1; i < count; ++i) {
                e += static_cast<double>(samples[i]) * samples[i];
                const double diff = static_cast<double>(samples[i]) - samples[i - 1];
                d += diff * diff;
            }
            const bool noisy = e > count * 2000.0 * 2000.0 && d > 2.5 * e;
            if (noisy) {
                g_noisyVoiceFrames.fetch_add(1, std::memory_order_relaxed);
                g_noisyVoiceKind.store(static_cast<uint64_t>(pb.audio_addr.sample_format) << 48 |
                                           static_cast<uint64_t>(Hilo(pb.src.ratio_hi, pb.src.ratio_lo)) << 16 |
                                           static_cast<uint64_t>(std::min(std::sqrt(e / count), 65535.0)),
                                       std::memory_order_relaxed);
            }
            static int s_reports = 0;
            if (e > count * 300.0 * 300.0 && d > 2.0 * e && noisy && s_reports < 8) {
                ++s_reports;
                RT_LOGF(RT_TAG_AUDIO,
                        "nyquist voice: diff/energy %.2f rms %.0f format %#x src_type %u ratio %#x pred_scale %#x "
                        "loop %#x end %#x cur %#x coefs %d %d gain %#x looping %u\n",
                        d / e, std::sqrt(e / count), pb.audio_addr.sample_format, pb.src_type,
                        Hilo(pb.src.ratio_hi, pb.src.ratio_lo), pb.adpcm.pred_scale,
                        Hilo(pb.audio_addr.loop_addr_hi, pb.audio_addr.loop_addr_lo),
                        Hilo(pb.audio_addr.end_addr_hi, pb.audio_addr.end_addr_lo),
                        Hilo(pb.audio_addr.cur_addr_hi, pb.audio_addr.cur_addr_lo), pb.adpcm.coefs[0],
                        pb.adpcm.coefs[1], static_cast<uint16_t>(pb.adpcm.gain), pb.audio_addr.looping);
            }
        }

        const uint16_t envVol = static_cast<uint16_t>(pb.vol_env.cur_volume);
        const uint16_t envDelta = static_cast<uint16_t>(pb.vol_env.cur_volume_delta);
        if (envDelta != 0 || envVol != 0x8000u) {
            if (envDelta == 0 && envVol == 0u) {
                std::memset(samples.data(), 0, count * sizeof(int16_t));
            } else {
                pb.vol_env.cur_volume = static_cast<int16_t>(
                    AxMixKernels::ScaleRamp(samples.data(), count, envVol, envDelta));
            }
        }
        if (pb.lpf.on) {
            LowPassFilter(samples.data(), count, pb.lpf);
        }
        if (newFilter && pb.biquad.on) {
            BiquadFilter(samples.data(), count, pb.biquad);
        }

        if (control != 0) {
            auto mix = [&](uint32_t bit, uint32_t rampBit, int* out, VolumeData& vd, int16_t& dpop) {
                if ((control & bit) == 0) {
                    return;
                }
                MixAddFast(out, samples.data(), count, vd, dpop, (control & rampBit) != 0);
            };
            auto mixMain = [&](uint32_t bit, uint32_t rampBit, int* out, int* music, VolumeData& vd,
                               int16_t& dpop) {
                if (!m_splitMix || pb.is_stream != 1 || (control & bit) == 0) {
                    mix(bit, rampBit, out, vd, dpop);
                    return;
                }
                const uint16_t delta = (control & rampBit) != 0 ? vd.volume_delta : 0;
                if (vd.volume == 0 && delta == 0) {
                    if (count > 0) dpop = 0;
                    return;
                }
                std::array<int, kAxSamplesPerFrame> voice{};
                MixAdd(voice.data(), samples.data(), count, vd, dpop, (control & rampBit) != 0);
                for (uint32_t i = 0; i < count; ++i) {
                    out[i] += voice[i];
                    music[i] += voice[i];
                }
            };
            if (control & (MIX_MAIN_L | MIX_MAIN_R | MIX_MAIN_S)) {
                const size_t busOffset = static_cast<size_t>(buffers[kBusMainL] - m_bus[kBusMainL].data());
                mixMain(MIX_MAIN_L, MIX_MAIN_L_RAMP, buffers[kBusMainL], m_musicL.data() + busOffset,
                        pb.mixer.main_left, pb.dpop.main_left);
                mixMain(MIX_MAIN_R, MIX_MAIN_R_RAMP, buffers[kBusMainR], m_musicR.data() + busOffset,
                        pb.mixer.main_right, pb.dpop.main_right);
                mix(MIX_MAIN_S, MIX_MAIN_S_RAMP, buffers[kBusMainS], pb.mixer.main_surround,
                    pb.dpop.main_surround);
            }
            if (control & (MIX_AUXA_L | MIX_AUXA_R | MIX_AUXA_S)) {
                mix(MIX_AUXA_L, MIX_AUXA_L_RAMP, buffers[kBusAuxAL], pb.mixer.auxA_left, pb.dpop.auxA_left);
                mix(MIX_AUXA_R, MIX_AUXA_R_RAMP, buffers[kBusAuxAR], pb.mixer.auxA_right, pb.dpop.auxA_right);
                mix(MIX_AUXA_S, MIX_AUXA_S_RAMP, buffers[kBusAuxAS], pb.mixer.auxA_surround,
                    pb.dpop.auxA_surround);
            }
            if (control & (MIX_AUXB_L | MIX_AUXB_R | MIX_AUXB_S)) {
                mix(MIX_AUXB_L, MIX_AUXB_L_RAMP, buffers[kBusAuxBL], pb.mixer.auxB_left, pb.dpop.auxB_left);
                mix(MIX_AUXB_R, MIX_AUXB_R_RAMP, buffers[kBusAuxBR], pb.mixer.auxB_right, pb.dpop.auxB_right);
                mix(MIX_AUXB_S, MIX_AUXB_S_RAMP, buffers[kBusAuxBS], pb.mixer.auxB_surround,
                    pb.dpop.auxB_surround);
            }
            if (control & (MIX_AUXC_L | MIX_AUXC_R | MIX_AUXC_S)) {
                mix(MIX_AUXC_L, MIX_AUXC_L_RAMP, buffers[kBusAuxCL], pb.mixer.auxC_left, pb.dpop.auxC_left);
                mix(MIX_AUXC_R, MIX_AUXC_R_RAMP, buffers[kBusAuxCR], pb.mixer.auxC_right, pb.dpop.auxC_right);
                mix(MIX_AUXC_S, MIX_AUXC_S_RAMP, buffers[kBusAuxCS], pb.mixer.auxC_surround,
                    pb.dpop.auxC_surround);
            }
        }

        if (pb.remote) {
            if (newFilter && pb.remote_iir.on) {
                if (pb.remote_iir.on == 2) {
                    BiquadFilter(samples.data(), count, pb.remote_iir.biquad);
                } else {
                    LowPassFilter(samples.data(), count, pb.remote_iir.lpf);
                }
            }

            const uint32_t wmCount = count == kAxSamplesPerFrame ? 18u : 6u;
            std::array<int16_t, 18> wmSamples{};
            pb.remote_src.cur_addr_frac = static_cast<uint16_t>(ResampleAudio(
                [&samples, count](uint32_t index) {
                    return samples[std::min<uint32_t>(index, count - 1)];
                },
                wmSamples.data(), wmCount, pb.remote_src.last_samples, pb.remote_src.cur_addr_frac,
                0x00055555u, 0, coeffs));

            auto mixRemote = [&](uint32_t channel, int* out, VolumeData& vd, int16_t& dpop) {
                const uint16_t mode = static_cast<uint16_t>((pb.remote_mixer_control >> (channel * 2)) & 3u);
                if (mode == 0) {
                    return;
                }
                MixAddFast(out, wmSamples.data(), wmCount, vd, dpop, (mode & 2u) != 0);
            };
            mixRemote(0, buffers[kBusWm0Main], pb.remote_mixer.main0, pb.remote_dpop.main0);
            mixRemote(1, buffers[kBusWm0Aux], pb.remote_mixer.aux0, pb.remote_dpop.aux0);
            mixRemote(2, buffers[kBusWm1Main], pb.remote_mixer.main1, pb.remote_dpop.main1);
            mixRemote(3, buffers[kBusWm1Aux], pb.remote_mixer.aux1, pb.remote_dpop.aux1);
            mixRemote(4, buffers[kBusWm2Main], pb.remote_mixer.main2, pb.remote_dpop.main2);
            mixRemote(5, buffers[kBusWm2Aux], pb.remote_mixer.aux2, pb.remote_dpop.aux2);
            mixRemote(6, buffers[kBusWm3Main], pb.remote_mixer.main3, pb.remote_dpop.main3);
            mixRemote(7, buffers[kBusWm3Aux], pb.remote_mixer.aux3, pb.remote_dpop.aux3);
        }
    }

    static void MixAdd(int* out, const int16_t* input, uint32_t count, VolumeData& vd, int16_t& dpop, bool ramp) {
        // int16 x uint16 always fits in int32, so the 64-bit clamp the generic
        // helper performs is unnecessary here.
        const uint16_t delta = ramp ? vd.volume_delta : 0;
        vd.volume = AxMixKernels::MixAddRamp(out, input, count, vd.volume, delta, dpop);
    }

    static void LowPassFilter(int16_t* samples, uint32_t count, PBLowPassFilter& filter) {
        for (uint32_t i = 0; i < count; ++i) {
            filter.yn1 = samples[i] = ClampS16((filter.a0 * static_cast<int32_t>(samples[i]) +
                                                filter.b0 * static_cast<int32_t>(filter.yn1)) >> 15);
        }
    }

    static void BiquadFilter(int16_t* samples, uint32_t count, PBBiquadFilter& filter) {
        for (uint32_t i = 0; i < count; ++i) {
            const int16_t xn0 = samples[i];
            int64_t value = 0;
            value += filter.b0 * static_cast<int32_t>(xn0);
            value += filter.b1 * static_cast<int32_t>(filter.xn1);
            value += filter.b2 * static_cast<int32_t>(filter.xn2);
            value += filter.a1 * static_cast<int32_t>(filter.yn1);
            value += filter.a2 * static_cast<int32_t>(filter.yn2);
            value <<= 2;
            value += (value & 0x10000) ? 0x8000 : 0x7fff;
            const int16_t yn0 = ClampS16(value >> 16);
            filter.xn2 = filter.xn1;
            filter.yn2 = filter.yn1;
            filter.xn1 = xn0;
            filter.yn1 = yn0;
            samples[i] = yn0;
        }
    }

    void MixAUXSamples(uint32_t auxId, uint32_t writeAddr, uint32_t readAddr, uint16_t volume) {
        std::array<uint16_t, kAxSamplesPerFrame> ramp{};
        GenerateVolumeRamp(ramp.data(), m_lastAuxVolumes[auxId], volume, ramp.size());
        m_lastAuxVolumes[auxId] = volume;
        std::array<int*, 3> src{};
        if (auxId == 0) src = {m_bus[kBusAuxAL].data(), m_bus[kBusAuxAR].data(), m_bus[kBusAuxAS].data()};
        if (auxId == 1) src = {m_bus[kBusAuxBL].data(), m_bus[kBusAuxBR].data(), m_bus[kBusAuxBS].data()};
        if (auxId == 2) src = {m_bus[kBusAuxCL].data(), m_bus[kBusAuxCR].data(), m_bus[kBusAuxCS].data()};
        if (writeAddr) {
            for (int* buffer : src) {
                WriteAuxOutBuffer(writeAddr, buffer, kAxSamplesPerFrame);
                writeAddr += kAxSamplesPerFrame * sizeof(int32_t);
            }
        }
        std::array<int*, 3> dst = {m_bus[kBusMainL].data(), m_bus[kBusMainR].data(), m_bus[kBusMainS].data()};
        std::array<int, kAxSamplesPerFrame> aux{};
        for (int* buffer : dst) {
            ReadAuxInBuffer(readAddr, aux.data(), kAxSamplesPerFrame);
            readAddr += kAxSamplesPerFrame * sizeof(int32_t);
            AxMixKernels::MixAccumRamp32(buffer, aux.data(), ramp.data(), kAxSamplesPerFrame);
        }
    }

    void UploadAUXMixLRSC(int auxId, uint32_t* addresses, uint16_t volume) {
        int* auxLeft = auxId ? m_bus[kBusAuxBL].data() : m_bus[kBusAuxAL].data();
        int* auxRight = auxId ? m_bus[kBusAuxBR].data() : m_bus[kBusAuxAR].data();
        int* auxSurround = auxId ? m_bus[kBusAuxBS].data() : m_bus[kBusAuxAS].data();
        int* auxCBuffer = auxId ? m_bus[kBusAuxCS].data() : m_bus[kBusAuxCR].data();
        WriteAuxOutBuffer(addresses[0], auxLeft, kAxSamplesPerFrame);
        WriteAuxOutBuffer(addresses[0] + kAxSamplesPerFrame * sizeof(int32_t), auxRight, kAxSamplesPerFrame);
        WriteAuxOutBuffer(addresses[0] + 2 * kAxSamplesPerFrame * sizeof(int32_t), auxSurround, kAxSamplesPerFrame);
        WriteAuxOutBuffer(addresses[1], auxCBuffer, kAxSamplesPerFrame);
        std::array<uint16_t, kAxSamplesPerFrame> ramp{};
        GenerateVolumeRamp(ramp.data(), m_lastAuxVolumes[auxId], volume, ramp.size());
        m_lastAuxVolumes[auxId] = volume;
        std::array<int*, 4> mixDest = {m_bus[kBusMainL].data(), m_bus[kBusMainR].data(),
                                       m_bus[kBusMainS].data(), m_bus[kBusAuxCL].data()};
        std::array<int, kAxSamplesPerFrame> temp{};
        for (uint32_t i = 0; i < mixDest.size(); ++i) {
            ReadAuxInBuffer(addresses[2 + i], temp.data(), kAxSamplesPerFrame);
            AxMixKernels::MixAccumRamp32(mixDest[i], temp.data(), ramp.data(),
                                         kAxSamplesPerFrame);
        }
    }

    void OutputSamples(uint32_t lrAddr, uint32_t surroundAddr, uint16_t volume, bool uploadAuxC) {
        std::array<uint16_t, kAxSamplesPerFrame> ramp{};
        GenerateVolumeRamp(ramp.data(), m_lastMainVolume, volume, ramp.size());
        m_lastMainVolume = volume;
        WriteGuestS32Buffer(surroundAddr, m_bus[kBusMainS].data(), kAxSamplesPerFrame);
        if (uploadAuxC) {
            WriteGuestS32Buffer(surroundAddr + kAxSamplesPerFrame * sizeof(int32_t),
                                m_bus[kBusAuxCL].data(), kAxSamplesPerFrame);
        }
        std::array<int16_t, kAxSamplesPerFrame * 2> pcm{};
        std::array<uint16_t, kAxSamplesPerFrame> limit{};
        UpdateLimiter(ramp, limit);
        if (m_splitMix) {
            RecordSpeakerFrame(lrAddr, ramp, limit);
        }
        for (uint32_t i = 0; i < kAxSamplesPerFrame; ++i) {
            const int64_t wideL = (static_cast<int64_t>(m_bus[kBusMainL][i]) * ramp[i]) >> 15;
            const int64_t wideR = (static_cast<int64_t>(m_bus[kBusMainR][i]) * ramp[i]) >> 15;
            // OUTPUT is destructive on the DSP: the main buses are left holding the ramped,
            // clamped result (not the wide accumulator) so any mixing after it sees that value.
            m_bus[kBusMainL][i] = ClampS16(wideL);
            m_bus[kBusMainR][i] = ClampS16(wideR);
            // The AI frame alone goes through the limiter: only the audio output reads it.
            pcm[i * 2] = ClampS16((wideR * limit[i]) >> 15);
            pcm[i * 2 + 1] = ClampS16((wideL * limit[i]) >> 15);
        }
        // The AI frame (contiguous right/left interleaved) lands in guest memory directly
        // even from the worker: its only reader, PushAudioBlock, runs after Audio_HLE_Tick
        // has joined the worker, so the guest never observes a half-written frame.
        if (uint8_t* host = MixResolveRange(lrAddr, pcm.size() * sizeof(int16_t))) {
            if (FastPBEnabled()) {
                AxMixKernels::SwapBytes16Bulk(host, pcm.data(), pcm.size() * sizeof(int16_t));
            } else {
                for (size_t i = 0; i < pcm.size(); ++i) {
                    BigEndian::Write16(host + i * sizeof(uint16_t), static_cast<uint16_t>(pcm[i]));
                }
            }
        } else {
            for (uint32_t i = 0; i < kAxSamplesPerFrame; ++i) {
                MixWrite16(lrAddr + i * 4, static_cast<uint16_t>(pcm[i * 2]));
                MixWrite16(lrAddr + i * 4 + 2, static_cast<uint16_t>(pcm[i * 2 + 1]));
            }
        }
        if (std::FILE* hf = AxHashFile()) {
            static uint64_t s_outFrame = 0;
            uint64_t h = 14695981039346656037ull;
            h = Fnv1a64(h, pcm.data(), pcm.size() * sizeof(int16_t));
            h = Fnv1a64(h, m_bus[kBusMainS].data(), m_bus[kBusMainS].size() * sizeof(int));
            std::fprintf(hf, "out %llu %016llx\n",
                         static_cast<unsigned long long>(s_outFrame++),
                         static_cast<unsigned long long>(h));
            if ((s_outFrame & 255u) == 0u) {
                std::fflush(hf);
            }
        }
    }

    // What the speakers play of this frame: the music share at the Music volume and the rest
    // (effects, and the aux returns, which carry the effects' reverb) at the Sound Effects
    // volume. The frame the game sees is written as before; the speaker frame is kept here, with
    // a copy of that guest frame, for PushAudioBlock to play instead.
    // Soft limiter for the AI frame. Busy battles push the main bus past full scale (up to a
    // thousand clipped samples every 2 s), which the hard clamp turns into crackle. The gain
    // drops at once to what the loudest sample of this 3 ms frame needs to stay under the
    // ceiling, ramped over the first samples, then recovers over about 150 ms. Below the
    // ceiling the gain is exactly 1 (0x8000), so quiet audio passes bit-exact.
    // RE4_AUDIO_LIMITER=0 turns it off.
    void UpdateLimiter(const std::array<uint16_t, kAxSamplesPerFrame>& ramp,
                       std::array<uint16_t, kAxSamplesPerFrame>& limit) {
        static const bool enabled = [] {
            const char* env = std::getenv("RE4_AUDIO_LIMITER");
            return env == nullptr || env[0] != '0';
        }();
        constexpr double kCeiling = 30000.0;
        double peak = 0.0;
        if (enabled) {
            for (uint32_t i = 0; i < kAxSamplesPerFrame; ++i) {
                const int64_t l = (static_cast<int64_t>(m_bus[kBusMainL][i]) * ramp[i]) >> 15;
                const int64_t r = (static_cast<int64_t>(m_bus[kBusMainR][i]) * ramp[i]) >> 15;
                peak = std::max(peak, static_cast<double>(std::max(l < 0 ? -l : l, r < 0 ? -r : r)));
            }
        }
        const double need = peak > kCeiling ? kCeiling / peak : 1.0;
        const double from = m_limiterGain;
        const double to = std::min(need, from + (1.0 - from) * 0.02);
        constexpr uint32_t kAttack = 16;
        for (uint32_t i = 0; i < kAxSamplesPerFrame; ++i) {
            // Falling gain lands within kAttack samples; rising gain spreads over the frame.
            const double t = to < from ? std::min(1.0, (i + 1) / static_cast<double>(kAttack))
                                       : (i + 1) / static_cast<double>(kAxSamplesPerFrame);
            const double g = from + (to - from) * t;
            limit[i] = static_cast<uint16_t>(std::clamp(g * 32768.0 + 0.5, 0.0, 32768.0));
        }
        m_limiterGain = to > 0.9999 ? 1.0 : to;
        if (to < 0.9999) {
            m_limitedFrames.fetch_add(1, std::memory_order_relaxed);
        }
    }

public:
    uint32_t TakeLimitedFrames() { return m_limitedFrames.exchange(0, std::memory_order_relaxed); }

private:
    void RecordSpeakerFrame(uint32_t lrAddr, const std::array<uint16_t, kAxSamplesPerFrame>& ramp,
                            const std::array<uint16_t, kAxSamplesPerFrame>& limit) {
        SpeakerFrame& frame = m_speakerFrames[m_nextSpeakerFrame];
        m_nextSpeakerFrame = (m_nextSpeakerFrame + 1) % m_speakerFrames.size();
        frame.addr = lrAddr;
        const auto speaker = [&](int bus, int music, uint16_t gain, uint16_t lim) {
            const int64_t all = (static_cast<int64_t>(bus) * gain) >> 15;
            const int64_t musicPart = (static_cast<int64_t>(music) * gain) >> 15;
            const float mixed = static_cast<float>(musicPart) * m_musicVolume +
                                static_cast<float>(all - musicPart) * m_effectsVolume;
            return ClampS16((static_cast<int64_t>(mixed) * lim) >> 15);
        };
        for (uint32_t i = 0; i < kAxSamplesPerFrame; ++i) {
            // Same values OutputSamples writes to the guest frame, so SpeakerBlock still matches.
            const int64_t wideL = (static_cast<int64_t>(m_bus[kBusMainL][i]) * ramp[i]) >> 15;
            const int64_t wideR = (static_cast<int64_t>(m_bus[kBusMainR][i]) * ramp[i]) >> 15;
            const int16_t left = ClampS16((wideL * limit[i]) >> 15);
            const int16_t right = ClampS16((wideR * limit[i]) >> 15);
            // AI frames are right, left, big-endian: the same layout as the guest frame.
            BigEndian::Write16(frame.guest.data() + i * 4, static_cast<uint16_t>(right));
            BigEndian::Write16(frame.guest.data() + i * 4 + 2, static_cast<uint16_t>(left));
            BigEndian::Write16(frame.speaker.data() + i * 4,
                               static_cast<uint16_t>(speaker(m_bus[kBusMainR][i], m_musicR[i], ramp[i], limit[i])));
            BigEndian::Write16(frame.speaker.data() + i * 4 + 2,
                               static_cast<uint16_t>(speaker(m_bus[kBusMainL][i], m_musicL[i], ramp[i], limit[i])));
        }
        frame.valid = true;
        m_musicL.fill(0);
        m_musicR.fill(0);
    }

public:
    // The speaker version of the AI block at [addr, addr + bytes), when every frame in it was
    // recorded and the guest memory there still holds exactly what the mix wrote.
    const uint8_t* SpeakerBlock(uint32_t addr, uint32_t bytes) {
        constexpr uint32_t kFrameBytes = kAxSamplesPerFrame * 4;
        if (bytes == 0 || bytes % kFrameBytes != 0 || bytes > m_speakerBlock.size()) {
            return nullptr;
        }
        for (uint32_t offset = 0; offset < bytes; offset += kFrameBytes) {
            // The newest frame written there: the mix reuses its two output buffers frame after frame.
            const SpeakerFrame* found = nullptr;
            for (size_t back = 1; back <= m_speakerFrames.size() && found == nullptr; ++back) {
                const SpeakerFrame& frame =
                    m_speakerFrames[(m_nextSpeakerFrame + m_speakerFrames.size() - back) % m_speakerFrames.size()];
                if (frame.valid && frame.addr == addr + offset) {
                    found = &frame;
                }
            }
            const uint8_t* guest = found != nullptr ? MixResolveRange(addr + offset, kFrameBytes) : nullptr;
            if (guest == nullptr || std::memcmp(guest, found->guest.data(), kFrameBytes) != 0) {
                return nullptr;
            }
            std::memcpy(m_speakerBlock.data() + offset, found->speaker.data(), kFrameBytes);
        }
        return m_speakerBlock.data();
    }

private:
    void OutputWMSamples(uint32_t* addresses) {
        const AXBuffers all = MixBuffers();
        const std::array<int*, 4> buffers = {all[kBusWm0Main], all[kBusWm1Main], all[kBusWm2Main],
                                             all[kBusWm3Main]};
        for (uint32_t i = 0; i < buffers.size(); ++i) {
            for (uint32_t j = 0; j < kAxWiimoteSamplesPerFrame; ++j) {
                MixWrite16(addresses[i] + j * 2, static_cast<uint16_t>(ClampS16(buffers[i][j])));
            }
        }
    }

    // Aux OUT/IN stay off guest memory during a deferred mix, since __AXProcessAux reads a mix
    // result inside the same __AXOutNewFrame that produced it: OUT shadows to a host buffer
    // JoinMix publishes one AX frame later (a 3 ms older reverb tap, not a dry-signal change),
    // and IN snapshots at mail time to match a synchronous mix. Reads check this frame's shadow
    // first, so a same-buffer write/read still behaves like a synchronous read-back.
    void WriteAuxOutBuffer(uint32_t addr, const int* src, uint32_t count) {
        if (!m_deferredAux) {
            WriteGuestS32Buffer(addr, src, count);
            return;
        }
        if (addr == 0) {
            return;
        }
        if (m_auxOutCount >= m_auxOut.size()) {
            ReportAuxShadowOverflow();
            return;
        }
        AuxBlock& block = m_auxOut[m_auxOutCount++];
        block.addr = addr;
        std::memcpy(block.data.data(), src, count * sizeof(int32_t));
    }

    void ReadAuxInBuffer(uint32_t addr, int* dst, uint32_t count) {
        if (m_deferredAux) {
            for (uint32_t i = m_auxOutCount; i-- > 0;) {
                if (m_auxOut[i].addr == addr) {
                    std::memcpy(dst, m_auxOut[i].data.data(), count * sizeof(int32_t));
                    return;
                }
            }
            for (uint32_t i = 0; i < m_auxInCount; ++i) {
                if (m_auxIn[i].addr == addr) {
                    std::memcpy(dst, m_auxIn[i].data.data(), count * sizeof(int32_t));
                    return;
                }
            }
        }
        ReadGuestS32Buffer(addr, dst, count);
    }

    // Guest thread only, with the worker joined.
    void PublishAuxOutputs() {
        for (uint32_t i = 0; i < m_auxOutCount; ++i) {
            WriteGuestS32Buffer(m_auxOut[i].addr, m_auxOut[i].data.data(), kAxSamplesPerFrame);
        }
        // Publish exactly once: __AXProcessAux may process the aux buffer in
        // place, so replaying the shadow at the next join would overwrite the
        // reverb result the guest just computed.
        m_auxOutCount = 0;
    }

    void ReportAuxShadowOverflow() {
        if (m_loggedAuxShadowOverflow.exchange(true, std::memory_order_relaxed)) {
            return;
        }
        RT_LOGF(RT_TAG_AUDIO, "aux-out shadow overflow; dropped an aux upload\n");
        std::fflush(stderr);
    }

    bool EnsureMixWorker() {
        if (m_mixThread.joinable()) {
            return true;
        }
        if (g_mixMem1.load(std::memory_order_relaxed) == nullptr) {
            return false;
        }
        RT_LOGF(RT_TAG_AUDIO, "starting the AX/DSP mix worker thread\n");
        std::fflush(stderr);
        m_mixStop = false;
        m_mixPending = false;
        m_mixBusy = false;
        try {
            m_mixThread = std::thread([this] { MixWorkerMain(); });
        } catch (const std::system_error&) {
            RT_LOGF(RT_TAG_AUDIO, "failed to start the mix worker; mixing inline\n");
            std::fflush(stderr);
            return false;
        }
        return true;
    }

    // Each AX frame (96 samples, 3 ms) queued a mix and woke this worker with notify_one, a futex
    // syscall on the game thread every time (bionic's pthread_cond_signal always calls into the
    // kernel): ~1.8% of the game thread on the Redmi (simpleperf, 2026-11-21). While audio runs the
    // worker looks for work itself every kMixPollSlice instead and the game thread only queues;
    // after kMixPollActive without a mix it sleeps until woken. RE4_AX_MIX_POLL=0: always notify.
    static constexpr auto kMixPollSlice = std::chrono::milliseconds(1);
    static constexpr auto kMixPollActive = std::chrono::milliseconds(200);

    static bool MixPollEnabled() {
        static const bool s_enabled = [] {
            const char* value = std::getenv("RE4_AX_MIX_POLL");
            return value == nullptr || std::strcmp(value, "0") != 0;
        }();
        return s_enabled;
    }

    void MixWorkerMain() {
        t_onMixWorker = true;
#if defined(__aarch64__)
        if (MkwTlsFastOwnerEnabled()) {
            g_mixWorkerTp.store(HostThreadPointer(), std::memory_order_relaxed);
        }
#endif
        auto lastMixEnd = std::chrono::steady_clock::time_point{};
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(m_mixMutex);
                while (!m_mixStop && !m_mixPending) {
                    if (MixPollEnabled() && std::chrono::steady_clock::now() - lastMixEnd < kMixPollActive) {
                        m_mixWake.wait_for(lock, kMixPollSlice);
                    } else {
                        m_mixDeepSleep = true;
                        m_mixWake.wait(lock);
                        m_mixDeepSleep = false;
                    }
                }
                if (!m_mixPending) {
#if defined(__aarch64__)
                    g_mixWorkerTp.store(0, std::memory_order_relaxed);
#endif
                    return;
                }
                m_mixPending = false;
                m_mixBusy = true;
            }

            const bool timeMix = !ClockOptEnabled() || VI_HLE_IdleTimingEnabled();
            const auto mixStart = timeMix ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            try {
                ExecuteCommandList(m_mixLayout, m_mixCmdListSize);
            } catch (const std::exception& error) {
                ReportMixWorkerFailure(error.what());
            } catch (...) {
                ReportMixWorkerFailure("unknown exception");
            }

            const auto mixEnd = (timeMix || MixPollEnabled()) ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            if (timeMix) {
                g_mixNanos.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    mixEnd - mixStart).count()), std::memory_order_relaxed);
            }
            g_mixes.fetch_add(1, std::memory_order_relaxed);
#if defined(__linux__)
            g_mixCpu.store(sched_getcpu(), std::memory_order_relaxed);
#endif
            lastMixEnd = mixEnd;
            {
                std::lock_guard<std::mutex> lock(m_mixMutex);
                m_mixBusy = false;
            }
            m_mixIdle.notify_all();
        }
    }

    void ReportMixWorkerFailure(const char* what) {
        if (m_loggedMixWorkerFailure.exchange(true, std::memory_order_relaxed)) {
            return;
        }
        RT_LOGF(RT_TAG_AUDIO, "worker aborted a command list: %s\n", what);
        std::fflush(stderr);
    }

    mutable std::mutex m_mutex;
    MailState m_mailState = MailState::WaitingForCmdListSize;
    bool m_toDspBusy = false;
    uint32_t m_cmdListSize = 0;
    std::array<uint16_t, 512> m_cmdList{};
    std::deque<uint32_t> m_cpuMails;
    uint32_t m_lastCpuMail = 0;
    uint32_t m_compressorPos = 0;
    uint32_t m_deferredResumeCallbacks = 0;
    uint32_t m_ucodeCrc = 0;
    PBLayout m_pbLayout = PBLayout::Unknown;
    AXCommandLayout m_commandLayout = AXCommandLayout::Auto;
    bool m_triedLoadCoeffs = false;
    bool m_hasCoeffs = false;
    std::array<int16_t, 0x800> m_coeffs{};
    // Indexed by AxBus. The wiimote buses live in their own array because they
    // are 18 samples per frame rather than 96.
    std::array<std::array<int, kAxSamplesPerFrame>, kAxRegularBusCount> m_bus{};
    std::array<std::array<int, kAxWiimoteSamplesPerFrame>, kAxWiimoteBusCount> m_wmBus{};
    uint16_t m_lastMainVolume = 0x8000;
    double m_limiterGain = 1.0;
    std::atomic<uint32_t> m_limitedFrames{0};
    std::array<uint16_t, 3> m_lastAuxVolumes{};

    // The Music / Sound Effects split of the speaker output (RecordSpeakerFrame).
    struct SpeakerFrame {
        uint32_t addr = 0;
        bool valid = false;
        std::array<uint8_t, kAxSamplesPerFrame * 4> guest{};
        std::array<uint8_t, kAxSamplesPerFrame * 4> speaker{};
    };
    bool m_splitMix = false;
    float m_musicVolume = 1.0f;
    float m_effectsVolume = 1.0f;
    std::array<int, kAxSamplesPerFrame> m_musicL{};
    std::array<int, kAxSamplesPerFrame> m_musicR{};
    std::array<SpeakerFrame, 8> m_speakerFrames{};
    size_t m_nextSpeakerFrame = 0;
    std::array<uint8_t, kAxSamplesPerFrame * 4 * 8> m_speakerBlock{};

    // Mix worker handshake.
    std::thread m_mixThread;
    mutable std::mutex m_mixMutex;
    std::condition_variable m_mixWake;  // guest -> worker
    std::condition_variable m_mixIdle;  // worker -> guest
    bool m_mixStop = false;
    bool m_mixPending = false;
    bool m_mixBusy = false;
    // The worker sleeps without a timeout (no audio for a while): a queued mix must wake it.
    bool m_mixDeepSleep = true;
    bool m_mixWorkerEnabled = false;
    AXCommandLayout m_mixLayout = AXCommandLayout::New;
    uint32_t m_mixCmdListSize = 0;
    std::atomic<bool> m_loggedMixWorkerFailure{false};
    std::atomic<bool> m_loggedAuxShadowOverflow{false};
    std::atomic<bool> m_loggedUnknownCommand{false};
    std::atomic<bool> m_loggedCmdListTruncated{false};

    // Aux marshalling. m_deferredAux is written by the guest thread before the
    // worker is signalled and read by whichever thread runs the mix.
    bool m_deferredAux = false;
    uint32_t m_auxOutCount = 0;
    uint32_t m_auxInCount = 0;
    std::array<AuxBlock, 24> m_auxOut{};
    std::array<AuxBlock, 24> m_auxIn{};
};

AXWii& Instance() {
    static AXWii ax;
    return ax;
}

} // namespace

void Init() {
    InitAram();
    Instance().Initialize();
}

void InitForAXOut(CpuContext* ctx) {
    Init();
    g_axTaskPtr = kAxDspTaskAddr;
    Memory::Write32(g_axTaskPtr + 0x00u, 1);
    Memory::Write32(g_axTaskPtr + 0x04u, 0);
    // The real DSPAddTask resets the flags. A soft reset leaves DSP_TASK_FLAG_CANCEL (bit 1) from
    // the last AXQuit, and ServiceTaskCancel then "cancelled" the new task at once, so the next
    // AXQuit found it already done and __AXOutQuit slept for good (black screen on the second
    // exit from Load Game, 2026-11-14).
    Memory::Write32(g_axTaskPtr + 0x08u, ReadGuestU32OrZero(g_axTaskPtr + 0x08u) & ~2u);
    Memory::Write32(g_axTaskPtr + 0x0cu, kAxIramMmemAddr);
    Memory::Write32(g_axTaskPtr + 0x14u, 0);
    Memory::Write32(g_axTaskPtr + 0x18u, kAxDramMmemAddr);
    Memory::Write32(g_axTaskPtr + 0x1cu, kAxDramLength);
    Memory::Write32(g_axTaskPtr + 0x20u, kAxDramDspAddr);
    Memory::Write32(g_axTaskPtr + 0x28u, kAxInitCallback);
    Memory::Write32(g_axTaskPtr + 0x2cu, kAxResumeCallback);
    Memory::Write32(g_axTaskPtr + 0x30u, kAxDoneCallback);
    Memory::Write32(g_axTaskPtr + 0x34u, kAxRequestCallback);
    if (ctx) {
        const uint32_t r13 = ctx->gpr[13];
        Memory::Write32(g_axTaskPtr + 0x10u, Memory::Read16(r13 - 0x708cu) /* axDspSlaveLength */);
        Memory::Write16(g_axTaskPtr + 0x24u, Memory::Read16(r13 - 0x7090u) /* axDspInitVector */);
        Memory::Write16(g_axTaskPtr + 0x26u, Memory::Read16(r13 - 0x708eu) /* axDspResumeVector */);
    }
    Instance().ConfigureFromTask(g_axTaskPtr);
    LinkSingleDspTask(g_axTaskPtr);
    if (ctx) {
        const uint32_t r13 = ctx->gpr[13];
        Memory::Write32(r13 - 0x61f0u, 1);  // __AXDSPInitFlag (Basara 0x80662CA0)
        Memory::Write32(r13 - 0x61f4u, 0);  // __AXDSPDoneFlag (RE4)
    }
}

void Stop() {
    Instance().Stop();
}

uint32_t CheckInit() {
    return ReadGuestU32OrZero(kDspInitializedAddr);
}

uint32_t AddTask(uint32_t taskPtr) {
    if (taskPtr == 0) {
        return 0;
    }

    MarkDspInitialized();
    Instance().ConfigureFromTask(taskPtr);
    const uint32_t firstTask = ReadGuestU32OrZero(kDspFirstTaskAddr);
    if (firstTask == 0) {
        LinkSingleDspTask(taskPtr);
    } else {
        const uint32_t oldCurrent = ReadGuestU32OrZero(kDspCurrentTaskAddr);
        Memory::TryWrite32(oldCurrent + 0x38u, taskPtr);
        Memory::TryWrite32(taskPtr + 0x38u, 0);
        Memory::TryWrite32(taskPtr + 0x3cu, oldCurrent);
        Memory::TryWrite32(kDspCurrentTaskAddr, taskPtr);
    }
    Memory::TryWrite32(taskPtr + 0x00u, 0);
    Memory::TryWrite32(taskPtr + 0x08u, 1);
    if (taskPtr == ReadGuestU32OrZero(kDspFirstTaskAddr)) {
        AssertTask(taskPtr);
    }
    return taskPtr;
}

void SendMailToDSP(uint32_t mail) {
    Instance().SendMail(mail);
}

uint32_t CheckMailToDSP() {
    return Instance().CheckMailToDSP();
}

uint32_t CheckMailFromDSP() {
    return Instance().CheckMailFromDSP();
}

uint32_t ReadMailFromDSP() {
    return Instance().ReadMailFromDSP();
}

uint32_t AssertTask(uint32_t taskPtr) {
    if (taskPtr != 0) {
        g_axTaskPtr = taskPtr;
        Memory::TryWrite32(kDspAssertPendingAddr, 1);
        Memory::TryWrite32(kDspAssertTaskAddr, taskPtr);
        Memory::TryWrite32(kDspRunningTaskAddr, taskPtr);
        Memory::Write32(taskPtr, 1);
        Instance().QueueResumeCallback();
    }
    return taskPtr;
}

void ServiceDeferredCallbacks() {
    Instance().ServiceDeferredCallbacks();
}

void InitAram() {
    // Retire cached host sample windows: the guest memory map may have been rebuilt since
    // the last AX session, so the worker (which caches g_aramWindow) must be idle
    // across the generation bump and region-base refresh.
    Instance().JoinMix();
    RefreshMixMemoryMap();
    g_aramWindowGeneration.fetch_add(1, std::memory_order_relaxed);
}

uint32_t TakeNoisyVoiceStats(uint32_t* format, uint32_t* ratio, uint32_t* rms) {
    const uint64_t kind = g_noisyVoiceKind.load(std::memory_order_relaxed);
    *format = static_cast<uint32_t>(kind >> 48);
    *ratio = static_cast<uint32_t>(kind >> 16) & 0xFFFFFFFFu;
    *rms = static_cast<uint32_t>(kind & 0xFFFFu);
    return g_noisyVoiceFrames.exchange(0, std::memory_order_relaxed);
}

const uint8_t* SpeakerBlock(uint32_t addr, uint32_t bytes) {
    return Instance().SpeakerBlock(addr, bytes);
}

uint32_t TakeLimitedFrames() {
    return Instance().TakeLimitedFrames();
}

void JoinMixWorker() {
    Instance().JoinMix();
}

bool MixWorkerBusy() {
    return Instance().MixBusy();
}

void TakeMixStats(uint64_t* mixNanos, uint64_t* waitNanos, uint32_t* mixes, int* lastCpu) {
    *mixNanos = g_mixNanos.exchange(0, std::memory_order_relaxed);
    *waitNanos = g_mixWaitNanos.exchange(0, std::memory_order_relaxed);
    *mixes = g_mixes.exchange(0, std::memory_order_relaxed);
    *lastCpu = g_mixCpu.load(std::memory_order_relaxed);
}

void ShutdownMixWorker() {
    Instance().ShutdownMixWorker();
}

void SetMixWorkerEnabled(bool enabled) {
    Instance().SetMixWorkerEnabled(enabled);
}

} // namespace AxDspHle
