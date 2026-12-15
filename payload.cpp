#include <windows.h>
#include <vector>
#include <string>
#include <sstream>
#include <cstdint>
#include <cstring>
#include <cwchar>

struct PatternByte {
    int value; // -1 = wildcard
};

std::vector<PatternByte> ParsePattern(const std::string& sig)
{
    std::vector<PatternByte> out;
    std::istringstream ss(sig);
    std::string tok;
    while (ss >> tok) {
        if (tok == "?" || tok == "??")
            out.push_back({ -1 });
        else
            out.push_back({ (int)std::stoul(tok, nullptr, 16) });
    }
    return out;
}

static std::vector<uint8_t> g_buf;   // reused chunk buffer (never scanned)

// Log file next to payload.dll, so we can tell whether the DLL ran at all.
static wchar_t g_logPath[MAX_PATH] = {};

static void Log(const char* msg)
{
    if (!g_logPath[0]) return;
    HANDLE f = CreateFileW(g_logPath, FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD w = 0;
    WriteFile(f, msg, (DWORD)strlen(msg), &w, nullptr);
    WriteFile(f, "\r\n", 2, &w, nullptr);
    CloseHandle(f);
}

static void ScanRegion(uintptr_t base, size_t size,
                       const std::vector<PatternByte>& pattern,
                       std::vector<uintptr_t>& out)
{
    const size_t n = pattern.size();
    if (n == 0 || n > size) return;

    // never scan our own copy buffer
    uintptr_t b = (uintptr_t)g_buf.data();
    if (b >= base && b < base + size) return;

    const size_t CHUNK = 1 << 20; // 1 MB
    for (size_t off = 0; off < size; off += CHUNK)
    {
        size_t want = (size - off < CHUNK + n - 1) ? size - off : CHUNK + n - 1; // n-1 overlap
        SIZE_T got = 0;
        if (!ReadProcessMemory(GetCurrentProcess(), (LPCVOID)(base + off),
                               g_buf.data(), want, &got) || got < n)
            continue;

        size_t limit = got - n + 1;
        if (off + CHUNK < size && limit > CHUNK) limit = CHUNK; // no duplicates in overlap

        for (size_t i = 0; i < limit; ++i)
        {
            size_t j = 0;
            for (; j < n; ++j)
                if (pattern[j].value != -1 && g_buf[i + j] != pattern[j].value)
                    break;
            if (j == n)
                out.push_back(base + off + i);
        }
    }
}

// lo/hi = 0 scans the whole process; otherwise only [lo, hi).
std::vector<uintptr_t> ScanProcess(const std::vector<PatternByte>& pattern,
                                   uintptr_t lo = 0, uintptr_t hi = 0)
{
    std::vector<uintptr_t> results;

    const size_t CHUNK = 1 << 20;
    if (g_buf.size() != CHUNK + pattern.size())
        g_buf.resize(CHUNK + pattern.size());   // allocate before scanning

    SYSTEM_INFO si;
    GetSystemInfo(&si);

    uintptr_t addr = lo ? lo : (uintptr_t)si.lpMinimumApplicationAddress;
    uintptr_t end  = hi ? hi : (uintptr_t)si.lpMaximumApplicationAddress;

    MEMORY_BASIC_INFORMATION mbi;
    while (addr < end && VirtualQuery((LPCVOID)addr, &mbi, sizeof(mbi)))
    {
        uintptr_t base = (uintptr_t)mbi.BaseAddress;

        bool readable =
            mbi.State == MEM_COMMIT &&
            !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
            (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                            PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                            PAGE_EXECUTE_WRITECOPY));

        if (readable)
        {
            size_t sz = mbi.RegionSize;
            if (base + sz > end) sz = end - base;   // clamp to requested range
            ScanRegion(base, sz, pattern, results);
        }

        addr = base + mbi.RegionSize;
    }
    return results;
}

// Does the signature still match at this exact address?
static bool MatchesAt(uintptr_t addr, const std::vector<PatternByte>& pattern)
{
    uint8_t tmp[256];
    const size_t n = pattern.size();
    if (n > sizeof(tmp)) return false;

    SIZE_T got = 0;
    if (!ReadProcessMemory(GetCurrentProcess(), (LPCVOID)addr, tmp, n, &got) || got != n)
        return false;

    for (size_t j = 0; j < n; ++j)
        if (pattern[j].value != -1 && tmp[j] != pattern[j].value)
            return false;
    return true;
}

static DWORD WINAPI ShowDoneBox(LPVOID)
{
    MessageBoxW(nullptr, L"FPS Uncapped! Enjoy!", L"FPS Unlocker by Glazybyte", MB_OK);
    return 0;
}

// Copy of a pattern with the first 4 bytes (the value) wildcarded.
static std::vector<PatternByte> IgnoreValue(std::vector<PatternByte> p)
{
    for (size_t i = 0; i < 4 && i < p.size(); ++i)
        p[i].value = -1;
    return p;
}

