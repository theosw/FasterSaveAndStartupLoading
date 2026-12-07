#include "esm_bg_prefetch.h"

#include "../common/logger.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace plo::prefetch
{
    namespace
    {
        struct WorkerParams
        {
            std::wstring dataDir;
            std::uint64_t budgetBytes = 0;
            bool includeBsas = true;
        };

        Config g_cfg{};
        std::atomic<bool> g_started{ false };
        std::atomic<bool> g_stop{ false };
        std::atomic<std::uint64_t> g_filesRead{ 0 };
        std::atomic<std::uint64_t> g_bytesRead{ 0 };
        std::atomic<std::uint64_t> g_elapsedNs{ 0 };
        // Raw Win32 thread handle avoids std::thread::~thread() calling std::terminate on early exit.
        HANDLE g_workerHandle = nullptr;

        std::uint64_t NowNs() noexcept
        {
            static LARGE_INTEGER qpf = []() {
                LARGE_INTEGER f{};
                QueryPerformanceFrequency(&f);
                return f;
            }();
            LARGE_INTEGER t{};
            QueryPerformanceCounter(&t);
            const auto ticks = static_cast<std::uint64_t>(t.QuadPart);
            const auto freq = static_cast<std::uint64_t>(qpf.QuadPart);
            if (freq == 0) return 0;
            return (ticks / freq) * 1000000000ull + (ticks % freq) * 1000000000ull / freq;
        }

        std::wstring GetGameDataDir()
        {
            std::wstring buf(MAX_PATH * 4, L'\0');
            const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size() - 1));
            buf.resize(len);
            const std::size_t slash = buf.find_last_of(L"\\/");
            if (slash != std::wstring::npos) {
                buf.resize(slash);
            }
            return buf + L"\\Data\\";
        }
    }  // namespace

    void Configure(const Config& cfg)
    {
        g_cfg = cfg;
        if (g_cfg.maxPrefetchMB < 0) g_cfg.maxPrefetchMB = 0;
        if (g_cfg.minFreeRamMB < 0) g_cfg.minFreeRamMB = 0;
        if (!g_cfg.enabled) {
            Log("[EsmBgPrefetch] Enabled=0 in INI: disabled");
        }
    }

    void OnInputLoaded()
    {
        if (!g_cfg.enabled || g_cfg.maxPrefetchMB == 0) return;
        if (g_started.exchange(true, std::memory_order_acq_rel)) return;

        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        if (!GlobalMemoryStatusEx(&ms)) {
            Log("[EsmBgPrefetch] GlobalMemoryStatusEx failed: skipped");
            return;
        }
        const std::uint64_t availMB = ms.ullAvailPhys / (1024ull * 1024ull);
        if (availMB < static_cast<std::uint64_t>(g_cfg.minFreeRamMB)) {
            Log("[EsmBgPrefetch] available RAM %llu MiB < MinFreeRamMB %d MiB: skipped cleanly",
                static_cast<unsigned long long>(availMB), g_cfg.minFreeRamMB);
            return;
        }

        // Stay strictly within half of the available physical RAM above minFreeRamMB.
        const std::uint64_t headroomMB = (availMB - static_cast<std::uint64_t>(g_cfg.minFreeRamMB)) / 2ull;
        const std::uint64_t effectiveMB = std::min<std::uint64_t>(static_cast<std::uint64_t>(g_cfg.maxPrefetchMB), headroomMB);
        if (effectiveMB == 0) {
            Log("[EsmBgPrefetch] free headroom above MinFreeRamMB is 0 MiB: skipped cleanly");
            return;
        }
        const std::uint64_t budgetBytes = effectiveMB * 1024ull * 1024ull;

        auto* params = new WorkerParams{ GetGameDataDir(), budgetBytes, g_cfg.includeCoreBsas };
        g_stop.store(false, std::memory_order_release);
        g_workerHandle = CreateThread(
            nullptr, 0,
            [](LPVOID raw) -> DWORD {
                WorkerParams* p = static_cast<WorkerParams*>(raw);
                const std::wstring dataDir = std::move(p->dataDir);
                const std::uint64_t budgetBytes = p->budgetBytes;
                const bool includeBsas = p->includeBsas;
                delete p;

                const std::uint64_t t0 = NowNs();
                // Request low background CPU and I/O priority so foreground rendering / disk I/O never stalls.
                SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);

                struct Item
                {
                    std::wstring path;
                    std::uint64_t size = 0;
                };
                std::vector<Item> items;
                items.reserve(4096);

                auto addIfExists = [&](const std::wstring& path) {
                    WIN32_FILE_ATTRIBUTE_DATA fad{};
                    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) &&
                        !(fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                        const std::uint64_t sz =
                            (static_cast<std::uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
                        if (sz > 0) items.push_back({ path, sz });
                    }
                };

                if (includeBsas) {
                    addIfExists(dataDir + L"Skyrim - Interface.bsa");
                    addIfExists(dataDir + L"Skyrim - Misc.bsa");
                    addIfExists(dataDir + L"Skyrim - Animations.bsa");
                }

                std::vector<Item> plugins;
                plugins.reserve(4096);
                WIN32_FIND_DATAW fd{};
                HANDLE hFind = FindFirstFileExW(
                    (dataDir + L"*.es*").c_str(), FindExInfoBasic, &fd,
                    FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
                if (hFind != INVALID_HANDLE_VALUE) {
                    do {
                        if (g_stop.load(std::memory_order_acquire)) break;
                        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                        const std::uint64_t sz =
                            (static_cast<std::uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
                        if (sz < 4096ull) continue;
                        const std::wstring name(fd.cFileName);
                        if (name.size() < 5) continue;
                        const wchar_t* ext = name.c_str() + name.size() - 4;
                        if (_wcsicmp(ext, L".esm") == 0 ||
                            _wcsicmp(ext, L".esp") == 0 ||
                            _wcsicmp(ext, L".esl") == 0) {
                            plugins.push_back({ dataDir + name, sz });
                        }
                    } while (FindNextFileW(hFind, &fd));
                    FindClose(hFind);
                }

                std::sort(plugins.begin(), plugins.end(), [](const Item& a, const Item& b) {
                    return a.size > b.size;
                });
                items.insert(items.end(), std::make_move_iterator(plugins.begin()), std::make_move_iterator(plugins.end()));

                std::vector<std::uint8_t> buf(1024 * 1024);
                std::uint64_t totalBytes = 0;
                std::uint64_t totalFiles = 0;

                for (const auto& it : items) {
                    if (g_stop.load(std::memory_order_acquire) || totalBytes >= budgetBytes) break;
                    HANDLE h = CreateFileW(
                        it.path.c_str(), GENERIC_READ,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
                    if (h == INVALID_HANDLE_VALUE) continue;
                    DWORD rd = 0;
                    while (!g_stop.load(std::memory_order_acquire) && totalBytes < budgetBytes &&
                           ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &rd, nullptr) && rd > 0) {
                        totalBytes += rd;
                    }
                    CloseHandle(h);
                    ++totalFiles;
                }

                g_filesRead.store(totalFiles, std::memory_order_relaxed);
                g_bytesRead.store(totalBytes, std::memory_order_relaxed);
                g_elapsedNs.store(NowNs() - t0, std::memory_order_relaxed);
                SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
                return 0;
            },
            params, 0, nullptr);
        if (!g_workerHandle) {
            delete params;
        }
    }

    void OnDataLoaded()
    {
        if (!g_started.load(std::memory_order_acquire)) return;
        g_stop.store(true, std::memory_order_release);
        HANDLE h = g_workerHandle;
        g_workerHandle = nullptr;
        if (h) {
            WaitForSingleObject(h, 5000);
            CloseHandle(h);
        }
        Log("[EsmBgPrefetch] SUMMARY at kDataLoaded: files %llu, %.2f MiB warmed in %.3f s (budget %d MiB)",
            static_cast<unsigned long long>(g_filesRead.load(std::memory_order_relaxed)),
            static_cast<double>(g_bytesRead.load(std::memory_order_relaxed)) / (1024.0 * 1024.0),
            static_cast<double>(g_elapsedNs.load(std::memory_order_relaxed)) / 1e9,
            g_cfg.maxPrefetchMB);
    }
}  // namespace plo::prefetch
