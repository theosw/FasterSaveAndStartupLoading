#include "enable_parent_core.h"

#include <cstdarg>
#include <cstdio>

namespace plo::epi
{
    namespace
    {
        struct EngineWriteLockGuard
        {
            LockFn unlock;
            void* lock;
            EngineWriteLockGuard(LockFn lockFn, LockFn unlockFn, void* lockPtr) : unlock(unlockFn), lock(lockPtr)
            {
                lockFn(lock);
            }
            ~EngineWriteLockGuard()
            {
                if (unlock && lock) unlock(lock);
            }
            EngineWriteLockGuard(const EngineWriteLockGuard&) = delete;
            EngineWriteLockGuard& operator=(const EngineWriteLockGuard&) = delete;
        };

        struct TailRestoreGuard
        {
            Node* head;
            Node* tail;
            bool armed = true;

            TailRestoreGuard(Node* h, Node* t) noexcept : head(h), tail(t) {}
            ~TailRestoreGuard()
            {
                if (armed && head && tail) {
                    Node* end = head;
                    while (end->next) end = end->next;
                    end->next = tail;
                }
            }
            void Disarm() noexcept { armed = false; }
        };
    }  // namespace

    EnableParentIndexCore::EnableParentIndexCore()
    {
        QueryPerformanceFrequency(&m_qpf);
    }

    void EnableParentIndexCore::Configure(const EngineBindings& bindings, const Config& cfg, LogFn logFn)
    {
        std::lock_guard guard(m_mutex);
        m_engine = bindings;
        m_cfg = cfg;
        if (m_cfg.compareFirst < 0) m_cfg.compareFirst = 0;
        if (m_cfg.sampleEvery < 0) m_cfg.sampleEvery = 0;
        m_logFn = std::move(logFn);
        m_states.clear();
        m_stats = {};
        m_dataLoaded.store(false, std::memory_order_release);
        m_postDataLoadCalls.store(0, std::memory_order_release);
    }

    void EnableParentIndexCore::EmitLog(const char* fmt, ...) const noexcept
    {
        if (!m_logFn) return;
        try {
            char buf[1024]{};
            va_list args;
            va_start(args, fmt);
            std::vsnprintf(buf, sizeof(buf), fmt, args);
            va_end(args);
            m_logFn(buf);
        } catch (...) {
        }
    }

    bool EnableParentIndexCore::ListContains(const Node* head, std::uint32_t handle) noexcept
    {
        for (const Node* p = head; p; p = p->next) {
            if (p->handle == handle) return true;
        }
        return false;
    }

    void EnableParentIndexCore::OnDataLoaded() noexcept
    {
        m_dataLoaded.store(true, std::memory_order_release);
        if (!m_cfg.activeAfterDataLoad) {
            m_on.store(false, std::memory_order_release);
            ResetCache();
        }
    }

    void EnableParentIndexCore::ResetCache() noexcept
    {
        try {
            std::lock_guard guard(m_mutex);
            m_states.clear();
        } catch (...) {
        }
    }

