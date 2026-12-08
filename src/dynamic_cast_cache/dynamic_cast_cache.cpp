#include "dynamic_cast_cache.h"

#include "../common/logger.h"
#include "../common/pe_utils.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

namespace plo::dyncast
{
    namespace
    {
        using RTDynamicCastFn = void*(__cdecl*)(
            void* inptr, LONG vfDelta, void* srcType, void* targetType, BOOL isReference);

        RTDynamicCastFn o_RTDynamicCast = nullptr;
        void** g_iatSlot = nullptr;
        Config g_cfg{};
        std::atomic<bool> g_installed{ false };
        std::atomic<bool> g_active{ false };
        std::atomic<bool> g_iatRestored{ false };
        std::uintptr_t g_exeBase = 0;
        std::uintptr_t g_exeEnd = 0;
        bool g_samplePow2 = true;
        std::uint64_t g_sampleMask = 1023;

        struct DynCastSlot
        {
            const void* vtable = nullptr;
            const void* srcType = nullptr;
            const void* targetType = nullptr;
            LONG vfDelta = 0;
            std::uint32_t isNull = 0;
            std::intptr_t delta = 0;
        };
        static_assert(sizeof(DynCastSlot) == 40);

        constexpr std::size_t kSlots = 4096;

        struct DynCastTls
        {
            DynCastSlot slots[kSlots]{};
            std::uint64_t calls = 0;
            std::uint64_t hits = 0;
            std::uint64_t misses = 0;
        };
        thread_local DynCastTls t_cache{};

        std::atomic<std::uint64_t> g_hitsAgg{ 0 };
        std::atomic<std::uint64_t> g_missesAgg{ 0 };
        std::atomic<std::uint64_t> g_externalVtBypass{ 0 };
        std::atomic<std::uint64_t> g_checks{ 0 };
        std::atomic<std::uint64_t> g_mismatches{ 0 };

        inline bool ShouldSample(std::uint64_t n) noexcept
        {
            if (n <= static_cast<std::uint64_t>(g_cfg.compareFirst)) return true;
            if (g_cfg.sampleEvery <= 0) return false;
            return g_samplePow2 ? ((n & g_sampleMask) == 0ull)
                                : ((n % static_cast<std::uint64_t>(g_cfg.sampleEvery)) == 0ull);
        }

        inline bool IsExeAddress(const void* p) noexcept
        {
            const auto addr = reinterpret_cast<std::uintptr_t>(p);
            return addr >= g_exeBase && addr < g_exeEnd;
        }

        struct RttiCompleteObjectLocator
        {
            std::uint32_t signature;   // 1 = COL_SIG_REV1 (x64)
            std::uint32_t offset;
            std::uint32_t cdOffset;    // nonzero => per-object construction displacement; do NOT cache
            std::int32_t pTypeDescriptor;
            std::int32_t pClassDescriptor;
            std::int32_t pSelf;
        };

        struct RttiClassHierarchyDescriptor
        {
            std::uint32_t signature;
            std::uint32_t attributes;  // bit 1 (0x02) = virtual inheritance
            std::uint32_t numBaseClasses;
            std::int32_t pBaseClassArray;
        };