DWORD WINAPI MainThread(LPVOID)
{
    // Layout seen in memory, 52 bytes:
    //   [value][00 00 00] [ptr][ptr] [8 zero bytes] [ptr][ptr][ptr]
    // where ptr = xx xx xx xx xx 7F 00 00 (a pointer into the exe).
    // Pointer bytes are wildcarded, so it survives relocation but is
    // far more unique than one pointer.
    #define PTR "?? ?? ?? ?? ?? 7F 00 00 "
    const auto structPattern = ParsePattern(
        "?? 00 00 00 " PTR PTR "00 00 00 00 00 00 00 00 " PTR PTR PTR);
    #undef PTR
    // fallback: the original exact signature
    const auto strictPattern = ParsePattern("?? 00 00 00 D0 53 75 B3 F6 7F 00 00");
    auto pattern = IgnoreValue(strictPattern);   // used to re-verify the cached address

    uintptr_t cached = 0;
    DWORD     missingMs = 0;
    bool      warned = false;
    bool showed = false;
    Log("MainThread started");

    // The game is created suspended and this build has no separate
    // UnityPlayer.dll, so just give it time to initialise before scanning.
    {
        char l[96];
        wsprintfA(l, "main module base = 0x%p", (void*)GetModuleHandleW(nullptr));
        Log(l);
    }
    // Range of the main exe image (where the value was found last time).
    uintptr_t modLo = (uintptr_t)GetModuleHandleW(nullptr);
    uintptr_t modHi = modLo;
    {
        auto dos = (const IMAGE_DOS_HEADER*)modLo;
        auto nt  = (const IMAGE_NT_HEADERS*)(modLo + dos->e_lfanew);
        modHi = modLo + nt->OptionalHeader.SizeOfImage;
    }

    Log("waiting 15s for game init");
    Sleep(15000);

    int attempts = 0;
    for (;;)
    {
        // relocate if we have no address or it stopped matching
        // Re-check ignoring the value itself (first 4 bytes): once we patch
        // it to 999 it no longer looks like "?? 00 00 00".
        if (!cached || !MatchesAt(cached, pattern))
        {
            cached = 0;
            DWORD t0 = GetTickCount();

            bool whole = (attempts % 5 == 4);
            uintptr_t lo = whole ? 0 : modLo, hi = whole ? 0 : modHi;
            ++attempts;

            char line[96];

            // 1) exact signature (unique last time)
            auto matches = ScanProcess(strictPattern, lo, hi);
            pattern = IgnoreValue(strictPattern);
            wsprintfA(line, "exact signature: %d match(es)", (int)matches.size());
            Log(line);

            // 2) fallback: structured signature, keeping only candidates whose
            //    value is currently in the expected 30..60 range.
            if (matches.size() != 1)
            {
                auto cand = ScanProcess(structPattern, lo, hi);
                std::vector<uintptr_t> filtered;
                for (uintptr_t a : cand)
                {
                    int v = 0; SIZE_T g = 0;
                    if (ReadProcessMemory(GetCurrentProcess(), (LPCVOID)a, &v, sizeof(v), &g) &&
                        g == sizeof(v) && v >= 30 && v <= 60)
                        filtered.push_back(a);
                }
                wsprintfA(line, "structured signature: %d match(es), %d in 30..60",
                          (int)cand.size(), (int)filtered.size());
                Log(line);
                if (filtered.size() == 1 || matches.empty())
                {
                    matches = filtered;
                    pattern = IgnoreValue(structPattern);
                }
            }

            wsprintfA(line, "scan done in %lu ms, matches=%d",
                      (unsigned long)(GetTickCount() - t0), (int)matches.size());
            Log(line);
            for (size_t k = 0; k < matches.size() && k < 5; ++k)
            {
                wsprintfA(line, "  match at 0x%p", (void*)matches[k]);
                Log(line);
            }

            if (matches.size() == 1)
            {
                cached = matches[0];
                missingMs = 0;
                warned = false;
                if (!showed)
                {
                    showed = true;
                    Log("signature found, patching");
                    HANDLE mb = CreateThread(nullptr, 0, ShowDoneBox, nullptr, 0, nullptr);
                    if (mb) CloseHandle(mb);
                }
            }
            else
            {
                missingMs += 5000;
                if (!warned && missingMs >= 60000)   // warn once after ~60 s
                {
                    warned = true;
                    MessageBoxW(nullptr,
                        matches.empty() ? L"Signature missing!"
                                        : L"Signature ambiguous!",
                        L"Couldn't Unlock FPS",
                        MB_OK | MB_ICONWARNING);
                }
                Sleep(5000);   
                continue;
            }
        }

        // Patch whenever the value is back in range
        // The value is a 4-byte int (1E 00 00 00 = 30), so read/write 4 bytes.
        const int NEW_FPS = 999;
        int* p = (int*)cached;
        int value = 0;
        SIZE_T got = 0;
        if (ReadProcessMemory(GetCurrentProcess(), p, &value, sizeof(value), &got) &&
            got == sizeof(value) && value >= 30 && value <= 60)
        {
            DWORD old;
            if (VirtualProtect(p, sizeof(int), PAGE_EXECUTE_READWRITE, &old))
            {
                *p = NEW_FPS;
                VirtualProtect(p, sizeof(int), old, &old);
            }
        }

        Sleep(250);
    }
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(hModule);

        GetModuleFileNameW(hModule, g_logPath, MAX_PATH);
        wchar_t* slash = wcsrchr(g_logPath, L'\\');
        if (slash) wcscpy(slash + 1, L"payload_log.txt");
        Log("DLL attached");

        HANDLE h =CreateThread(nullptr, 0, MainThread, nullptr, 0, nullptr);
        if (h) CloseHandle(h);
    }
    return TRUE;
}