    void EnableParentIndexCore::AddChild(void* list, std::uint32_t* handlePtr, std::size_t callSiteIdx) noexcept
    {
        if (m_dataLoaded.load(std::memory_order_relaxed)) {
            m_postDataLoadCalls.fetch_add(1, std::memory_order_relaxed);
        }

        const std::uint32_t h = handlePtr ? *handlePtr : 0;
        if (!m_on.load(std::memory_order_acquire) || h == 0 || !list) {
            m_engine.addChild(list, handlePtr);
            return;
        }

        LARGE_INTEGER t0{};
        QueryPerformanceCounter(&t0);

        void* lock = static_cast<char*>(list) + m_engine.listLockOffset;
        EngineWriteLockGuard writeGuard(m_engine.lockWrite, m_engine.unlockWrite, lock);

        bool fallbackOutsideLock = false;
        bool engineCalled = false;
        try {
            std::lock_guard guard(m_mutex);
            ++m_stats.calls;
            if (callSiteIdx < kMaxTrackedCallSites) {
                ++m_stats.siteCalls[callSiteIdx];
            }

            if (!m_on.load(std::memory_order_acquire)) {
                fallbackOutsideLock = true;
            } else {
                void* extra = m_engine.getByType(list, kExtraEnableStateChildren);
                if (!extra) {
                    ++m_stats.noExtra;
                    engineCalled = true;
                    m_engine.addChild(list, handlePtr);
                } else {
                    auto* head = reinterpret_cast<Node*>(static_cast<char*>(extra) + m_engine.headOffset);
                    State& st = m_states[extra];

                    // Validate strictly against live pointers reachable from head under the current list lock.
                    // Never dereference cached heap Node* pointers across calls (prevents UAF on node removal).
                    const std::uint32_t curSecondHandle = head->next ? head->next->handle : 0;
                    Node* const curSecondNext = head->next ? head->next->next : nullptr;
                    const bool signatureMatches =
                        st.valid &&
                        st.owner == list &&
                        st.sigHandle == head->handle &&
                        st.sigNext == head->next &&
                        st.sigSecondHandle == curSecondHandle &&
                        st.sigSecondNext == curSecondNext;

                    if (!signatureMatches) {
                        st.set.clear();
                        std::uint64_t n = 0;
                        for (Node* p = head; p; p = p->next) {
                            st.set.insert(p->handle);
                            ++n;
                        }
                        st.owner = list;
                        st.valid = true;
                        ++m_stats.rebuilds;
                        m_stats.rebuildSteps += n;
                    }

                    bool disabledNow = false;
                    // Guard against pathological interleaved external mutations making rebuilds cost more than vanilla.
                    if (m_stats.rebuilds >= 32 && m_stats.rebuildSteps > (m_stats.skipped + 4096) * 4) {
                        disabledNow = true;
                        m_on.store(false, std::memory_order_release);
                        EmitLog("[EnableParentIndex] [warn] excessive rebuilds (%llu rebuilds, %llu steps vs %llu skips); "
                                "switching off for this session",
                                static_cast<unsigned long long>(m_stats.rebuilds),
                                static_cast<unsigned long long>(m_stats.rebuildSteps),
                                static_cast<unsigned long long>(m_stats.skipped));
                        engineCalled = true;
                        m_engine.addChild(list, handlePtr);
                    } else if (st.set.count(h) != 0) {
                        ++m_stats.engineWalks;
                        engineCalled = true;
                        m_engine.addChild(list, handlePtr);
                    } else if (head->handle == 0) {
                        ++m_stats.emptyHead;
                        engineCalled = true;
                        m_engine.addChild(list, handlePtr);
                    } else {
                        bool ok = true;
                        const bool shouldCheck =
                            m_stats.skipped < static_cast<std::uint64_t>(m_cfg.compareFirst) ||
                            (m_cfg.sampleEvery > 0 && (m_stats.skipped % static_cast<std::uint64_t>(m_cfg.sampleEvery)) == 0);
                        if (shouldCheck) {
                            ++m_stats.checks;
                            if (ListContains(head, h)) {
                                ok = false;
                                disabledNow = true;
                                ++m_stats.mismatches;
                                m_on.store(false, std::memory_order_release);
                                EmitLog("[EnableParentIndex] MISMATCH at call %llu: handle %08X is in extra %p but missing from index; "
                                        "switching off for this session",
                                        static_cast<unsigned long long>(m_stats.calls), h, extra);
                            }
                        }

                        if (!ok) {
                            engineCalled = true;
                            m_engine.addChild(list, handlePtr);
                        } else {
                            const std::uint32_t oldHeadHandle = head->handle;
                            Node* const tail = head->next;
                            head->next = nullptr;
                            TailRestoreGuard tailGuard(head, tail);
                            engineCalled = true;
                            m_engine.addChild(list, handlePtr);
                            Node* const added = head->next;
                            if (head->handle == h && added && added->handle == oldHeadHandle && added->next == nullptr) {
                                added->next = tail;
                                tailGuard.Disarm();
                                ++m_stats.skipped;
                            } else {
                                // TailRestoreGuard automatically re-links tail at the end of head.
                                disabledNow = true;
                                ++m_stats.mismatches;
                                m_on.store(false, std::memory_order_release);
                                EmitLog("[EnableParentIndex] UNEXPECTED insert shape at call %llu (head %08X, wanted %08X, new node %p, moved %08X vs %08X); "
                                        "tail restored, switching off for this session",
                                        static_cast<unsigned long long>(m_stats.calls), head->handle, h,
                                        static_cast<void*>(added), added ? added->handle : 0u, oldHeadHandle);
                            }
                        }
                    }

                    if (disabledNow) {
                        m_states.clear();
                    } else {
                        st.set.insert(h);
                        st.sigHandle = head->handle;
                        st.sigNext = head->next;
                        st.sigSecondHandle = head->next ? head->next->handle : 0;
                        st.sigSecondNext = head->next ? head->next->next : nullptr;
                        if (st.set.size() > m_stats.largest) {
                            m_stats.largest = st.set.size();
                        }
                    }
                }
            }

            LARGE_INTEGER t1{};
            QueryPerformanceCounter(&t1);
            m_stats.ticks += t1.QuadPart - t0.QuadPart;
        } catch (...) {
            m_on.store(false, std::memory_order_release);
            try {
                std::lock_guard guard(m_mutex);
                m_states.clear();
            } catch (...) {
            }
            EmitLog("[EnableParentIndex] [error] allocation exception in wrapper; switching off for this session");
            fallbackOutsideLock = !engineCalled;
        }

        if (fallbackOutsideLock) {
            m_engine.addChild(list, handlePtr);
        }
    }

    StatsSnapshot EnableParentIndexCore::GetStats() const
    {
        std::lock_guard guard(m_mutex);
        StatsSnapshot snap;
        snap.active = m_on.load(std::memory_order_acquire);
        snap.calls = m_stats.calls;
        snap.postDataLoadCalls = m_postDataLoadCalls.load(std::memory_order_relaxed);
        snap.siteCalls = m_stats.siteCalls;
        snap.skipped = m_stats.skipped;
        snap.engineWalks = m_stats.engineWalks;
        snap.noExtra = m_stats.noExtra;
        snap.emptyHead = m_stats.emptyHead;
        snap.rebuilds = m_stats.rebuilds;
        snap.rebuildSteps = m_stats.rebuildSteps;
        snap.checks = m_stats.checks;
        snap.mismatches = m_stats.mismatches;
        snap.largest = m_stats.largest;
        snap.activeSets = m_states.size();
        snap.secondsInWrapper = m_qpf.QuadPart > 0
                                    ? static_cast<double>(m_stats.ticks) / static_cast<double>(m_qpf.QuadPart)
                                    : 0.0;
        return snap;
    }
}  // namespace plo::epi
