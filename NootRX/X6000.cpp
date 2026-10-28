// Copyright © 2023-2024 ChefKiss. Licensed under the Thou Shalt Not Profit License version 1.5.
// See LICENSE for details.

#include "X6000.hpp"
#include "NootRX.hpp"
#include "PatcherPlus.hpp"
#include <Headers/kern_api.hpp>
#include <IOKit/IOService.h>

static const char *pathRadeonX6000 = "/System/Library/Extensions/AMDRadeonX6000.kext/Contents/MacOS/AMDRadeonX6000";

static KernelPatcher::KextInfo kextRadeonX6000 {
    "com.apple.kext.AMDRadeonX6000",
    &pathRadeonX6000,
    1,
    {},
    {},
    KernelPatcher::KextInfo::Unloaded,
};

// Accepts only canonical kernel virtual addresses before a diagnostic hook dereferences them.
static bool isKernelVirtualAddress(UInt64 address) {
    return (address & 0xFFFF800000000000ULL) == 0xFFFF800000000000ULL;
}

X6000 *X6000::callback = nullptr;

void X6000::init() {
    SYSLOG("X6000", "Module initialised");

    callback = this;

    lilu.onKextLoadForce(&kextRadeonX6000);
}

bool X6000::processKext(KernelPatcher &patcher, size_t id, mach_vm_address_t slide, size_t size) {
    if (kextRadeonX6000.loadIndex == id) {
        NootRXMain::callback->ensureRMMIO();

        RouteRequestPlus request {"__ZN35AMDRadeonX6000_AMDAccelVideoContext9getHWInfoEP13sHardwareInfo", wrapGetHWInfo,
            this->orgGetHWInfo};
        PANIC_COND(!request.route(patcher, id, slide, size), "X6000", "Failed to route getHWInfo");

        if (NootRXMain::callback->attributes.isNavi22() && NootRXMain::callback->attributes.isVenturaAndLater()) {
            const LookupPatchPlus patch = {&kextRadeonX6000, kHwlConvertChipFamilyOriginal,
                kHwlConvertChipFamilyOriginalMask, kHwlConvertChipFamilyPatched, 1};
            PANIC_COND(!patch.apply(patcher, slide, size), "X6000",
                "Failed to apply Navi 22 HwlConvertChipFamily patch");
        }

#if NOOTRX_GFX_DIAG
        auto *gfxDiag = NootRXMain::callback->getGfxDiag();
        if (gfxDiag->isEnabled()) {
            gfxDiag->setProgressSampler(sampleProgress);
            // Reset/hang probes: request a ring dump the moment the driver notices a hang or resets the GPU.
            RouteRequestPlus requests[] = {
                {"__ZN26AMDRadeonX6000_AMDHardware17dumpASICHangStateEb", wrapDumpAsicHangState,
                    this->orgResetProbes[0]},
                {"__ZN26AMDRadeonX6000_AMDHardware13resetHardwareEjPj", wrapResetHardware,
                    this->orgResetProbes[1]},
                {"__ZN29AMDRadeonX6000_AMDSWScheduler13signalTimeoutEmj", wrapSignalTimeout,
                    this->orgResetProbes[2]},
            };

            UInt32 probeMask = 0;
            for (size_t index = 0; index < arrsize(requests); index += 1) {
                if (requests[index].route(patcher, id, slide, size)) { probeMask |= 1U << index; }
            }
            gfxDiag->record(GfxDiagTag::Boot, 0x2000, probeMask, 0);
            SYSLOG("X6000", "Reset probe route mask: 0x%X", probeMask);

            RouteRequestPlus queueRequests[] = {
                {"__ZN27AMDRadeonX6000_AMDHWChannel19submitCommandBufferEP30AMD_SUBMIT_COMMAND_BUFFER_INFO",
                    wrapChannelSubmit, this->orgQueueProbes[0]},
                {"__ZN27AMDRadeonX6000_AMDHWChannel26timeStampInterruptCallbackEP8OSObjectPv",
                    wrapChannelComplete, this->orgQueueProbes[1]},
                {"__ZN26AMDRadeonX6000_AMDHardware22signalGPUWorkSubmittedEv", wrapWorkSubmitted,
                    this->orgQueueProbes[2]},
            };
            UInt32 queueMask = 0;
            for (size_t index = 0; index < arrsize(queueRequests); index += 1) {
                if (queueRequests[index].route(patcher, id, slide, size)) { queueMask |= 1U << index; }
            }
            gfxDiag->record(GfxDiagTag::Boot, 0x3000, queueMask, 0);
            SYSLOG("X6000", "Queue probe route mask: 0x%X", queueMask);

            RouteRequestPlus mapRequest {"__ZN28AMDRadeonX6000_IAMDHWChannel13mapCmdBuffersEP18AMD_COMMAND_BUFFERjP13AMD_MAPPED_CB",
                wrapMapCmdBuffers, this->orgMapCmdBuffers};
            const auto mapInstalled = mapRequest.route(patcher, id, slide, size);
            if (!mapInstalled) { patcher.clearError(); }
            gfxDiag->record(GfxDiagTag::Boot, 0x5001, mapInstalled ? 1 : 0, 0);

            installExecutionPointLocator(patcher, id);
        }

#endif    // NOOTRX_GFX_DIAG

        return true;
    }

    return false;
}