        // Called on cache miss only (zero overhead on hits).
        // Ensures the complete-object locator has cdOffset == 0 and no virtual-base dynamic displacement.
        bool IsCacheableExeVtable(const void* vtable) noexcept
        {
            const auto vtAddr = reinterpret_cast<std::uintptr_t>(vtable);
            if (vtAddr < g_exeBase + sizeof(void*) || vtAddr >= g_exeEnd) return false;
            __try {
                const auto* col = reinterpret_cast<const RttiCompleteObjectLocator* const*>(vtable)[-1];
                const auto colAddr = reinterpret_cast<std::uintptr_t>(col);
                if (colAddr < g_exeBase || colAddr + sizeof(RttiCompleteObjectLocator) > g_exeEnd) return false;
                if (col->signature != 1u || col->cdOffset != 0u) return false;
                if (col->pClassDescriptor <= 0) return false;
                const std::uintptr_t chdAddr = g_exeBase + static_cast<std::uint32_t>(col->pClassDescriptor);
                if (chdAddr < g_exeBase || chdAddr + sizeof(RttiClassHierarchyDescriptor) > g_exeEnd) return false;
                const auto* chd = reinterpret_cast<const RttiClassHierarchyDescriptor*>(chdAddr);
                // Skip virtual inheritance hierarchies where vbtable-dependent displacements can vary.
                if ((chd->attributes & 0x02u) != 0u) return false;
                return true;
            } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION
                            ? EXCEPTION_EXECUTE_HANDLER
                            : EXCEPTION_CONTINUE_SEARCH) {
                return false;
            }
        }

        void RestoreIatSlotIfOwned(const char* reason) noexcept;

        void* __cdecl Hook_RTDynamicCast(
            void* inptr, LONG vfDelta, void* srcType, void* targetType, BOOL isReference)
        {
            if (!inptr) {
                return isReference ? o_RTDynamicCast(inptr, vfDelta, srcType, targetType, isReference) : nullptr;
            }
            if (!g_active.load(std::memory_order_acquire)) {
                return o_RTDynamicCast(inptr, vfDelta, srcType, targetType, isReference);
            }

            // Guard the vtable dereference with SEH matching MSVC's __RTDynamicCast so bad/dangling
            // pointers delegate to VCRUNTIME140!__RTDynamicCast (preserving __non_rtti_object throws).
            const void* vtable = nullptr;
            if (!TryReadVtable(inptr, &vtable)) {
                return o_RTDynamicCast(inptr, vfDelta, srcType, targetType, isReference);
            }
            // Restrict caching to vtables inside SkyrimSE.exe so unloaded DLL vtable reuse is impossible.
            if (!IsExeAddress(vtable)) {
                g_externalVtBypass.fetch_add(1, std::memory_order_relaxed);
                return o_RTDynamicCast(inptr, vfDelta, srcType, targetType, isReference);
            }

            const std::uint64_t h =
                ((reinterpret_cast<std::uintptr_t>(vtable) >> 4) * 0x9E3779B97F4A7C15ULL) ^
                ((reinterpret_cast<std::uintptr_t>(srcType) >> 4) * 0x517CC1B727220A95ULL) ^
                ((reinterpret_cast<std::uintptr_t>(targetType) >> 4) * 0x94D049BB133111EBULL) ^
                (static_cast<std::uint64_t>(static_cast<std::uint32_t>(vfDelta)) * 0xBF58476D1CE4E5B9ULL);
            DynCastSlot& slot = t_cache.slots[(h ^ (h >> 28)) & (kSlots - 1u)];
            const std::uint64_t n = ++t_cache.calls;

            if (slot.vtable == vtable && slot.srcType == srcType &&
                slot.targetType == targetType && slot.vfDelta == vfDelta) {
                ++t_cache.hits;
                if ((t_cache.hits & 4095u) == 0u) {
                    g_hitsAgg.fetch_add(4096u, std::memory_order_relaxed);
                }

                if (slot.isNull) {
                    if (isReference) {
                        return o_RTDynamicCast(inptr, vfDelta, srcType, targetType, isReference);
                    }
                    if (ShouldSample(n)) {
                        void* truth = o_RTDynamicCast(inptr, vfDelta, srcType, targetType, isReference);
                        g_checks.fetch_add(1, std::memory_order_relaxed);
                        if (truth != nullptr) {
                            g_mismatches.fetch_add(1, std::memory_order_relaxed);
                            if (g_active.exchange(false, std::memory_order_acq_rel)) {
                                Log("[DynamicCastCache] MISMATCH (null): vt=%p src=%p dst=%p truth=%p; disabling",
                                    vtable, srcType, targetType, truth);
                                RestoreIatSlotIfOwned("mismatch");
                            }
                            return truth;
                        }
                    }
                    return nullptr;
                }

                void* fastRes = static_cast<std::uint8_t*>(inptr) + slot.delta;
                if (ShouldSample(n)) {
                    void* truth = o_RTDynamicCast(inptr, vfDelta, srcType, targetType, isReference);
                    g_checks.fetch_add(1, std::memory_order_relaxed);
                    if (truth != fastRes) {
                        g_mismatches.fetch_add(1, std::memory_order_relaxed);
                        if (g_active.exchange(false, std::memory_order_acq_rel)) {
                            Log("[DynamicCastCache] MISMATCH: vt=%p src=%p dst=%p fast=%p truth=%p; disabling",
                                vtable, srcType, targetType, fastRes, truth);
                            RestoreIatSlotIfOwned("mismatch");
                        }
                        return truth;
                    }
                }
                return fastRes;
            }

            ++t_cache.misses;
            g_missesAgg.fetch_add(1, std::memory_order_relaxed);
            void* res = o_RTDynamicCast(inptr, vfDelta, srcType, targetType, isReference);
            if (IsCacheableExeVtable(vtable)) {
                slot.vtable = vtable;
                slot.srcType = srcType;
                slot.targetType = targetType;
                slot.vfDelta = vfDelta;
                slot.isNull = (res == nullptr) ? 1u : 0u;
                slot.delta = res ? (static_cast<std::uint8_t*>(res) - static_cast<std::uint8_t*>(inptr)) : 0;
            }
            return res;
        }

