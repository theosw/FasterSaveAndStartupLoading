#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "logger.h"
#include "matcher_utils.h"
#include "skse_abi.h"

#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace plo::hook
{
    class TrampolinePool
    {
    public:
        void Initialize(const skse::SKSEInterface* skse)
        {
            std::lock_guard lock(m_mutex);
            if (!skse) return;
            m_handle = skse->GetPluginHandle();
            m_tramp = static_cast<skse::SKSETrampolineInterface*>(
                skse->QueryInterface(skse::kInterface_Trampoline));
        }

        // Allocates executable memory within +/-2 GiB of nearAddr for rel32 jumps/calls.
        // Prefers SKSE's branch pool, falling back to a private 64 KiB page if exhausted.
        std::uint8_t* AllocNear(std::uintptr_t nearAddr, std::size_t size)
        {
            if (size == 0) return nullptr;
            const std::size_t aligned = (size + 15u) & ~std::size_t{ 15u };

            std::lock_guard lock(m_mutex);

            if (m_tramp && m_tramp->AllocateFromBranchPool) {
                auto* p = static_cast<std::uint8_t*>(m_tramp->AllocateFromBranchPool(m_handle, aligned));
                if (p) {
                    const std::intptr_t d =
                        reinterpret_cast<std::intptr_t>(p) - static_cast<std::intptr_t>(nearAddr);
                    if (d >= INT32_MIN + 0x1000 && d <= INT32_MAX - 0x1000) {
                        return p;
                    }
                }
            }

            // Try existing private slabs first.
            for (auto& slab : m_slabs) {
                if (slab.used + aligned > slab.size) continue;
                std::uint8_t* cand = slab.base + slab.used;
                const std::intptr_t d =
                    reinterpret_cast<std::intptr_t>(cand) - static_cast<std::intptr_t>(nearAddr);
                if (d >= INT32_MIN + 0x1000 && d <= INT32_MAX - 0x1000) {
                    slab.used += aligned;
                    return cand;
                }
            }

            // Allocate a fresh 64 KiB executable slab near nearAddr.
            constexpr std::size_t kSlabSize = 65536;
            const std::uintptr_t lo =
                (nearAddr > 0x70000000ull) ? (nearAddr - 0x70000000ull) : 0x10000ull;
            const std::uintptr_t hi = nearAddr + 0x70000000ull;

            auto tryAllocRange = [&](std::uintptr_t start, std::uintptr_t end) -> std::uint8_t* {
                std::uintptr_t cur = (start + 0xFFFFull) & ~std::uintptr_t{ 0xFFFFull };
                while (cur < end) {
                    MEMORY_BASIC_INFORMATION mbi{};
                    if (VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) == 0) {
                        break;
                    }
                    const std::uintptr_t regionEnd =
                        reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
                    if (mbi.State == MEM_FREE && mbi.RegionSize >= kSlabSize) {
                        const std::uintptr_t base =
                            (std::max(cur, reinterpret_cast<std::uintptr_t>(mbi.BaseAddress)) + 0xFFFFull) &
                            ~std::uintptr_t{ 0xFFFFull };
                        if (base + kSlabSize <= regionEnd) {
                            void* mem = VirtualAlloc(
                                reinterpret_cast<void*>(base), kSlabSize,
                                MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
                            if (mem) {
                                auto* b = static_cast<std::uint8_t*>(mem);
                                m_slabs.push_back({ b, kSlabSize, aligned });
                                return b;
                            }
                        }
                    }
                    if (regionEnd <= cur) break;
                    cur = (regionEnd + 0xFFFFull) & ~std::uintptr_t{ 0xFFFFull };
                }
                return nullptr;
            };

            if (auto* p = tryAllocRange(nearAddr, hi)) return p;
            return tryAllocRange(lo, nearAddr);
        }

        std::uint8_t* WriteAbsJumpStub(std::uintptr_t nearAddr, const void* targetFn)
        {
            std::uint8_t* stub = AllocNear(nearAddr, 14);
            if (!stub) return nullptr;
            WriteAbsJump(stub, reinterpret_cast<std::uintptr_t>(targetFn));
            FlushInstructionCache(GetCurrentProcess(), stub, 14);
            return stub;
        }

        static void WriteAbsJump(std::uint8_t* dst, std::uintptr_t targetAddr) noexcept
        {
            static constexpr std::uint8_t kJmp[6] = { 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00 };
            std::memcpy(dst, kJmp, 6);
            std::memcpy(dst + 6, &targetAddr, 8);
        }

        // Allocates a non-executable PAGE_READWRITE 4 KiB page within +/-2 GiB of nearAddr
        // for RIP-relative data flags (W^X clean).
        static std::uint8_t* AllocNearbyRWPage(std::uintptr_t nearAddr)
        {
            constexpr std::size_t kPageSize = 4096;
            const std::uintptr_t lo =
                (nearAddr > 0x70000000ull) ? (nearAddr - 0x70000000ull) : 0x10000ull;
            const std::uintptr_t hi = nearAddr + 0x70000000ull;

            auto tryRange = [&](std::uintptr_t start, std::uintptr_t end) -> std::uint8_t* {
                std::uintptr_t cur = (start + 0xFFFFull) & ~std::uintptr_t{ 0xFFFFull };
                while (cur < end) {
                    MEMORY_BASIC_INFORMATION mbi{};
                    if (VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) == 0) {
                        break;
                    }
                    const std::uintptr_t regionEnd =
                        reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
                    if (mbi.State == MEM_FREE && mbi.RegionSize >= kPageSize) {
                        const std::uintptr_t base =
                            (std::max(cur, reinterpret_cast<std::uintptr_t>(mbi.BaseAddress)) + 0xFFFFull) &
                            ~std::uintptr_t{ 0xFFFFull };
                        if (base + kPageSize <= regionEnd) {
                            void* mem = VirtualAlloc(
                                reinterpret_cast<void*>(base), kPageSize,
                                MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
                            if (mem) {
                                return static_cast<std::uint8_t*>(mem);
                            }
                        }
                    }
                    if (regionEnd <= cur) break;
                    cur = (regionEnd + 0xFFFFull) & ~std::uintptr_t{ 0xFFFFull };
                }
                return nullptr;
            };

            if (auto* p = tryRange(nearAddr, hi)) return p;
            return tryRange(lo, nearAddr);
        }

    private:
        struct Slab
        {
            std::uint8_t* base = nullptr;
            std::size_t size = 0;
            std::size_t used = 0;
        };

        std::mutex m_mutex;
        skse::PluginHandle m_handle = 0;
        skse::SKSETrampolineInterface* m_tramp = nullptr;
        std::vector<Slab> m_slabs;
    };

    inline TrampolinePool& GlobalPool()
    {
        // Intentionally leaked singleton so ExitProcess never destroys live trampoline metadata.
        static auto* pool = new TrampolinePool();
        return *pool;
    }

    // Installs a 5-byte E9 prologue detour on an unhooked function with a verified non-RIP-relative prologue.
    // Returns false without patching if the prologue is already hooked or unexpected.
    template <class FnT>
    bool InstallPrologueDetour(
        const char* label,
        std::uintptr_t targetAddr,
        FnT hookFn,
        FnT& outOrig,
        std::size_t maxScanLen = 16)
    {
        outOrig = nullptr;
        auto* dst = reinterpret_cast<std::uint8_t*>(targetAddr);
        const std::size_t stolen = match::MeasureSafePrologueLen(dst, maxScanLen);
        if (stolen < 5 || stolen > 16) {
            Log("[Detour] %s at 0x%llX: prologue not safely detourable (already hooked or unrecognized bytes %02X %02X %02X %02X %02X)",
                label, static_cast<unsigned long long>(targetAddr),
                dst[0], dst[1], dst[2], dst[3], dst[4]);
            return false;
        }

        // Build trampoline: [stolen original bytes] + [abs jump to targetAddr + stolen]
        std::uint8_t* origTramp = GlobalPool().AllocNear(targetAddr, stolen + 14);
        std::uint8_t* hookStub = GlobalPool().WriteAbsJumpStub(targetAddr, reinterpret_cast<const void*>(hookFn));
        if (!origTramp || !hookStub) {
            Log("[Detour] %s: trampoline allocation failed", label);
            return false;
        }

        std::memcpy(origTramp, dst, stolen);
        TrampolinePool::WriteAbsJump(origTramp + stolen, targetAddr + stolen);
        FlushInstructionCache(GetCurrentProcess(), origTramp, stolen + 14);

        const std::intptr_t delta =
            reinterpret_cast<std::intptr_t>(hookStub) - static_cast<std::intptr_t>(targetAddr + 5);
        if (delta < INT32_MIN || delta > INT32_MAX) {
            Log("[Detour] %s: hook stub out of rel32 range", label);
            return false;
        }

        outOrig = reinterpret_cast<FnT>(origTramp);
        // Publish outOrig before committing the jump so any thread entering the hook sees a valid trampoline.
        std::atomic_thread_fence(std::memory_order_release);

        const std::size_t protLen = (stolen < 8u) ? 8u : stolen;
        DWORD oldProtect = 0;
        if (!VirtualProtect(dst, protLen, PAGE_EXECUTE_READWRITE, &oldProtect)) {
            outOrig = nullptr;
            Log("[Detour] %s: VirtualProtect failed (%lu)", label, GetLastError());
            return false;
        }

        // Commit the 5-byte E9 rel32 (and NOP padding within the first 8 bytes) via a single 8-byte atomic store.
        std::uint8_t patch8[8]{};
        std::memcpy(patch8, dst, 8);
        patch8[0] = 0xE9;
        const auto rel32 = static_cast<std::int32_t>(delta);
        std::memcpy(patch8 + 1, &rel32, sizeof(rel32));
        for (std::size_t i = 5; i < stolen && i < 8; ++i) {
            patch8[i] = 0x90;
        }
        LONGLONG oldQ = 0;
        LONGLONG newQ = 0;
        std::memcpy(&oldQ, dst, 8);
        std::memcpy(&newQ, patch8, 8);
        const LONGLONG prev = InterlockedCompareExchange64(reinterpret_cast<volatile LONGLONG*>(dst), newQ, oldQ);
        if (prev != oldQ) {
            DWORD ignored = 0;
            VirtualProtect(dst, protLen, oldProtect, &ignored);
            outOrig = nullptr;
            Log("[Detour] %s: concurrent modification detected during atomic patch", label);
            return false;
        }
        for (std::size_t i = 8; i < stolen; ++i) {
            dst[i] = 0x90;
        }
        DWORD ignored = 0;
        VirtualProtect(dst, protLen, oldProtect, &ignored);
        FlushInstructionCache(GetCurrentProcess(), dst, protLen);
        return true;
    }

    // Wraps a 5-byte E8 direct call site after verifying it still calls expectedTargetAddr.
    template <class FnT>
    bool PatchDirectCallSite(
        const char* label,
        std::uintptr_t callSiteAddr,
        std::uintptr_t expectedTargetAddr,
        FnT hookFn)
    {
        auto* site = reinterpret_cast<std::uint8_t*>(callSiteAddr);
        if (site[0] != 0xE8) {
            Log("[Detour] %s: call site 0x%llX is not E8 (got 0x%02X)",
                label, static_cast<unsigned long long>(callSiteAddr), site[0]);
            return false;
        }
        const std::uintptr_t curTarget = match::DecodeRel32(callSiteAddr + 5, site + 1);
        if (curTarget != expectedTargetAddr) {
            Log("[Detour] %s: call site 0x%llX already redirected (0x%llX != 0x%llX)",
                label, static_cast<unsigned long long>(callSiteAddr),
                static_cast<unsigned long long>(curTarget),
                static_cast<unsigned long long>(expectedTargetAddr));
            return false;
        }

        std::uint8_t* stub = GlobalPool().WriteAbsJumpStub(callSiteAddr, reinterpret_cast<const void*>(hookFn));
        if (!stub) {
            Log("[Detour] %s: branch stub alloc failed", label);
            return false;
        }
        const std::intptr_t delta =
            reinterpret_cast<std::intptr_t>(stub) - static_cast<std::intptr_t>(callSiteAddr + 5);
        if (delta < INT32_MIN || delta > INT32_MAX) {
            Log("[Detour] %s: branch stub out of rel32 range", label);
            return false;
        }

        DWORD oldProtect = 0;
        if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &oldProtect)) {
            Log("[Detour] %s: VirtualProtect failed (%lu)", label, GetLastError());
            return false;
        }
        const auto rel32 = static_cast<std::int32_t>(delta);
        std::memcpy(site + 1, &rel32, sizeof(rel32));
        DWORD ignored = 0;
        VirtualProtect(site, 5, oldProtect, &ignored);
        FlushInstructionCache(GetCurrentProcess(), site, 5);
        return true;
    }
}  // namespace plo::hook