IOReturn X6000::wrapGetHWInfo(IOService *accelVideoCtx, void *hwInfo) {
    auto ret = FunctionCast(wrapGetHWInfo, callback->orgGetHWInfo)(accelVideoCtx, hwInfo);
    getMember<UInt16>(hwInfo, 0x4) = NootRXMain::callback->attributes.isNavi21() ? 0x73BF : 0x73FF;
    return ret;
}

#if NOOTRX_GFX_DIAG

// Records one reset-path probe event and asks for an asynchronous ring dump.
UInt64 X6000::runResetProbe(UInt32 probe, UInt64 a0, UInt64 a1, UInt64 a2, UInt64 a3, UInt64 a4, UInt64 a5) {
    auto *diag = NootRXMain::callback->getGfxDiag();
    diag->record(GfxDiagTag::ResetEvent, probe, static_cast<UInt32>(a0), static_cast<UInt32>(a1));
    // The hang state must be sampled before the driver's own dump/reset touches the GPU.
    if (probe == 0) {
        // Bracket the driver's hang-register capture so the next report can distinguish
        // a persistent stall from a state sampled only after reset handling began.
        diag->sampleProgress(0);
        captureHangRegisters();
        diag->sampleProgress(1);
    }
    diag->requestDump();

    const auto original = callback->orgResetProbes[probe];
    if (original == 0) { return 0; }

    typedef UInt64 (*ResetProbeFunc)(UInt64, UInt64, UInt64, UInt64, UInt64, UInt64);
    return reinterpret_cast<ResetProbeFunc>(original)(a0, a1, a2, a3, a4, a5);
}

UInt64 X6000::wrapDumpAsicHangState(UInt64 a0, UInt64 a1, UInt64 a2, UInt64 a3, UInt64 a4, UInt64 a5) {
    return runResetProbe(0, a0, a1, a2, a3, a4, a5);
}

UInt64 X6000::wrapResetHardware(UInt64 a0, UInt64 a1, UInt64 a2, UInt64 a3, UInt64 a4, UInt64 a5) {
    return runResetProbe(1, a0, a1, a2, a3, a4, a5);
}

UInt64 X6000::wrapSignalTimeout(UInt64 a0, UInt64 a1, UInt64 a2, UInt64 a3, UInt64 a4, UInt64 a5) {
    return runResetProbe(2, a0, a1, a2, a3, a4, a5);
}

// Feeds one queue probe into the busy/idle tracker and forwards all argument registers.
UInt64 X6000::runQueueProbe(UInt32 probe, UInt64 a0, UInt64 a1, UInt64 a2, UInt64 a3, UInt64 a4, UInt64 a5) {
    auto *diag = NootRXMain::callback->getGfxDiag();
    if (probe == 0) {
        diag->channelSubmit(a0);
        auto *channel = reinterpret_cast<UInt8 *>(a0);
        if (channel != nullptr) {
            const auto submitted = *reinterpret_cast<UInt32 *>(channel + GfxDiagPolicy::HwChannelSubmittedOffset);
            const auto completed = *reinterpret_cast<UInt32 *>(channel + GfxDiagPolicy::HwChannelCompletedOffset);
            const auto timestamp = a1 != 0 ?
                *reinterpret_cast<UInt32 *>(a1 + GfxDiagPolicy::SubmitInfoTimestampOffset) : submitted;
            diag->recordQueueAnchor(0, 0, timestamp, submitted, completed);
        }
    } else if (probe == 1) {
        diag->channelComplete(a0);
        auto *channel = reinterpret_cast<UInt8 *>(a0);
        if (channel != nullptr) {
            const auto submitted = *reinterpret_cast<UInt32 *>(channel + GfxDiagPolicy::HwChannelSubmittedOffset);
            const auto completed = *reinterpret_cast<UInt32 *>(channel + GfxDiagPolicy::HwChannelCompletedOffset);
            diag->recordQueueAnchor(1, 0, completed, submitted, completed);
        }
    } else {
        diag->noteWorkSubmitted();
    }

    const auto original = callback->orgQueueProbes[probe];
    if (original == 0) { return 0; }

    typedef UInt64 (*QueueProbeFunc)(UInt64, UInt64, UInt64, UInt64, UInt64, UInt64);
    return reinterpret_cast<QueueProbeFunc>(original)(a0, a1, a2, a3, a4, a5);
}

