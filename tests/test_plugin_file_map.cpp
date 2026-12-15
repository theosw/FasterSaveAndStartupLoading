#include "plugin_file_map/mapped_stream_table.h"

#include <fcntl.h>
#include <io.h>

#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace
{
    int g_failures = 0;

    void Check(bool cond, const char* expr, int line)
    {
        if (!cond) {
            std::cerr << "FAIL line " << line << ": " << expr << "\n";
            ++g_failures;
        }
    }
#define EXPECT(x) Check((x), #x, __LINE__)

    plo::pfm::RealStdio MakeRealStdio()
    {
        plo::pfm::RealStdio crt{};
        crt.fseeki64 = &_fseeki64;
        crt.ftelli64 = &_ftelli64;
        crt.fread = &std::fread;
        crt.feof = &std::feof;
        crt.ferror = &std::ferror;
        crt.clearerr = &std::clearerr;
        crt.get_fmode = &_get_fmode;
        crt.fileno = &_fileno;
        crt.get_osfhandle = &_get_osfhandle;
        crt.ucrt_errno = &_errno;
        return crt;
    }

    std::filesystem::path TempTestDir()
    {
        auto dir = std::filesystem::temp_directory_path() / L"plo_unit_tests";
        std::filesystem::create_directories(dir);
        return dir;
    }

    std::wstring MakeTempFile(const std::filesystem::path& path, const std::vector<std::uint8_t>& content)
    {
        std::filesystem::create_directories(path.parent_path());
        FILE* f = _wfopen(path.c_str(), L"wb");
        EXPECT(f != nullptr);
        if (f) {
            if (!content.empty()) {
                EXPECT(std::fwrite(content.data(), 1, content.size(), f) == content.size());
            }
            std::fclose(f);
        }
        return path.wstring();
    }

    void TestHelpersAndModes()
    {
        using plo::pfm::MappedStreamTable;
        EXPECT(MappedStreamTable::IsPluginName(L"Skyrim.esm"));
        EXPECT(MappedStreamTable::IsPluginName(L"Data\\Test.ESP"));
        EXPECT(MappedStreamTable::IsPluginName(L"a.esl"));
        EXPECT(!MappedStreamTable::IsPluginName(L".esp"));
        EXPECT(!MappedStreamTable::IsPluginName(L"Save1.ess"));
        EXPECT(!MappedStreamTable::IsPluginName(L"Save1.skse"));
        EXPECT(!MappedStreamTable::IsPluginName(nullptr));

        EXPECT(MappedStreamTable::IsPluginNameAnsi("Data/Foo.esp"));
        EXPECT(!MappedStreamTable::IsPluginNameAnsi("Data/Foo.txt"));

        MappedStreamTable tbl;
        tbl.Configure(MakeRealStdio(), {});
        EXPECT(tbl.IsReadOnlyBinary("rb"));
        EXPECT(tbl.IsReadOnlyBinary(L"rb"));
        // ccs= translated modes MUST be rejected!
        EXPECT(!tbl.IsReadOnlyBinary("rb,ccs=UTF-8"));
        EXPECT(!tbl.IsReadOnlyBinary("r,ccs=UNICODE"));
        EXPECT(!tbl.IsReadOnlyBinary(L"rb,ccs=UTF-8"));
        EXPECT(!tbl.IsReadOnlyBinary("rt"));
        EXPECT(!tbl.IsReadOnlyBinary("r+b"));
        EXPECT(!tbl.IsReadOnlyBinary("wb"));
        EXPECT(!tbl.IsReadOnlyBinary("ab"));
        EXPECT(!tbl.IsReadOnlyBinary(static_cast<const char*>(nullptr)));
    }

    void TestReadsSeeksFgetsEofAndParity()
    {
        std::vector<std::uint8_t> data(4099);
        for (std::size_t i = 0; i < data.size(); ++i) {
            data[i] = static_cast<std::uint8_t>((i * 37 + 11) & 0xFF);
        }
        data[20] = '\n';
        const std::wstring path = MakeTempFile(TempTestDir() / L"parity_test.esp", data);

        plo::pfm::MappedStreamTable tbl;
        plo::pfm::Config cfg{};
        cfg.compareFirst = 1000;
        cfg.sampleEvery = 1;
        tbl.Configure(MakeRealStdio(), cfg);
        tbl.SetActive(true);

        FILE* fp = _wfopen(path.c_str(), L"rb");
        EXPECT(fp != nullptr);
        tbl.TrackOpen(fp, path.c_str(), true);
        EXPECT(tbl.IsTrackedAtStart(fp));

        // Open same file via forward slashes -> handle identity deduplicates mapping (files == 1)
        std::wstring slashPath = path;
        for (auto& c : slashPath) if (c == L'\\') c = L'/';
        FILE* fp2 = _wfopen(slashPath.c_str(), L"rb");
        EXPECT(fp2 != nullptr);
        tbl.TrackOpen(fp2, slashPath.c_str(), true);
        EXPECT(tbl.GetStats().files == 1);
        tbl.UntrackClose(fp2);
        std::fclose(fp2);

        // fgets with newline
        char line[64]{};
        char* fgr = nullptr;
        EXPECT(tbl.TryFgets(line, sizeof(line), fp, fgr));
        EXPECT(fgr == line);
        EXPECT(std::memcmp(line, data.data(), 21) == 0);
        EXPECT(line[21] == '\0');
        EXPECT(!tbl.IsTrackedAtStart(fp));

        // ftell / ftell64 / fgetpos
        long pos32 = -1;
        long long pos64 = -1;
        long long fpos = -1;
        int rc = -1;
        EXPECT(tbl.TryFtell(fp, pos32) && pos32 == 21);
        EXPECT(tbl.TryFtell64(fp, pos64) && pos64 == 21);
        EXPECT(tbl.TryFgetpos(fp, &fpos, rc) && rc == 0 && fpos == 21);

        // fgetc
        int ch = 0;
        EXPECT(tbl.TryFgetc(fp, ch) && ch == data[21]);

        // fgets on short final line WITHOUT trailing newline MUST set EOF (matching UCRT!)
        EXPECT(tbl.TrySeek(fp, -3, SEEK_END, rc) && rc == 0);
        char tailLine[16]{};
        EXPECT(tbl.TryFgets(tailLine, sizeof(tailLine), fp, fgr) && fgr == tailLine);
        int eofFlag = 0;
        EXPECT(tbl.TryFeof(fp, eofFlag) && eofFlag == 1);

        // rewind clears EOF
        EXPECT(tbl.TryRewind(fp));
        EXPECT(tbl.TryFtell64(fp, pos64) && pos64 == 0);
        EXPECT(tbl.TryFeof(fp, eofFlag) && eofFlag == 0);

        // fread partial-item at EOF: file size 4099, seek to 4093 (6 bytes left), read 2 items of size 4
        EXPECT(tbl.TrySeek(fp, -6, SEEK_END, rc) && rc == 0);
        std::uint8_t buf[8]{};
        std::size_t items = 99;
        EXPECT(tbl.TryFread(buf, 4, 2, fp, items));
        EXPECT(items == 1);
        EXPECT(std::memcmp(buf, data.data() + 4093, 6) == 0);
        EXPECT(tbl.TryFeof(fp, eofFlag) && eofFlag == 1);

        // clearerr clears EOF
        EXPECT(tbl.TryClearerr(fp));
        EXPECT(tbl.TryFeof(fp, eofFlag) && eofFlag == 0);

        // Seek past EOF succeeds, subsequent read returns 0 and sets EOF without UB
        EXPECT(tbl.TrySeek(fp, 5000, SEEK_SET, rc) && rc == 0);
        EXPECT(tbl.TryFread(buf, 1, 4, fp, items) && items == 0);
        EXPECT(tbl.TryFeof(fp, eofFlag) && eofFlag == 1);

        // Invalid seeks -> -1 & host errno == EINVAL
        errno = 0;
        EXPECT(tbl.TrySeek(fp, -1, SEEK_SET, rc) && rc == -1 && errno == EINVAL);
        errno = 0;
        EXPECT(tbl.TrySeek(fp, LLONG_MAX, SEEK_CUR, rc) && rc == -1 && errno == EINVAL);
        errno = 0;
        EXPECT(tbl.TrySeek(fp, 0, 99, rc) && rc == -1 && errno == EINVAL);

        // fsetpos + fread_s
        long long targetPos = 123;
        EXPECT(tbl.TryFsetpos(fp, &targetPos, rc) && rc == 0);
        std::uint8_t sbuf[16]{};
        EXPECT(tbl.TryFreadS(sbuf, sizeof(sbuf), 1, 16, fp, items) && items == 16);
        EXPECT(std::memcmp(sbuf, data.data() + 123, 16) == 0);

        // zero-count / zero-size read
        EXPECT(tbl.TryFread(sbuf, 0, 10, fp, items) && items == 0);
        EXPECT(tbl.TryFread(sbuf, 4, 0, fp, items) && items == 0);

        const auto st = tbl.GetStats();
        EXPECT(st.mismatches == 0);
        EXPECT(st.checks >= 3);

        tbl.UntrackClose(fp);
        std::fclose(fp);
        tbl.ResetForTests();
        std::filesystem::remove(path);
    }

    void TestHandleIdentityAcrossCwdChange()
    {
        const auto dirA = TempTestDir() / L"cwd_a";
        const auto dirB = TempTestDir() / L"cwd_b";
        const auto pathA = MakeTempFile(dirA / L"shared.esp", std::vector<std::uint8_t>(64, 0xAA));
        const auto pathB = MakeTempFile(dirB / L"shared.esp", std::vector<std::uint8_t>(64, 0xBB));

        plo::pfm::MappedStreamTable tbl;
        plo::pfm::Config cfg{};
        cfg.compareFirst = 0;  // unchecked reads! Must STILL return distinct mappings!
        cfg.sampleEvery = 0;
        tbl.Configure(MakeRealStdio(), cfg);
        tbl.SetActive(true);

        const auto origCwd = std::filesystem::current_path();
        std::filesystem::current_path(dirA);
        FILE* fpA = std::fopen("shared.esp", "rb");
        EXPECT(fpA != nullptr);
        tbl.TrackOpenAnsi(fpA, "shared.esp", "rb");

        std::filesystem::current_path(dirB);
        FILE* fpB = std::fopen("shared.esp", "rb");
        EXPECT(fpB != nullptr);
        tbl.TrackOpenAnsi(fpB, "shared.esp", "rb");
        std::filesystem::current_path(origCwd);

        std::uint8_t bA[8]{}, bB[8]{};
        std::size_t nA = 0, nB = 0;
        EXPECT(tbl.TryFread(bA, 1, 8, fpA, nA) && nA == 8 && bA[0] == 0xAA);
        EXPECT(tbl.TryFread(bB, 1, 8, fpB, nB) && nB == 8 && bB[0] == 0xBB);
        EXPECT(tbl.GetStats().files == 2);

        tbl.UntrackClose(fpA);
        tbl.UntrackClose(fpB);
        std::fclose(fpA);
        std::fclose(fpB);
        tbl.ResetForTests();
        std::filesystem::remove(pathA);
        std::filesystem::remove(pathB);
    }

    void TestRecycledFilePointerAndFcloseall()
    {
        const auto pathEsp = MakeTempFile(TempTestDir() / L"recycled.esp", { 1, 2, 3, 4 });
        const auto pathEss = MakeTempFile(TempTestDir() / L"save.ess", { 9, 8, 7, 6 });

        plo::pfm::MappedStreamTable tbl;
        tbl.Configure(MakeRealStdio(), { true, 0, 0 });
        tbl.SetActive(true);

        FILE* fp = _wfopen(pathEsp.c_str(), L"rb");
        tbl.TrackOpen(fp, pathEsp.c_str(), true);
        EXPECT(tbl.GetStats().openMappedStreams == 1);

        // Simulate unhooked external close + recycled FILE* opened on a non-plugin .ess file
        // TrackOpen MUST unconditionally wipe the stale plugin mapping for that FILE*!
        tbl.TrackOpen(fp, pathEss.c_str(), true);
        EXPECT(tbl.GetStats().openMappedStreams == 0);
        std::uint8_t dummy = 0;
        std::size_t items = 0;
        EXPECT(!tbl.TryFread(&dummy, 1, 1, fp, items));

        // Re-track and test UntrackAll (_fcloseall)
        tbl.TrackOpen(fp, pathEsp.c_str(), true);
        EXPECT(tbl.GetStats().openMappedStreams == 1);
        tbl.UntrackAll();
        EXPECT(tbl.GetStats().openMappedStreams == 0);

        std::fclose(fp);
        tbl.ResetForTests();
        std::filesystem::remove(pathEsp);
        std::filesystem::remove(pathEss);
    }

    void TestZeroByteAndHandBackEof()
    {
        const auto emptyPath = MakeTempFile(TempTestDir() / L"empty.esl", {});
        const auto hbPath = MakeTempFile(TempTestDir() / L"handback.esm", { 10, 20, 30, 40, 50, 60, 70, 80 });

        plo::pfm::MappedStreamTable tbl;
        tbl.Configure(MakeRealStdio(), {});
        tbl.SetActive(true);

        FILE* fe = _wfopen(emptyPath.c_str(), L"rb");
        tbl.TrackOpen(fe, emptyPath.c_str(), true);
        EXPECT(tbl.GetStats().zeroByteFiles == 1);
        EXPECT(tbl.GetStats().mapFailed == 0);
        std::fclose(fe);

        // HandBack preserves exact position for real UCRT ungetc / fread
        FILE* fp = _wfopen(hbPath.c_str(), L"rb");
        tbl.TrackOpen(fp, hbPath.c_str(), true);
        std::uint8_t first3[3]{};
        std::size_t items = 0;
        EXPECT(tbl.TryFread(first3, 1, 3, fp, items) && items == 3);
        bool wasEof = true;
        EXPECT(tbl.HandBack(fp, &wasEof) && !wasEof);
        EXPECT(std::ftell(fp) == 3);
        EXPECT(std::ungetc(99, fp) == 99);
        EXPECT(std::fgetc(fp) == 99);
        EXPECT(std::fgetc(fp) == 40);
        std::fclose(fp);

        // EOF preserved across HandBack and when table switches off before feof()
        FILE* fp2 = _wfopen(hbPath.c_str(), L"rb");
        tbl.TrackOpen(fp2, hbPath.c_str(), true);
        std::uint8_t big[16]{};
        EXPECT(tbl.TryFread(big, 1, 16, fp2, items) && items == 8);
        int eofVal = 0;
        EXPECT(tbl.TryFeof(fp2, eofVal) && eofVal == 1);
        tbl.SetActive(false);
        eofVal = 0;
        EXPECT(tbl.TryFeof(fp2, eofVal) && eofVal == 1);
        EXPECT(std::feof(fp2) != 0);
        std::fclose(fp2);

        tbl.ResetForTests();
        std::filesystem::remove(emptyPath);
        std::filesystem::remove(hbPath);
    }

    std::size_t ShortDivergentFread(void* buf, std::size_t size, std::size_t /*count*/, FILE* fp)
    {
        // Simulate a short CRT read returning only 2 bytes while leaving the rest of buf untouched!
        (void)fp;
        if (size == 1) {
            auto* b = static_cast<std::uint8_t*>(buf);
            b[0] = 0xDE;
            b[1] = 0xAD;
            return 2;
        }
        return 0;
    }

    int FailingFseek64(FILE*, long long, int) { return -1; }

    void TestCheckedShortReadNoSuffixCorruptionAndFailedSeek()
    {
        const auto path = MakeTempFile(TempTestDir() / L"mismatch.esp", { 1, 2, 3, 4, 5, 6, 7, 8 });

        // 1. Short CRT read: caller's trailing buffer bytes (0xCC) MUST NOT be clobbered with mapped bytes!
        {
            plo::pfm::RealStdio crt = MakeRealStdio();
            crt.fread = &ShortDivergentFread;
            plo::pfm::MappedStreamTable tbl;
            tbl.Configure(crt, { true, 10, 1 });
            tbl.SetActive(true);

            FILE* fp = _wfopen(path.c_str(), L"rb");
            tbl.TrackOpen(fp, path.c_str(), true);

            std::uint8_t buf[8];
            std::memset(buf, 0xCC, sizeof(buf));
            std::size_t items = 99;
            EXPECT(tbl.TryFread(buf, 1, 8, fp, items));
            EXPECT(items == 2);
            EXPECT(buf[0] == 0xDE && buf[1] == 0xAD);
            for (int i = 2; i < 8; ++i) EXPECT(buf[i] == 0xCC);
            EXPECT(!tbl.IsActive());
            EXPECT(tbl.GetStats().mismatches == 1);
            EXPECT(tbl.GetStats().openMappedStreams == 0);
            std::fclose(fp);
            tbl.ResetForTests();
        }

        // 2. Failed verification seek at nonzero offset disables mapping and returns error (0 items)
        //    instead of falling through to o_fread at the stale physical offset 0.
        {
            plo::pfm::RealStdio crt = MakeRealStdio();
            crt.fseeki64 = &FailingFseek64;
            plo::pfm::MappedStreamTable tbl;
            tbl.Configure(crt, { true, 10, 1 });
            tbl.SetActive(true);

            FILE* fp = _wfopen(path.c_str(), L"rb");
            tbl.TrackOpen(fp, path.c_str(), true);
            int seekRc = -1;
            EXPECT(tbl.TrySeek(fp, 4, SEEK_SET, seekRc) && seekRc == 0);

            std::uint8_t buf[4];
            std::memset(buf, 0xAA, sizeof(buf));
            std::size_t items = 99;
            EXPECT(tbl.TryFread(buf, 1, 4, fp, items));  // handled as error (must NOT fall back to o_fread at offset 0!)
            EXPECT(items == 0);
            EXPECT(buf[0] == 0xAA);
            EXPECT(!tbl.IsActive());
            EXPECT(tbl.GetStats().mismatches == 1);
            EXPECT(tbl.GetStats().openMappedStreams == 0);
            std::fclose(fp);
            tbl.ResetForTests();
        }

        // 2b. Failed HandBack seek after unchecked nonzero seek also returns error (0 items) without stale-offset o_fread
        {
            plo::pfm::RealStdio crt = MakeRealStdio();
            crt.fseeki64 = &FailingFseek64;
            plo::pfm::MappedStreamTable tbl;
            tbl.Configure(crt, { true, 0, 0 });
            tbl.SetActive(true);

            FILE* fp = _wfopen(path.c_str(), L"rb");
            tbl.TrackOpen(fp, path.c_str(), true);
            int seekRc = -1;
            EXPECT(tbl.TrySeek(fp, 4, SEEK_SET, seekRc) && seekRc == 0);
            tbl.SetActive(false);

            std::uint8_t buf[4];
            std::memset(buf, 0xBB, sizeof(buf));
            std::size_t items = 99;
            EXPECT(tbl.TryFread(buf, 1, 4, fp, items));
            EXPECT(items == 0);
            EXPECT(buf[0] == 0xBB);
            EXPECT(tbl.GetStats().openMappedStreams == 0);
            std::fclose(fp);
            tbl.ResetForTests();
        }

        // 3. Production-shaped IAT tamper watchdog: lock-free check + post-unlock tamper callback must NOT deadlock
        {
            std::atomic<bool> iatIntact{ true };
            std::atomic<bool> tamperCbRan{ false };
            std::atomic<bool> done{ false };
            plo::pfm::MappedStreamTable tbl;
            tbl.Configure(
                MakeRealStdio(),
                { true, 100, 1 },
                {},
                [&]() noexcept { return iatIntact.load(std::memory_order_acquire); },
                [&]() {
                    // Acquiring table locks inside onIatTamperFn proves all locks were released before callback!
                    tbl.HandBackAll();
                    (void)tbl.GetStats();
                    tamperCbRan.store(true, std::memory_order_release);
                });
            tbl.SetActive(true);

            FILE* fp1 = _wfopen(path.c_str(), L"rb");
            FILE* fp2 = _wfopen(path.c_str(), L"rb");
            tbl.TrackOpen(fp1, path.c_str(), true);
            tbl.TrackOpen(fp2, path.c_str(), true);
            EXPECT(tbl.GetStats().openMappedStreams == 2);

            iatIntact.store(false, std::memory_order_release);
            bool tryFreadRet = true;
            std::thread worker([&]() {
                std::uint8_t buf[4]{};
                std::size_t items = 0;
                tryFreadRet = tbl.TryFread(buf, 1, 4, fp1, items);
                done.store(true, std::memory_order_release);
            });
            for (int ms = 0; ms < 2000 && !done.load(std::memory_order_acquire); ms += 10) {
                Sleep(10);
            }
            EXPECT(done.load(std::memory_order_acquire));
            if (done.load(std::memory_order_acquire)) {
                worker.join();
            } else {
                worker.detach();
            }
            EXPECT(!tryFreadRet);
            EXPECT(tamperCbRan.load(std::memory_order_acquire));
            EXPECT(!tbl.IsActive());
            EXPECT(tbl.GetStats().iatTamperDetected == 1);
            EXPECT(tbl.GetStats().openMappedStreams == 0);
            std::fclose(fp1);
            std::fclose(fp2);
            tbl.ResetForTests();
        }

        std::filesystem::remove(path);
    }

    void TestConcurrentReadsAndHandBack()
    {
        std::vector<std::uint8_t> data(65536);
        for (std::size_t i = 0; i < data.size(); ++i) {
            data[i] = static_cast<std::uint8_t>((i * 131 + 7) & 0xFF);
        }
        const auto path = MakeTempFile(TempTestDir() / L"concurrent.esp", data);

        // A: 4 threads concurrently reading & verifying same FILE* -> 0 mismatches
        {
            plo::pfm::MappedStreamTable tbl;
            tbl.Configure(MakeRealStdio(), { true, 100000, 1 });
            tbl.SetActive(true);

            FILE* fp = _wfopen(path.c_str(), L"rb");
            tbl.TrackOpen(fp, path.c_str(), true);

            std::vector<std::thread> threads;
            for (int t = 0; t < 4; ++t) {
                threads.emplace_back([&, t]() {
                    std::uint8_t buf[64]{};
                    for (int i = 0; i < 300; ++i) {
                        int rc = 0;
                        const long long off = ((t * 300 + i) * 17) % (static_cast<long long>(data.size()) - 64);
                        tbl.TrySeek(fp, off, SEEK_SET, rc);
                        std::size_t items = 0;
                        tbl.TryFread(buf, 1, 64, fp, items);
                    }
                });
            }
            for (auto& th : threads) th.join();

            const auto st = tbl.GetStats();
            EXPECT(tbl.IsActive());
            EXPECT(st.mismatches == 0);
            EXPECT(st.reads == 1200);
            EXPECT(st.checks == 1200);
            tbl.UntrackClose(fp);
            std::fclose(fp);
            tbl.ResetForTests();
        }

        // B: Concurrent HandBack while readers are running -> CRT cursor matches exact bytes after transition
        {
            plo::pfm::MappedStreamTable tbl;
            tbl.Configure(MakeRealStdio(), { true, 0, 0 });
            tbl.SetActive(true);

            for (int iter = 0; iter < 50; ++iter) {
                FILE* fp = _wfopen(path.c_str(), L"rb");
                tbl.TrackOpen(fp, path.c_str(), true);
                int rc = 0;
                EXPECT(tbl.TrySeek(fp, 1000 + iter, SEEK_SET, rc) && rc == 0);

                std::atomic<bool> go{ false };
                std::thread handbackThread([&]() {
                    while (!go.load(std::memory_order_acquire)) {}
                    tbl.HandBack(fp);
                });
                std::thread readerThread([&]() {
                    go.store(true, std::memory_order_release);
                    std::uint8_t b[16]{};
                    std::size_t n = 0;
                    if (!tbl.TryFread(b, 1, 16, fp, n)) {
                        n = std::fread(b, 1, 16, fp);
                    }
                    EXPECT(n == 16);
                    EXPECT(std::memcmp(b, data.data() + 1000 + iter, 16) == 0);
                });
                handbackThread.join();
                readerThread.join();
                tbl.UntrackClose(fp);
                std::fclose(fp);
            }
            tbl.ResetForTests();
        }

        std::filesystem::remove(path);
    }

    void TestTlsStreamCacheAndSamplingMasks()
    {
        std::vector<std::uint8_t> dataA(2048);
        std::vector<std::uint8_t> dataB(2048);
        for (std::size_t i = 0; i < dataA.size(); ++i) {
            dataA[i] = static_cast<std::uint8_t>((i * 7 + 1) & 0xFF);
            dataB[i] = static_cast<std::uint8_t>((i * 13 + 9) & 0xFF);
        }
        const auto pathA = MakeTempFile(TempTestDir() / L"tls_a.esp", dataA);
        const auto pathB = MakeTempFile(TempTestDir() / L"tls_b.esp", dataB);

        // 1. Sequential table instances on the same thread must NOT alias TLS stream cache entries.
        {
            plo::pfm::MappedStreamTable tbl1;
            plo::pfm::MappedStreamTable tbl2;
            tbl1.Configure(MakeRealStdio(), { true, 4, 8 });   // pow2 mask
            tbl2.Configure(MakeRealStdio(), { true, 4, 7 });   // non-pow2 modulo
            tbl1.SetActive(true);
            tbl2.SetActive(true);

            FILE* fpA = _wfopen(pathA.c_str(), L"rb");
            FILE* fpB = _wfopen(pathB.c_str(), L"rb");
            tbl1.TrackOpen(fpA, pathA.c_str(), true);
            tbl2.TrackOpen(fpB, pathB.c_str(), true);

            // Warm TLS slot on tbl1 with fpA, then read fpB on tbl2, then back to fpA on tbl1.
            std::uint8_t buf[32]{};
            std::size_t items = 0;
            for (int i = 0; i < 20; ++i) {
                EXPECT(tbl1.TryFread(buf, 1, 16, fpA, items) && items == 16);
                EXPECT(std::memcmp(buf, dataA.data() + i * 16, 16) == 0);
                EXPECT(tbl2.TryFread(buf, 1, 16, fpB, items) && items == 16);
                EXPECT(std::memcmp(buf, dataB.data() + i * 16, 16) == 0);
            }
            // Pow2 (SampleEvery=8): k=0..3 (4 compareFirst) + k=8,16 -> 6 checks
            EXPECT(tbl1.GetStats().checks == 6);
            EXPECT(tbl1.GetStats().mismatches == 0);
            // Non-pow2 (SampleEvery=7): k=0..3 (4 compareFirst) + k=7,14 -> 6 checks
            EXPECT(tbl2.GetStats().checks == 6);
            EXPECT(tbl2.GetStats().mismatches == 0);

            // UntrackClose must invalidate TLS slot immediately so subsequent TryFread returns false.
            tbl1.UntrackClose(fpA);
            EXPECT(!tbl1.TryFread(buf, 1, 16, fpA, items));

            // HandBack must invalidate TLS slot immediately.
            EXPECT(tbl2.HandBack(fpB));
            EXPECT(!tbl2.TryFread(buf, 1, 16, fpB, items));

            std::fclose(fpA);
            std::fclose(fpB);
            tbl1.ResetForTests();
            tbl2.ResetForTests();
        }

        std::filesystem::remove(pathA);
        std::filesystem::remove(pathB);
    }

    void TestVirtualStreamCeilingBypass()
    {
        std::vector<std::uint8_t> data(4096);
        for (std::size_t i = 0; i < data.size(); ++i) {
            data[i] = static_cast<std::uint8_t>((i * 53 + 17) & 0xFF);
        }
        data[10] = '\n';
        data[25] = '\n';

        const auto plugPath = MakeTempFile(TempTestDir() / L"vceiling.esm", data);
        const auto zeroPath = MakeTempFile(TempTestDir() / L"vzero.esl", {});
        const auto missingPath = TempTestDir() / L"vmissing.esp";
        const auto txtPath = MakeTempFile(TempTestDir() / L"not_a_plugin.txt", data);

        plo::pfm::MappedStreamTable tbl;
        tbl.Configure(MakeRealStdio(), { true, 64, 16, true });
        tbl.SetActive(true);
        tbl.SetVirtualOpensEnabled(true);

        // 1. Open 9,000 simultaneous virtual streams (far past UCRT's 512 default & 8,192 hard max!)
        //    and verify an ordinary UCRT FILE* still opens while all 9,000 virtual streams are held!
        std::vector<FILE*> vstreams;
        vstreams.reserve(9000);
        for (int i = 0; i < 9000; ++i) {
            FILE* vfp = nullptr;
            int err = 0;
            const auto st = tbl.TryOpenVirtualWide(
                plugPath.c_str(), L"rb", FILE_SHARE_READ | FILE_SHARE_WRITE, vfp, err);
            EXPECT(st == plo::pfm::VirtualOpenStatus::Opened && vfp != nullptr && err == 0);
            EXPECT(tbl.IsVirtualStream(vfp));
            vstreams.push_back(vfp);
        }
        {
            const auto st = tbl.GetStats();
            EXPECT(st.bypassStreamCeiling);
            EXPECT(st.virtualOpenNow == 9000);
            EXPECT(st.virtualPeakOpen == 9000);
            EXPECT(st.files == 1);  // all 9,000 share 1 deduplicated mapping + 1 Win32 handle!
            EXPECT(st.openMappedStreams == 0);  // zero UCRT FILE* slots consumed!
        }

        // Ordinary UCRT fopen must still succeed while 9,000 virtual streams are open!
        FILE* realFp = _wfopen(txtPath.c_str(), L"rb");
        EXPECT(realFp != nullptr && !tbl.IsVirtualStream(realFp));
        if (realFp) std::fclose(realFp);

        // Verify sampled reads & seeks on virtual streams
        {
            std::uint8_t buf[64]{};
            for (int i = 0; i < 100; ++i) {
                FILE* vfp = vstreams[static_cast<std::size_t>(i * 73)];
                int rc = -1;
                const long long off = (i * 37) % (static_cast<long long>(data.size()) - 64);
                EXPECT(tbl.TrySeek(vfp, off, SEEK_SET, rc) && rc == 0);
                std::size_t items = 0;
                EXPECT(tbl.TryFread(buf, 1, 64, vfp, items) && items == 64);
                EXPECT(std::memcmp(buf, data.data() + off, 64) == 0);
                long pos32 = -1;
                long long pos64 = -1;
                EXPECT(tbl.TryFtell(vfp, pos32) && pos32 == off + 64);
                EXPECT(tbl.TryFtell64(vfp, pos64) && pos64 == off + 64);
            }
            const auto st = tbl.GetStats();
            EXPECT(st.checks >= 64 && st.mismatches == 0);
        }

        // 2. Full stdio semantics on a virtual stream: ungetc, fgetc, fgets, fread_s, write-reject, setvbuf, fileno
        {
            FILE* vfp = vstreams[0];
            EXPECT(tbl.TryRewind(vfp));
            int ch = EOF;
            EXPECT(tbl.TryFgetc(vfp, ch) && ch == static_cast<int>(data[0]));
            int ug = EOF;
            EXPECT(tbl.TryUngetc(0x5A, vfp, ug) && ug == 0x5A);
            long posAfterUngetc = -1;
            EXPECT(tbl.TryFtell(vfp, posAfterUngetc) && posAfterUngetc == 0);
            std::uint8_t b3[3]{};
            std::size_t items = 0;
            EXPECT(tbl.TryFread(b3, 1, 3, vfp, items) && items == 3);
            EXPECT(b3[0] == 0x5A && b3[1] == data[1] && b3[2] == data[2]);

            // Seek clears pushback & EOF
            EXPECT(tbl.TryUngetc('X', vfp, ug) && ug == 'X');
            int rc = -1;
            EXPECT(tbl.TrySeek(vfp, 0, SEEK_SET, rc) && rc == 0);
            char line[32]{};
            char* gres = nullptr;
            EXPECT(tbl.TryFgets(line, sizeof(line), vfp, gres) && gres == line);
            EXPECT(std::memcmp(line, data.data(), 11) == 0 && line[11] == '\0');

            // fread_s overflow sets ERANGE and stays handled (never leaks to UCRT)
            EXPECT(tbl.TryFreadS(b3, 2, 1, 4, vfp, items) && items == 0);
            // fread_s near EOF: requesting > bufSize succeeds when remaining bytes fit inside bufSize (matches UCRT!)
            EXPECT(tbl.TrySeek(vfp, static_cast<long long>(data.size()) - 2, SEEK_SET, rc) && rc == 0);
            EXPECT(tbl.TryFreadS(b3, 3, 1, 10, vfp, items) && items == 2);
            EXPECT(b3[0] == data[data.size() - 2] && b3[1] == data[data.size() - 1]);

            // Reject write sets ferror, clearerr clears it
            EXPECT(tbl.TryRejectWrite(vfp));
            int ferr = 0;
            EXPECT(tbl.TryFerror(vfp, ferr) && ferr == 1);
            EXPECT(tbl.TryClearerr(vfp));
            EXPECT(tbl.TryFerror(vfp, ferr) && ferr == 0);

            // setvbuf, fflush, fileno, bufptrs, lock/unlock all handled without touching UCRT
            int out = -1;
            EXPECT(tbl.TrySetvbuf(vfp, out) && out == 0);
            EXPECT(tbl.TryFflush(vfp, out) && out == 0);
            EXPECT(tbl.TryFileno(vfp, out) && out == -1);
            char** pa = reinterpret_cast<char**>(0x1);
            char** pb = reinterpret_cast<char**>(0x2);
            int* pc = reinterpret_cast<int*>(0x3);
            EXPECT(tbl.TryBufptrs(vfp, &pa, &pb, &pc, out) && out == 0 && pa == nullptr && pb == nullptr && pc == nullptr);
            EXPECT(tbl.TryLockFile(vfp));
            EXPECT(tbl.TryUnlockFile(vfp));
        }

        // 3. Zero-byte plugin, missing plugin, non-plugin, and writable mode
        {
            FILE* zfp = nullptr;
            int err = 0;
            EXPECT(tbl.TryOpenVirtualWide(zeroPath.c_str(), L"rb", FILE_SHARE_READ | FILE_SHARE_WRITE, zfp, err)
                   == plo::pfm::VirtualOpenStatus::Opened && zfp != nullptr);
            std::uint8_t zb[4]{};
            std::size_t items = 99;
            EXPECT(tbl.TryFread(zb, 1, 4, zfp, items) && items == 0);
            int eof = 0;
            EXPECT(tbl.TryFeof(zfp, eof) && eof == 1);
            int crc = -1;
            EXPECT(tbl.TryCloseVirtual(zfp, crc) && crc == 0);
            // Double close returns EOF safely
            EXPECT(tbl.TryCloseVirtual(zfp, crc) && crc == EOF);

            FILE* mfp = nullptr;
            EXPECT(tbl.TryOpenVirtualWide(missingPath.c_str(), L"rb", FILE_SHARE_READ | FILE_SHARE_WRITE, mfp, err)
                   == plo::pfm::VirtualOpenStatus::Error && mfp == nullptr && err == ENOENT);

            FILE* tfp = nullptr;
            EXPECT(tbl.TryOpenVirtualWide(txtPath.c_str(), L"rb", FILE_SHARE_READ | FILE_SHARE_WRITE, tfp, err)
                   == plo::pfm::VirtualOpenStatus::FallbackToCrt && tfp == nullptr);

            FILE* wfp = nullptr;
            EXPECT(tbl.TryOpenVirtualWide(plugPath.c_str(), L"wb", FILE_SHARE_READ | FILE_SHARE_WRITE, wfp, err)
                   == plo::pfm::VirtualOpenStatus::FallbackToCrt && wfp == nullptr);
        }

        // 4. Degraded mode: disabling MapViewOfFile (SetActive(false)) MUST keep stream-ceiling bypass alive
        //    for BOTH existing AND new opens via Win32 ReadFile fallback! Only SetVirtualOpensEnabled(false) stops new virtual opens.
        {
            FILE* vfp = vstreams[1];
            int rc = -1;
            EXPECT(tbl.TrySeek(vfp, 512, SEEK_SET, rc) && rc == 0);
            tbl.SetActive(false);

            // New plugin open STILL uses virtual pool (ReadFile fallback) so 8,192 UCRT ceiling is never hit!
            FILE* nfp = nullptr;
            int err = 0;
            EXPECT(tbl.TryOpenVirtualWide(plugPath.c_str(), L"rb", FILE_SHARE_READ | FILE_SHARE_WRITE, nfp, err)
                   == plo::pfm::VirtualOpenStatus::Opened && nfp != nullptr);
            std::uint8_t nbuf[16]{};
            std::size_t nitems = 0;
            EXPECT(tbl.TryFread(nbuf, 1, 16, nfp, nitems) && nitems == 16);
            EXPECT(std::memcmp(nbuf, data.data(), 16) == 0);
            int nclose = -1;
            EXPECT(tbl.TryCloseVirtual(nfp, nclose) && nclose == 0);

            // Already-open virtual stream still reads exact bytes via ReadFile (NEVER leaks to UCRT!)
            std::uint8_t buf[32]{};
            std::size_t items = 0;
            EXPECT(tbl.TryFread(buf, 1, 32, vfp, items) && items == 32);
            EXPECT(std::memcmp(buf, data.data() + 512, 32) == 0);
            EXPECT(tbl.GetStats().virtualFallbackReads >= 2);

            // Explicit SetVirtualOpensEnabled(false) (e.g. IAT tamper) stops new virtual opens
            tbl.SetVirtualOpensEnabled(false);
            FILE* t2 = nullptr;
            EXPECT(tbl.TryOpenVirtualWide(plugPath.c_str(), L"rb", FILE_SHARE_READ | FILE_SHARE_WRITE, t2, err)
                   == plo::pfm::VirtualOpenStatus::FallbackToCrt);
        }

        // 5. CloseAllVirtual closes all 9,000 open virtual streams cleanly
        const int closedAll = tbl.CloseAllVirtual();
        EXPECT(closedAll == 9000);
        EXPECT(tbl.GetStats().virtualOpenNow == 0);

        tbl.ResetForTests();
        std::filesystem::remove(plugPath);
        std::filesystem::remove(zeroPath);
        std::filesystem::remove(txtPath);
    }
}  // namespace

int main()
{
    TestHelpersAndModes();
    TestReadsSeeksFgetsEofAndParity();
    TestHandleIdentityAcrossCwdChange();
    TestRecycledFilePointerAndFcloseall();
    TestZeroByteAndHandBackEof();
    TestCheckedShortReadNoSuffixCorruptionAndFailedSeek();
    TestConcurrentReadsAndHandBack();
    TestTlsStreamCacheAndSamplingMasks();
    TestVirtualStreamCeilingBypass();

    if (g_failures == 0) {
        std::cout << "test_plugin_file_map: ALL PASSED\n";
        return 0;
    }
    std::cerr << "test_plugin_file_map: " << g_failures << " FAILED\n";
    return 1;
}