        bool AtomicPatchSlot(void** slot, void* newVal, void* expectedVal) noexcept
        {
            DWORD oldProtect = 0;
            if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProtect)) {
                return false;
            }
            void* prev = InterlockedCompareExchangePointer(slot, newVal, expectedVal);
            DWORD ignored = 0;
            VirtualProtect(slot, sizeof(void*), oldProtect, &ignored);
            return prev == expectedVal;
        }

        void RestoreIatSlotIfOwned(const char* reason) noexcept
        {
            if (!g_iatSlot || !o_RTDynamicCast) return;
            if (g_iatRestored.exchange(true, std::memory_order_acq_rel)) return;
            const bool restored = AtomicPatchSlot(
                g_iatSlot,
                reinterpret_cast<void*>(o_RTDynamicCast),
                reinterpret_cast<void*>(&Hook_RTDynamicCast));
            Log("[DynamicCastCache] %s: %s",
                reason,
                restored ? "IAT slot restored to VCRUNTIME140!__RTDynamicCast"
                         : "IAT slot modified by another module; staying in pass-through mode");
        }
    }  // namespace

    bool TryReadVtable(const void* inptr, const void** outVtable) noexcept
    {
        __try {
            *outVtable = *reinterpret_cast<const void* const*>(inptr);
            return true;
        } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION
                        ? EXCEPTION_EXECUTE_HANDLER
                        : EXCEPTION_CONTINUE_SEARCH) {
            return false;
        }
    }

    void Install(const Config& cfg)
    {
        g_cfg = cfg;
        if (g_cfg.compareFirst < 0) g_cfg.compareFirst = 0;
        if (g_cfg.sampleEvery < 0) g_cfg.sampleEvery = 0;
        if (g_cfg.sampleEvery > 0) {
            const auto s = static_cast<std::uint64_t>(g_cfg.sampleEvery);
            g_samplePow2 = (s & (s - 1ull)) == 0ull;
            g_sampleMask = s - 1ull;
        } else {
            g_samplePow2 = false;
            g_sampleMask = 0;
        }

        if (!g_cfg.enabled) {
            Log("[DynamicCastCache] Enabled=0 in INI: nothing installed");
            return;
        }
        if (g_installed.load(std::memory_order_acquire)) return;

        auto* exeBase = reinterpret_cast<std::uint8_t*>(GetModuleHandleW(nullptr));
        const auto* nt = pe::GetNtHeaders(exeBase);
        if (!nt) {
            Log("[DynamicCastCache] [warn] invalid PE headers: skipped");
            return;
        }
        g_exeBase = reinterpret_cast<std::uintptr_t>(exeBase);
        g_exeEnd = g_exeBase + nt->OptionalHeader.SizeOfImage;

        const pe::ImportScanResult scan = pe::ScanImports(exeBase);
        if (!scan.ok) {
            Log("[DynamicCastCache] [warn] PE import scan failed (%s): skipped", scan.diagnostic.c_str());
            return;
        }

        void** iatSlot = nullptr;
        std::string importDll;
        for (const auto& imp : scan.entries) {
            if (imp.funcName == "__RTDynamicCast" &&
                pe::ToLowerAscii(imp.dllName).rfind("vcruntime140", 0) == 0) {
                iatSlot = imp.iatSlot;
                importDll = imp.dllName;
                break;
            }
        }
        if (!iatSlot) {
            Log("[DynamicCastCache] [warn] __RTDynamicCast import not found: skipped");
            return;
        }

        HMODULE hCrt = GetModuleHandleA(importDll.c_str());
        void* expected = hCrt ? reinterpret_cast<void*>(GetProcAddress(hCrt, "__RTDynamicCast")) : nullptr;
        void* current = *iatSlot;
        if (!expected || current != expected) {
            Log("[DynamicCastCache] [warn] __RTDynamicCast IAT slot already hooked by %s: skipped cleanly",
                pe::DescribeAddressModule(current).c_str());
            return;
        }

        o_RTDynamicCast = reinterpret_cast<RTDynamicCastFn>(expected);
        g_iatSlot = iatSlot;
        g_iatRestored.store(false, std::memory_order_release);
        g_active.store(true, std::memory_order_release);
        if (!AtomicPatchSlot(iatSlot, reinterpret_cast<void*>(&Hook_RTDynamicCast), expected)) {
            g_active.store(false, std::memory_order_release);
            g_iatSlot = nullptr;
            o_RTDynamicCast = nullptr;
            Log("[DynamicCastCache] [warn] atomic IAT patch failed: skipped");
            return;
        }

        g_installed.store(true, std::memory_order_release);
        Log("[DynamicCastCache] installed: patched %s!__RTDynamicCast (4096-slot TLS cache, exe-vtable guarded, KeepActiveInGame=%d)",
            importDll.c_str(), g_cfg.activeAfterDataLoad ? 1 : 0);
    }

    void OnDataLoaded()
    {
        if (g_installed.load(std::memory_order_acquire) && !g_cfg.activeAfterDataLoad) {
            g_active.store(false, std::memory_order_release);
            RestoreIatSlotIfOwned("kDataLoaded teardown");
        }
    }

    void LogSummary(const char* when)
    {
        if (!g_installed.load(std::memory_order_acquire)) return;
        const std::uint64_t hits = g_hitsAgg.load(std::memory_order_relaxed);
        const std::uint64_t misses = g_missesAgg.load(std::memory_order_relaxed);
        const std::uint64_t total = hits + misses;
        const double rate = total > 0 ? (100.0 * static_cast<double>(hits) / static_cast<double>(total)) : 0.0;
        Log("[DynamicCastCache] SUMMARY at %s: %s, hits ~%llu, misses %llu (hitRate %.2f%%), extVtBypass %llu, checks %llu, MISMATCHES %llu",
            when, g_active.load(std::memory_order_acquire) ? "on" : "OFF",
            static_cast<unsigned long long>(hits),
            static_cast<unsigned long long>(misses),
            rate,
            static_cast<unsigned long long>(g_externalVtBypass.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_checks.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_mismatches.load(std::memory_order_relaxed)));
    }

    bool IsInstalled() noexcept
    {
        return g_installed.load(std::memory_order_acquire);
    }
}  // namespace plo::dyncast