UInt64 X6000::wrapChannelSubmit(UInt64 a0, UInt64 a1, UInt64 a2, UInt64 a3, UInt64 a4, UInt64 a5) {
    return runQueueProbe(0, a0, a1, a2, a3, a4, a5);
}

UInt64 X6000::wrapChannelComplete(UInt64 a0, UInt64 a1, UInt64 a2, UInt64 a3, UInt64 a4, UInt64 a5) {
    return runQueueProbe(1, a0, a1, a2, a3, a4, a5);
}

UInt64 X6000::wrapWorkSubmitted(UInt64 a0, UInt64 a1, UInt64 a2, UInt64 a3, UInt64 a4, UInt64 a5) {
    return runQueueProbe(2, a0, a1, a2, a3, a4, a5);
}

UInt64 X6000::wrapMapCmdBuffers(UInt64 a0, UInt64 a1, UInt64 a2, UInt64 a3, UInt64 a4, UInt64 a5) {
    (void)a3;
    (void)a4;
    (void)a5;
    const auto original = callback->orgMapCmdBuffers;
    typedef void (*MapFunc)(UInt64, UInt32, UInt64);
    // The resolved symbol is a void-style helper with ABI (commandBuffer, count, mappedArray).
    // The caller ignores RAX, so never use the undefined return register as a success flag.
    if (original != 0) { reinterpret_cast<MapFunc>(original)(a0, static_cast<UInt32>(a1), a2); }
    if (a1 == 1 && isKernelVirtualAddress(a2) && isKernelVirtualAddress(a0)) {
        auto *mapped = reinterpret_cast<UInt64 *>(a2);
        auto *buffer = reinterpret_cast<UInt8 *>(a0);
        if (isKernelVirtualAddress(mapped[0])) {
            const auto size = *reinterpret_cast<UInt32 *>(buffer + 0x4);
            const auto address = *reinterpret_cast<UInt64 *>(buffer + 0x10);
            const auto count = size > GfxDiagPolicy::CommandCaptureMaxDwords ?
                GfxDiagPolicy::CommandCaptureMaxDwords : size;
            captureMappedCommand(address, size, mapped[0], count);
        }
    }
    return 0;
}

void X6000::captureMappedCommand(UInt64 gpuAddress, UInt32 sizeDwords, UInt64 mappedAddress, UInt32 count) {
    auto *diag = NootRXMain::callback->getGfxDiag();
    if (diag == nullptr || mappedAddress == 0 || count == 0) { return; }
    const auto ibBase = (static_cast<UInt64>(NootRXMain::callback->readReg32(mmCP_IB1_BASE_HI) & 0xFFFF) << 32) |
        NootRXMain::callback->readReg32(mmCP_IB1_BASE_LO);
    if (ibBase != gpuAddress) { return; }
    const auto bufSize = NootRXMain::callback->readReg32(mmCP_IB1_CMD_BUFSZ);
    const auto remain = NootRXMain::callback->readReg32(mmCP_IB1_BUFSZ_REMAIN);
    const auto consumed = bufSize >= remain ? bufSize - remain : 0;
    diag->storeCommandCapture(gpuAddress, sizeDwords, bufSize, remain, consumed, mappedAddress,
        reinterpret_cast<const UInt32 *>(mappedAddress), count);
}

void X6000::captureHangRegisters() {
    auto *diag = NootRXMain::callback->getGfxDiag();
    const auto *list = diag->getHangRegisterList();
    const auto count = diag->getHangRegisterCount();
    if (list == nullptr || count == 0) {
        diag->record(GfxDiagTag::HangRegister, 0xFFFFFFFFU, 0, 0);
        return;
    }

    // Each entry is {segment, offset}; only the two GC segments are expected, others are skipped.
    for (UInt32 index = 0; index < count; index += 1) {
        const auto segment = list[index * 2];
        const auto offset = list[index * 2 + 1];
        if (segment >= arrsize(GcSegmentBase)) { continue; }
        const auto reg = GcSegmentBase[segment] + offset;
        diag->record(GfxDiagTag::HangRegister, index, reg, NootRXMain::callback->readReg32(reg));
    }
}

void X6000::sampleProgress(GfxDiag *diag, UInt32 sampleId, UInt32 reason) {
    if (diag == nullptr) { return; }
    captureProgressSnapshot(diag, sampleId, reason == 3 ? GfxDiagPolicy::LightProgressRegisterCount :
        GfxDiagPolicy::FullProgressRegisterCount);
}

void X6000::captureProgressSnapshot(GfxDiag *diag, UInt32 sampleId, UInt32 registerLimit) {
    // These registers form one causal sample: ring movement, IB consumption, parser
    // positions, CP backpressure, and the top-level GRBM busy state.
    static constexpr UInt32 registers[] = {
        mmCP_IB1_BASE_LO, mmCP_IB1_BASE_HI, mmCP_IB1_CMD_BUFSZ, mmCP_IB1_BUFSZ_REMAIN,
        mmCP_RB0_RPTR, mmCP_RB0_WPTR, mmCP_PFP_INSTR_PNTR, mmCP_ME_INSTR_PNTR,
        mmCP_STALLED_STAT1, mmCP_STALLED_STAT2, mmCP_STALLED_STAT3, mmCP_BUSY_STAT,
        mmCP_STAT, mmCP_CPF_STATUS, mmGRBM_STATUS, mmGRBM_STATUS2,
    };
    const auto count = registerLimit < arrsize(registers) ? registerLimit : static_cast<UInt32>(arrsize(registers));
    for (UInt32 index = 0; index < count; index += 1) {
        diag->record(GfxDiagTag::ProgressSample, sampleId, registers[index],
            NootRXMain::callback->readReg32(registers[index]));
    }
}

void X6000::installExecutionPointLocator(KernelPatcher &patcher, size_t id) {
    auto *diag = NootRXMain::callback->getGfxDiag();
    auto vtable = patcher.solveSymbol(id, "__ZTV33AMDRadeonX6000_AMDNavi23PM4Engine");
    if (vtable == 0) {
        patcher.clearError();
        diag->record(GfxDiagTag::Boot, 0x4000, 0, 1);
        SYSLOG("X6000", "Execution point locator: Navi23 PM4 engine vtable not found");
        return;
    }

    // Only replace the slot when it still holds the known "return -1" stub of this build.
    auto *slot = reinterpret_cast<UInt64 *>(vtable + kExecutionPointVtableOffset);
    const auto *current = reinterpret_cast<const UInt8 *>(*slot);
    if (current == nullptr || memcmp(current, kExecutionPointStub, sizeof(kExecutionPointStub)) != 0) {
        diag->record(GfxDiagTag::Boot, 0x4000, 0, 2);
        SYSLOG("X6000", "Execution point locator: unexpected slot contents, left untouched");
        return;
    }

    if (MachInfo::setKernelWriting(true, KernelPatcher::kernelWriteLock) != KERN_SUCCESS) {
        diag->record(GfxDiagTag::Boot, 0x4000, 0, 3);
        SYSLOG("X6000", "Execution point locator: kernel writing unavailable");
        return;
    }
    *slot = reinterpret_cast<UInt64>(wrapGetExecutionPoint);
    MachInfo::setKernelWriting(false, KernelPatcher::kernelWriteLock);

    diag->record(GfxDiagTag::Boot, 0x4000, 1, 0);
    SYSLOG("X6000", "Execution point locator installed");
}

UInt32 X6000::wrapGetExecutionPoint(void *, void *, UInt64 gpuAddress, UInt32 sizeDwords) {
    auto *main = NootRXMain::callback;
    const UInt64 ibBase = (static_cast<UInt64>(main->readReg32(mmCP_IB1_BASE_HI) & 0xFFFF) << 32) |
                          main->readReg32(mmCP_IB1_BASE_LO);
    const auto bufSize = main->readReg32(mmCP_IB1_CMD_BUFSZ);
    const auto remain = main->readReg32(mmCP_IB1_BUFSZ_REMAIN);
    const UInt32 consumed = bufSize >= remain ? bufSize - remain : 0;

    // Only the buffer CP is executing right now gets a position; every other buffer keeps the
    // driver's original "no execution point" behaviour.
    const bool match = ibBase == gpuAddress && bufSize == sizeDwords && consumed <= sizeDwords;
    main->getGfxDiag()->record(GfxDiagTag::ExecutionPoint, consumed, sizeDwords, static_cast<UInt32>(gpuAddress),
        match ? 1 : 0);
    return match ? consumed : 0xFFFFFFFFU;
}

#endif    // NOOTRX_GFX_DIAG
