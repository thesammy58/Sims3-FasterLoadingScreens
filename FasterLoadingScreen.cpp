// ============================================================================
//  Faster Loading Screen by thesammy58 (written with Claude, Anthropic's AI
//  model)
//
//  PROTOTYPE. Stops the startup loading screen's animations from holding up
//  loading, without hiding any of them, and keeps them moving while the game is
//  busy.
//
//  An ASI mod for The Sims 3 (32-bit).
//
//  How the game does it: startup runs a long list of loading steps on the script
//  thread, with 25 checkpoints (GameUtils.StartupYield) in between. Each checkpoint
//  starts the next animation and puts the loading task to sleep until a timer as
//  long as that animation runs out. The UI is updated once per pass of the script
//  thread's main loop, which doesn't get a turn while a loading step is running, so
//  the screen freezes between checkpoints and loading stops during animations.
//
//  What this mod changes:
//  1. Checkpoints no longer wait. Each one is added to a queue, and the loading
//     screen plays the queue in order, one after another, while loading goes on.
//  2. The render thread runs the game's own UI update right before it draws a frame,
//     so animations stay smooth however busy the script thread is. EA's own UI pump
//     for loading worlds (Steam 0x00ECA350) is written to work on that thread too.
//     The two threads take turns: the script thread takes the UI back at every
//     checkpoint and before every UI function a script calls, and shares it again
//     when the startup list moves on to its next entry.
//  3. It controls the UI clock. If more animation is waiting than fits in a few
//     seconds, it all plays at one steady, faster speed until it has caught up. How
//     many seconds depends on how fast this PC is loading, so a slow PC, which has
//     plenty of time to show them, plays animations at or close to normal speed.
//     After a hitch, animations continue from where they were instead of jumping
//     ahead. Any that are left when loading is done are played before the menu opens.
//     That goes by what is really still moving, because the game's own idea of an
//     animation's length can be too short (the hoofprints that end the Pets screen).
//     The wait comes before the game loads the menu's layout, not when it removes the
//     loading screen, because by then the menu is already on top of it.
//  4. When the render thread can't be used, loading steps update the UI themselves
//     whenever they call one of a few engine functions (mostly "load this XML file").
//
//  No game code is patched. The engine keeps its script functions in plain tables of
//  names and pointers. Before the script engine starts, this mod points a few of
//  those entries at small thunks that call us and then jump to the original. It also
//  redirects four virtual functions while the loading screen is up.
//
//  Once the game removes the loading screen, the mod turns itself off until the game
//  is started again. The virtual functions get their original pointers back. The script
//  functions can't, because the script engine has already copied the addresses of our
//  thunks. From then on a thunk only compares one number and jumps to the original.
//  If the game never removes the loading screen, for example because of a script error,
//  the mod turns itself off when a world starts loading, or once the game has spent 30
//  seconds running normally without any more loading being done.
//
//  Drawing from a loading step takes time away from loading, so that is limited to
//  about a fifth of the loading time however slow the PC is.
//
//  Worked out from Steam 1.67.2. Everything is found at runtime by name or by
//  signature, so nothing here depends on a fixed address.
//    UI service, per-pass update            Steam 0x007F1530
//    UI clock, update                       Steam 0x00516AC0
//    StartupYield                           Steam 0x00EC0EA0
//    Loading screen, post a step            Steam 0x00EC8520
//    Loading screen, run a step             Steam 0x00EC8360
//    Loading screen, show a step            Steam 0x00EC7990
//    Loading screen, messages and timer     Steam 0x00EC7AF0
//    Timed effect, messages                 Steam 0x005172E0
//    Window manager, draw                   Steam 0x0050B270
//    Script host, wake a task               Steam 0x00D77FB0
//    Script host, C# UI handlers off?       Steam 0x007693D0
// ============================================================================

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <tlhelp32.h>
#include <intrin.h>
#include <stdint.h>
#include <initializer_list>

#define FLS_VERSION "0.4.5 (prototype)"

namespace {

// ---------------------------------------------------------------------------
// Small helpers. The mod uses kernel32 only.

int64_t g_ticksPerSecond = 1;
int64_t g_loadTime = 0;

int64_t Now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

uint32_t ToMicroseconds(int64_t ticks) {
    if (ticks <= 0) return 0;
    return static_cast<uint32_t>(ticks * 1000000 / g_ticksPerSecond);
}

bool SameText(const char* a, const char* b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

wchar_t g_basePath[MAX_PATH]; // this module's path without its extension
bool g_logEnabled = true;

// One log line, built without the C runtime.
class Line {
public:
    Line& S(const char* text) {
        while (*text) Put(*text++);
        return *this;
    }
    Line& U(uint32_t value) {
        char digits[10];
        int count = 0;
        do { digits[count++] = static_cast<char>('0' + value % 10); value /= 10; } while (value);
        while (count) Put(digits[--count]);
        return *this;
    }
    Line& Hex(uint32_t value) {
        S("0x");
        for (int shift = 28; shift >= 0; shift -= 4) Put("0123456789ABCDEF"[(value >> shift) & 15]);
        return *this;
    }
    // Microseconds as "123.4 ms"
    Line& Ms(uint32_t us) { return U(us / 1000).S(".").U(us / 100 % 10).S(" ms"); }
    // Microseconds as "12.345 s"
    Line& Sec(uint32_t us) {
        const uint32_t ms = us / 1000;
        U(ms / 1000).S(".");
        Put(static_cast<char>('0' + ms / 100 % 10));
        Put(static_cast<char>('0' + ms / 10 % 10));
        Put(static_cast<char>('0' + ms % 10));
        return S(" s");
    }
    // Seconds as "12.3 s"
    Line& Tenths(float seconds) {
        const uint32_t tenths = static_cast<uint32_t>(static_cast<int>(seconds * 10.0f + 0.5f));
        return U(tenths / 10).S(".").U(tenths % 10).S(" s");
    }
    // Appends the line to the log. Opened and closed each time, so the log is
    // complete up to the last line even if the game crashes.
    void Write() {
        if (!g_logEnabled) return;
        Put('\r');
        Put('\n');
        wchar_t path[MAX_PATH];
        LogPath(path);
        HANDLE file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return;
        DWORD written = 0;
        WriteFile(file, m_text, static_cast<DWORD>(m_length), &written, nullptr);
        CloseHandle(file);
    }
    // Text from Windows. Anything that isn't plain ASCII becomes a question mark.
    Line& W(const wchar_t* text) {
        for (; *text; ++text) Put(*text >= 32 && *text < 127 ? static_cast<char>(*text) : '?');
        return *this;
    }
    Line& Two(uint32_t value) { return value < 10 ? S("0").U(value) : U(value); }
    int Length() const { return m_length; }
    static void LogPath(wchar_t* out, const wchar_t* ext = L".log") {
        int i = 0;
        for (; g_basePath[i] && i < MAX_PATH - 15; ++i) out[i] = g_basePath[i];
        do { out[i++] = *ext; } while (*ext++);
    }

private:
    void Put(char c) {
        if (m_length < static_cast<int>(sizeof(m_text))) m_text[m_length++] = c;
    }
    char m_text[600];
    int m_length = 0;
};

// Seconds since this mod loaded, at the start of each timed line.
Line& Stamp(Line& line) { return line.S("[").Sec(ToMicroseconds(Now() - g_loadTime)).S("] "); }

// ---------------------------------------------------------------------------
// About this PC, for bug reports. Nothing personal: no user, computer or folder names.

bool Contains(const char* text, int length, const char* part) {
    for (int i = 0; i < length; ++i) {
        int j = 0;
        while (part[j] && i + j < length && text[i + j] == part[j]) ++j;
        if (!part[j]) return true;
    }
    return false;
}

// Keeps the last launch's log, because after a crash people start the game again
// before they think of the log. Returns true if that launch never got to the menu.
bool KeepPreviousLog() {
    wchar_t path[MAX_PATH], previous[MAX_PATH];
    Line::LogPath(path);
    Line::LogPath(previous, L".previous.log");
    if (!MoveFileExW(path, previous, MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(path);
        return false;
    }
    HANDLE file = CreateFileW(previous, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    static char text[32768];
    DWORD length = 0;
    const BOOL read = ReadFile(file, text, sizeof(text), &length, nullptr);
    CloseHandle(file);
    return read && length < sizeof(text) && Contains(text, static_cast<int>(length), "] Installed. ") && !Contains(text, static_cast<int>(length), "] Main menu reached");
}

const char* DriveKind(wchar_t letter) {
    wchar_t device[] = L"\\\\.\\C:";
    device[4] = letter;
    HANDLE drive = CreateFileW(device, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (drive == INVALID_HANDLE_VALUE) return "unknown drive type";
    STORAGE_PROPERTY_QUERY query = {};
    query.PropertyId = StorageDeviceSeekPenaltyProperty;
    query.QueryType = PropertyStandardQuery;
    DEVICE_SEEK_PENALTY_DESCRIPTOR answer = {};
    DWORD size = 0;
    const BOOL ok = DeviceIoControl(drive, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), &answer, sizeof(answer), &size, nullptr);
    CloseHandle(drive);
    if (!ok || size < sizeof(answer)) return "unknown drive type";
    return answer.IncursSeekPenalty ? "hard drive" : "SSD";
}

void LogPc() {
    SYSTEMTIME time = {};
    GetLocalTime(&time);
    { Line line; line.S("Started: ").U(time.wYear).S("-").Two(time.wMonth).S("-").Two(time.wDay).S(" ").Two(time.wHour).S(":").Two(time.wMinute).Write(); }

    Line line;
    int name[13] = {};
    __cpuid(name, static_cast<int>(0x80000000u));
    if (static_cast<uint32_t>(name[0]) >= 0x80000004u) {
        for (int i = 0; i < 3; ++i) __cpuid(name + i * 4, static_cast<int>(0x80000002u + i));
        name[12] = 0;
        char* text = reinterpret_cast<char*>(name); // padded with spaces, on some processors at the front
        for (int i = 47; i >= 0 && (text[i] == ' ' || !text[i]); --i) text[i] = 0;
        while (*text == ' ') ++text;
        line.S("PC: ").S(text);
    } else {
        line.S("PC: unknown processor");
    }
    SYSTEM_INFO system = {};
    GetSystemInfo(&system);
    MEMORYSTATUSEX memory = {};
    memory.dwLength = sizeof(memory);
    GlobalMemoryStatusEx(&memory);
    line.S(", ").U(system.dwNumberOfProcessors).S(" threads, ").U(static_cast<uint32_t>((memory.ullTotalPhys + (1u << 29)) >> 30)).S(" GB RAM, game on ");
    wchar_t game[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, game, MAX_PATH);
    line.S(game[1] == L':' ? DriveKind(game[0]) : "unknown drive type");

    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    typedef LONG(WINAPI* GetVersionFn)(OSVERSIONINFOW*);
    typedef void(WINAPI* GetRealVersionFn)(DWORD*, DWORD*, DWORD*);
    typedef const char*(__cdecl* GetWineVersionFn)();
    const auto getVersion = ntdll ? reinterpret_cast<GetVersionFn>(reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlGetVersion"))) : nullptr;
    const auto getRealVersion = ntdll ? reinterpret_cast<GetRealVersionFn>(reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlGetNtVersionNumbers"))) : nullptr;
    const auto getWineVersion = ntdll ? reinterpret_cast<GetWineVersionFn>(reinterpret_cast<void*>(GetProcAddress(ntdll, "wine_get_version"))) : nullptr;
    OSVERSIONINFOW version = {};
    version.dwOSVersionInfoSize = sizeof(version);
    const bool known = getVersion && getVersion(&version) == 0;
    // In compatibility mode, Windows gives an older version here. This one is always real.
    DWORD major = 0, minor = 0, build = 0;
    if (getRealVersion) getRealVersion(&major, &minor, &build);
    if (known && major && (major != version.dwMajorVersion || minor != version.dwMinorVersion)) {
        line.S(", Windows ").U(major).S(".").U(minor).S(".").U(build & 0xFFFF);
        line.S(" in compatibility mode for ").U(version.dwMajorVersion).S(".").U(version.dwMinorVersion);
    } else if (known) {
        line.S(", Windows ").U(version.dwMajorVersion).S(".").U(version.dwMinorVersion).S(".").U(version.dwBuildNumber);
    }
    if (getWineVersion) line.S(" (Wine ").S(getWineVersion()).S(")");
    line.Write();
}

// Names of the other mods, wrappers and overlays that load from the game's folder.
void LogOtherModules() {
    wchar_t folder[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, folder, MAX_PATH);
    int length = 0;
    for (int i = 0; folder[i]; ++i) {
        if (folder[i] == L'\\') length = i + 1;
    }
    HANDLE snapshot = INVALID_HANDLE_VALUE; // fails when something loads at the same moment
    for (int attempt = 0; attempt < 20 && snapshot == INVALID_HANDLE_VALUE; ++attempt) {
        if (attempt) Sleep(50);
        snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, 0);
    }
    if (snapshot == INVALID_HANDLE_VALUE) return;
    static MODULEENTRY32W entry;
    entry.dwSize = sizeof(entry);
    Line line;
    line.S("Also loaded from the game's folder:");
    int count = 0;
    bool first = true; // the first one is the game itself
    for (BOOL more = Module32FirstW(snapshot, &entry); more; more = Module32NextW(snapshot, &entry), first = false) {
        if (first) continue;
        const wchar_t end = entry.szExePath[length];
        entry.szExePath[length] = 0;
        folder[length] = 0;
        const bool here = lstrcmpiW(entry.szExePath, folder) == 0;
        entry.szExePath[length] = end;
        if (!here || lstrcmpiW(entry.szModule, L"FasterLoadingScreen.asi") == 0) continue;
        if (line.Length() > 480) { line.S(" and more"); break; }
        line.S(count++ ? ", " : " ").W(entry.szExePath + length);
    }
    CloseHandle(snapshot);
    if (!count) line.S(" nothing");
    line.Write();
}

// ---------------------------------------------------------------------------
// The game's image

struct Range {
    uint8_t* begin;
    uint8_t* end;
    bool Contains(uint32_t address) const {
        return address >= reinterpret_cast<uint32_t>(begin) && address < reinterpret_cast<uint32_t>(end);
    }
};

struct GameImage {
    Range code;        // .text
    Range data[8];     // everything else that is readable
    int dataCount;
    uint32_t timeDateStamp;
};

bool ReadGameImage(GameImage& image) {
    uint8_t* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!base) return false;
    const IMAGE_DOS_HEADER* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const IMAGE_NT_HEADERS32* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    image.timeDateStamp = nt->FileHeader.TimeDateStamp;
    image.code.begin = image.code.end = nullptr;
    image.dataCount = 0;
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
        Range range;
        range.begin = base + section->VirtualAddress;
        range.end = range.begin + section->Misc.VirtualSize;
        char name[9] = {};
        for (int c = 0; c < 8; ++c) name[c] = static_cast<char>(section->Name[c]);
        if (SameText(name, ".text")) image.code = range;
        else if ((SameText(name, ".rdata") || SameText(name, ".data")) && image.dataCount < 8) image.data[image.dataCount++] = range;
    }
    return image.code.begin && image.dataCount == 2;
}

const char* BuildName(uint32_t stamp) {
    switch (stamp) {
    case 0x6707155C: return "EA App 1.69.47.024017";
    case 0x568D4BAC: return "EA App 1.69.43.024017";
    case 0x52DEC247: return "Steam 1.67.2.024037";
    case 0x52D872DA: return "Retail 1.67.2.024002";
    default: return "unrecognised build";
    }
}

// Finds a pattern such as "8B 0D ?? ?? ?? ?? E8" that starts within the first
// `length` bytes.
uint8_t* FindPattern(uint8_t* start, int length, const char* pattern) {
    const auto digit = [](char c) { return c <= '9' ? c - '0' : c - 'A' + 10; };
    const uint8_t first = static_cast<uint8_t>(digit(pattern[0]) * 16 + digit(pattern[1])); // never a wildcard
    for (int offset = 0; offset < length; ++offset) {
        if (start[offset] != first) continue;
        const uint8_t* p = start + offset;
        const char* c = pattern;
        bool match = true;
        while (*c && match) {
            if (*c == ' ') { ++c; continue; }
            if (*c != '?') {
                match = *p == digit(c[0]) * 16 + digit(c[1]);
            }
            ++p;
            c += 2;
        }
        if (match) return start + offset;
    }
    return nullptr;
}

// Target of the call instruction (E8) at `call`.
uint8_t* CallTarget(uint8_t* call) { return call + 5 + *reinterpret_cast<int32_t*>(call + 1); }

void LogBytes(const char* what, const uint8_t* p, int count) {
    Line line;
    line.S("  ").S(what).S(" at ").Hex(reinterpret_cast<uint32_t>(p)).S(":");
    for (int i = 0; i < count; ++i) {
        const char hex[4] = { ' ', "0123456789ABCDEF"[p[i] >> 4], "0123456789ABCDEF"[p[i] & 15], 0 };
        line.S(hex);
    }
    line.Write();
}

// The UI service's per-pass update. It updates the UI clock, then processes UI
// messages, then updates the windows and hands the result to the render thread.
// It is a __thiscall member with two float arguments and uses none of the three,
// so __stdcall with two arguments has the same effect.
typedef void(__stdcall* UiUpdateFn)(float, float);

UiUpdateFn FindUiUpdate(const Range& code) {
    // push esi / call / call / mov esi,eax / test esi,esi / je / vtable+0x24 / vtable+0x28 / pop esi / ret 8
    static const uint8_t bytes[] = {
        0x56, 0xE8, 0, 0, 0, 0, 0xE8, 0, 0, 0, 0, 0x8B, 0xF0, 0x85, 0xF6, 0x74, 0x12, 0x8B, 0x06, 0x8B, 0x50, 0x24, 0x8B, 0xCE,
        0xFF, 0xD2, 0x8B, 0x06, 0x8B, 0x50, 0x28, 0x8B, 0xCE, 0xFF, 0xD2, 0x5E, 0xC2, 0x08, 0x00 };
    uint8_t* found = nullptr;
    for (uint8_t* p = code.begin; p + sizeof(bytes) <= code.end; ++p) {
        if (p[0] != 0x56 || p[1] != 0xE8) continue;
        bool match = true;
        for (unsigned i = 0; i < sizeof(bytes) && match; ++i) {
            const bool isCallTarget = (i >= 2 && i < 6) || (i >= 7 && i < 11);
            if (!isCallTarget && p[i] != bytes[i]) match = false;
        }
        if (!match) continue;
        if (found) return nullptr; // must be unique
        found = p;
    }
    return reinterpret_cast<UiUpdateFn>(found);
}

// If the update isn't found, log the code that comes closest, so the signature can
// be corrected for that game version.
void LogSimilarCode(const Range& code) {
    static const uint8_t core[] = { 0x8B, 0x50, 0x24, 0x8B, 0xCE, 0xFF, 0xD2, 0x8B, 0x06, 0x8B, 0x50, 0x28, 0x8B, 0xCE, 0xFF, 0xD2 };
    int logged = 0;
    for (uint8_t* p = code.begin + 32; p + 48 <= code.end && logged < 6; ++p) {
        unsigned i = 0;
        while (i < sizeof(core) && p[i] == core[i]) ++i;
        if (i < sizeof(core)) continue;
        LogBytes("Similar code", p - 24, 48);
        ++logged;
    }
    if (!logged) { Line line; line.S("  No similar code found").Write(); }
}

// Finds the { function, name } table entry for a script function.
struct ScriptFunctionEntry {
    void* function;
    const char* name;
};

// True for the game's own code, and for another mod's code if it got here first.
bool IsCode(const GameImage& image, const void* address) {
    if (image.code.Contains(reinterpret_cast<uint32_t>(address))) return true;
    MEMORY_BASIC_INFORMATION info;
    if (!address || !VirtualQuery(address, &info, sizeof(info)) || info.State != MEM_COMMIT) return false;
    return (info.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}

// The address of a string in the game's data, as used by the tables. Null if absent.
const char* FindString(const GameImage& image, const char* text, const char* after) {
    int length = 0;
    while (text[length]) ++length;
    for (int s = 0; s < image.dataCount; ++s) {
        const Range& strings = image.data[s];
        for (uint8_t* p = strings.begin + 1; p + length + 1 <= strings.end; ++p) {
            if (*p != static_cast<uint8_t>(text[0]) || p[-1] != 0 || p[length] != 0) continue;
            if (reinterpret_cast<const char*>(p) <= after) continue;
            if (SameText(reinterpret_cast<const char*>(p), text)) return reinterpret_cast<const char*>(p);
        }
    }
    return nullptr;
}

ScriptFunctionEntry* FindScriptFunction(const GameImage& image, const char* name) {
    for (const char* text = FindString(image, name, nullptr); text; text = FindString(image, name, text)) {
        for (int t = 0; t < image.dataCount; ++t) {
            const Range& tables = image.data[t];
            for (uint8_t* q = tables.begin; q + sizeof(ScriptFunctionEntry) <= tables.end; q += 4) {
                ScriptFunctionEntry* entry = reinterpret_cast<ScriptFunctionEntry*>(q);
                if (entry->name == text && IsCode(image, entry->function)) return entry;
            }
        }
    }
    return nullptr;
}

// Mono keeps its built-in functions in two arrays in the same order: the names, a
// null pointer, the functions, another null pointer.
struct BuiltInFunctions {
    const char** names = nullptr;
    void** functions = nullptr;
    int count = 0;
};

bool FindBuiltInFunctions(const GameImage& image, BuiltInFunctions& result) {
    const char* anchor = FindString(image, "type_is_assignable_from", nullptr);
    if (!anchor) return false;
    const auto isData = [&](uint32_t v) { return image.data[0].Contains(v) || image.data[1].Contains(v); };
    for (int t = 0; t < image.dataCount; ++t) {
        uint32_t* const begin = reinterpret_cast<uint32_t*>(image.data[t].begin);
        uint32_t* const end = reinterpret_cast<uint32_t*>(image.data[t].end) - 1;
        for (uint32_t* p = begin; p < end; ++p) {
            if (*p != reinterpret_cast<uint32_t>(anchor)) continue;
            uint32_t* first = p;
            while (first > begin && isData(first[-1])) --first;
            uint32_t* last = p;
            while (last < end && isData(*last)) ++last;
            const int count = static_cast<int>(last - first);
            uint32_t* const functions = last + 1;
            if (count < 200 || count > 2000 || functions + count >= end || *last || functions[count]) continue;
            bool allCode = true;
            for (int i = 0; i < count && allCode; ++i) allCode = IsCode(image, reinterpret_cast<void*>(functions[i]));
            if (!allCode) continue;
            result.names = reinterpret_cast<const char**>(first);
            result.functions = reinterpret_cast<void**>(functions);
            result.count = count;
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// The loading screen's own code and data

struct Stopwatch {
    int64_t start;       // 0 = not running
    int64_t accumulated;
    int32_t units;       // 1 = counts CPU cycles, otherwise performance counter ticks
    float scale;
};

// Offsets into the loading screen object. Checked against the game's code.
enum ScreenOffset {
    kMinTextTime = 0x250,     // 5 s
    kTextSwapTime = 0x254,    // 1 s
    kCopyrightTime = 0x258,   // 3 s
    kStepCount = 0x25C,
    kLayout = 0x27C,
    kTextWatch = 0x2A8,
    kAnimationWatch = 0x2C0,
    kAnimationTime = 0x2D8,
    kTextSwapping = 0x2E0,
    kAnimationPlaying = 0x2E2,
};

typedef void*(__cdecl* GetWindowManagerFn)();
typedef void*(__cdecl* GetScriptHostFn)();
typedef void(__cdecl* PostStepFn)(uint64_t taskToWake);
typedef float(__cdecl* GetAnimationTimeFn)(void* window);

struct ScreenCode {
    GetWindowManagerFn getWindowManager;
    GetScriptHostFn getScriptHost;
    PostStepFn postStep;
    GetAnimationTimeFn getAnimationTime;
    Stopwatch* uiClock;
    bool canWalkWindows;
    int32_t childOffset;  // from a window's place in its parent's list to the window
    void** uiUpdateSlot;  // the virtual function table entry for the UI update
};

// Follows StartupYield to the code behind it, checking every part. Returns null if
// everything matches, otherwise what didn't.
const char* FindScreenCode(const GameImage& image, void* startupYield, UiUpdateFn uiUpdate, ScreenCode& result, uint8_t*& where) {
    // `where` is only set to addresses in the game's code, because it gets logged.
    if (!image.code.Contains(reinterpret_cast<uint32_t>(startupYield))) return "StartupYield (another mod has replaced it)";
    where = static_cast<uint8_t*>(startupYield);
    if (!FindPattern(where, 1, "53 56 57 E8 ?? ?? ?? ?? 8B F0 8B 06 8B 90 18 01 00 00 8B CE FF D2 8B DA 8B F8 53 57 E8")) return "StartupYield";
    result.getScriptHost = reinterpret_cast<GetScriptHostFn>(CallTarget(where + 3));

    uint8_t* post = where = CallTarget(where + 28);
    if (!FindPattern(post, 1, "57 E8 ?? ?? ?? ?? 8B F8 85 FF")) return "PostStep";
    uint8_t* call = FindPattern(post, 0x80, "8B 17 8B 42 1C 56 68 ?? ?? ?? ?? 8B CF FF D0");
    if (!call) return "PostStep";
    result.postStep = reinterpret_cast<PostStepFn>(post);
    result.getWindowManager = reinterpret_cast<GetWindowManagerFn>(CallTarget(post + 1));

    uint8_t* callback = where = *reinterpret_cast<uint8_t**>(call + 7);
    if (!image.code.Contains(reinterpret_cast<uint32_t>(callback))) return "PostStep";
    if (!FindPattern(callback, 1, "8B 4C 24 08 8B 01 8B 50 04 FF D2 85 C0")) return "StepCallback";
    if (!FindPattern(callback, 0x40, "6A 00 68 81 B4 7C FC 8B C8 8B 82 F8 00 00 00 68 78 76 94 95 FF D0")) return "StepCallback";
    call = FindPattern(callback, 0x70, "8B 48 0C 8B 50 08 51 52 8B CE E8");
    if (!call) return "StepCallback";

    uint8_t* step = where = CallTarget(call + 10);
    static const char* const uses[] = {
        "83 86 5C 02 00 00 01",                              // ++stepCount
        "D9 9E D8 02 00 00",                                 // animationTime = ...
        "8D BE A8 02 00 00",                                 // textWatch
        "8D 8E C0 02 00 00",                                 // animationWatch
        "C6 86 E2 02 00 00 01",                              // animationPlaying = true
        "38 9E E0 02 00 00 75 ?? 38 9E E2 02 00 00 75",      // if (!textSwapping && !animationPlaying) wake
    };
    for (const char* use : uses) {
        if (!FindPattern(step, 0x170, use)) return "RunStep";
    }

    call = FindPattern(step, 0x60, "E8 ?? ?? ?? ?? D9 9E D8 02 00 00");
    if (!call) return "RunStep";
    uint8_t* show = where = CallTarget(call);
    if (!FindPattern(show, 0x20, "8B 87 5C 02 00 00 05 0F 41 EB 06 3D 23 41 EB 06")) return "ShowStep";
    call = FindPattern(show, 0x40, "8B 8F 7C 02 00 00 8B 11 56 6A 01 50 8B 82 F4 00 00 00 FF D0 8B F0 85 F6 74 ?? 56 E8");
    if (!call) return "ShowStep";
    result.getAnimationTime = reinterpret_cast<GetAnimationTimeFn>(CallTarget(call + 27));

    uint8_t* clock = where = CallTarget(reinterpret_cast<uint8_t*>(uiUpdate) + 1);
    call = FindPattern(clock, 0x80, "B9 ?? ?? ?? ?? E8 ?? ?? ?? ?? D9 1D");
    if (!call) return "UiClock";
    const uint32_t watch = *reinterpret_cast<uint32_t*>(call + 1);
    if (!image.data[0].Contains(watch) && !image.data[1].Contains(watch)) return "UiClock";
    result.uiClock = reinterpret_cast<Stopwatch*>(watch);

    where = reinterpret_cast<uint8_t*>(uiUpdate);
    result.uiUpdateSlot = nullptr;
    for (int t = 0; t < image.dataCount; ++t) {
        for (uint8_t* p = image.data[t].begin; p + 4 <= image.data[t].end; p += 4) {
            if (*reinterpret_cast<uint8_t**>(p) != where) continue;
            if (result.uiUpdateSlot) return "UI update table (found more than one)";
            result.uiUpdateSlot = reinterpret_cast<void**>(p);
        }
    }
    return result.uiUpdateSlot ? nullptr : "UI update table";
}

// ---------------------------------------------------------------------------
// Startup state. Everything below runs on the script thread, except where noted.

typedef uint64_t(__cdecl* GetCurrentTaskFn)();

UiUpdateFn g_uiUpdate = nullptr;
GetCurrentTaskFn g_getCurrentTask = nullptr;

bool g_enabled = true;         // ini: Enabled. 0 = only measure, for comparison
bool g_dontWait = true;        // ini: DontWait. 0 = keep the game's waits
bool g_smooth = true;          // ini: Smooth. 0 = never use the render thread
float g_catchUp = 5.0f;        // ini: CatchUp, in seconds
bool g_adapt = true;           // ini: Adapt. 0 = the same CatchUp on every PC
float g_maxSpeed = 3.0f;       // ini: MaxSpeed
int64_t g_frameTicks = 0;      // ini: FrameMs

volatile LONG g_watching = 1;       // until the main menu. Our thunks do nothing after that
volatile LONG g_startupActive = 0;  // from the first checkpoint to the main menu
bool g_startupFinished = false;
DWORD g_scriptThread = 0;
uint64_t g_startupTask = 0;
bool g_waitingAtCheckpoint = false;
bool g_updating = false;

int64_t g_checkpointTime = 0;
int64_t g_resumeTime = 0;
int64_t g_lastFrame = 0;       // when the last UI update finished
int64_t g_nextFrame = 0;       // earliest time for the next one
int64_t g_firstCheckpoint = 0;
int64_t g_totalWait = 0;
int64_t g_menuAt = 0;               // when the main menu opened, or when the mod gave up
bool g_gaveUp = false;              // the backup shut-off was used
bool g_uiUpdateRestored = false;    // the game's UI update no longer goes through us
int64_t g_idleTime = 0;             // time in the main loop since loading last got further
int64_t g_lastTurn = 0;             // when the main loop last took a turn
bool g_tookOver = false;            // loading didn't wait for the animations this launch
volatile LONG g_backgroundMs = -1;  // how long another window was in front while loading. -1 = unknown

// How often the game's main loop runs, measured just after the menu opens: normally 30
// times a second, and more with mods like Smooth Patch. The loop updates the UI once
// each time, and that goes through our function anyway.
struct TickMeter {
    uint16_t counts[1280];    // by length, in steps of 50 microseconds
    uint32_t total;
    int64_t last;
    // Returns false once it has seen enough.
    bool Add(int64_t now) {
        if (now - g_menuAt > g_ticksPerSecond * 5 / 2) return false;
        if (now - g_menuAt < g_ticksPerSecond / 2) return true;
        if (last) {
            const uint32_t slot = ToMicroseconds(now - last) / 50;
            ++counts[slot < 1280 ? slot : 1279];
            ++total;
        }
        last = now;
        return true;
    }
    // Seconds between two of them, leaving out hitches. 0 = unknown
    float Typical() const {
        if (total < 10) return 0.0f;
        uint32_t seen = 0, slot = 0;
        while ((seen += counts[slot]) * 2 < total) ++slot;
        return (static_cast<float>(slot) + 0.5f) * 0.00005f;
    }
};
TickMeter g_ticks = {};
int64_t g_totalUpdate = 0;
uint32_t g_checkpoints = 0;
uint32_t g_frames = 0;
uint32_t g_framesThisStep = 0;
uint32_t g_otherTaskCalls = 0;
uint32_t g_lowStackSkips = 0;
uint32_t g_leastStack = 0xFFFFFFFF;
int64_t g_slowestUpdate = 0;
int64_t g_longestThisStep = 0;

struct Hitch {
    int64_t length;
    int64_t at;
    uint32_t checkpoint;
    uint32_t shown;
    const char* before;
    const char* after;
};
Hitch g_hitches[12] = {};
const char* g_previousCall = "start";
const char* g_currentCall = "start";

// The queue. Checkpoints passed but not shown yet = g_checkpoints - g_shown.
ScreenCode g_code = {};
bool g_haveCode = false;
uint8_t* g_screen = nullptr;   // the loading screen, once found. Null = the game's own behaviour
uint32_t g_firstStep = 0;
uint32_t g_shown = 0;
int64_t g_shownAt = 0;
float g_speed = 1.0f;          // now
float g_pace = 1.0f;           // where g_speed is heading
bool g_loadingDone = false;
bool g_stepsDone = false;
bool g_finished = false;       // everything has been played, the menu may load
bool g_menuLoading = false;
bool g_stoppedDrawing = false; // the wait was cut short because nobody could see it
int g_openEntries = 0;         // load events that have begun but not ended. 0 = the whole startup list is done
int64_t g_finishedAt = 0;
int64_t g_lastUiUpdate = 0;
uint32_t g_longestQueue = 0;
float g_highestSpeed = 1.0f;
int64_t g_fasterTime = 0;
int64_t g_heldTime = 0;
int64_t g_finishTime = 0;
int64_t g_tailTime = 0;
float g_longestBacklog = 0.0f;
float g_messageAge = 0.0f;     // how long the loading message's timer had been running at the first checkpoint

// Loading screen steps by number. Steps 1 to 19 can have an animation.
struct Step {
    void* window;      // the window with its animation
    float length;      // seconds, as the game sees it
    int64_t reached;   // when loading got to the checkpoint
    int64_t started;
    int64_t ended;
};
constexpr uint32_t kMaxSteps = 64;
Step g_steps[kMaxSteps] = {};

// How evenly things happen
struct Intervals {
    uint32_t counts[5];  // up to 20, 34, 50, 100 ms, and longer
    uint32_t longest;
    void Add(int64_t ticks) {
        const uint32_t us = ToMicroseconds(ticks);
        if (us > longest) longest = us;
        ++counts[us <= 20000 ? 0 : us <= 34000 ? 1 : us <= 50000 ? 2 : us <= 100000 ? 3 : 4];
    }
    void Write(const char* what) const {
        Line line;
        line.S("  ").S(what).S(": ").U(counts[0]).S(" within 20 ms, ").U(counts[1]).S(" within 34 ms, ").U(counts[2]).S(" within 50 ms, ").U(counts[3]).S(" within 100 ms, ").U(counts[4]).S(" longer, longest ").Ms(longest).Write();
    }
};
Intervals g_updateIntervals = {};
Intervals g_drawIntervals = {};   // render thread only

// Whose turn it is to touch the UI, and the state above. The render thread only
// ever takes it if it is free, and never waits, so the two can't block each other.
enum Owner : LONG { kFree, kRenderThread, kScriptThread };
volatile LONG g_owner = kScriptThread;
bool g_canShare = false;             // everything needed for sharing is in place
volatile DWORD g_updatingThread = 0; // the render thread, while it runs a UI update
volatile uint32_t g_lastDrawLow = 0; // when the render thread last updated the UI (low half)
volatile uint32_t g_lastFrameLow = 0; // when it last drew a frame at all (low half)
uint32_t g_renderUpdates = 0;
uint32_t g_takenBack = 0;
uint32_t g_handlersRegistered = 0;
uint32_t g_eventsDropped = 0;
Range g_gameCode = {};
bool g_haveGate = false;
bool g_haveUiTable = false;

void TakeUi() {
    if (g_owner == kScriptThread) return;
    while (InterlockedCompareExchange(&g_owner, kScriptThread, kFree) != kFree) Sleep(0);
}

void ShareUi() {
    if (g_canShare && !g_stepsDone && g_owner == kScriptThread) InterlockedExchange(&g_owner, kFree);
}

// False when the window is minimized, for example.
bool RenderThreadIsDrawing(int64_t now) {
    return g_canShare && static_cast<uint32_t>(now) - g_lastDrawLow < static_cast<uint32_t>(g_ticksPerSecond / 8);
}

void RecordGap(int64_t gap, int64_t now, const char* call);

template <typename T> T& ScreenField(ScreenOffset offset) { return *reinterpret_cast<T*>(g_screen + offset); }

// A virtual call on one of the game's objects.
template <typename R, typename... Args> R CallVirtual(void* object, int slot, Args... args) {
    typedef R(__thiscall* Fn)(void*, Args...);
    return (*reinterpret_cast<Fn**>(object))[slot](object, args...);
}

// The game runs this from inside a UI update. It looks up the loading screen the
// same way the game's own step callback does.
void __cdecl FindScreen(void*, void* context) {
    void* root = context ? CallVirtual<void*>(context, 1) : nullptr;
    void* found = root ? CallVirtual<void*>(root, 62, 0x95947678u, 0xFC7CB481u, 0) : nullptr;
    if (!found) return;
    g_screen = static_cast<uint8_t*>(found);
    if (ScreenField<float>(kMinTextTime) != 5.0f || ScreenField<float>(kTextSwapTime) != 1.0f || ScreenField<float>(kCopyrightTime) != 3.0f ||
        ScreenField<uint32_t>(kStepCount) > 100 || g_code.uiClock->units == 1 || ScreenField<Stopwatch>(kTextWatch).units == 1 ||
        ScreenField<Stopwatch>(kAnimationWatch).units == 1) {
        g_screen = nullptr;
        return;
    }
    CallVirtual<int>(found, 0); // add a reference
    g_firstStep = ScreenField<uint32_t>(kStepCount);

    // Look up every step's animation the way the game does when it shows the step.
    void* layout = ScreenField<void*>(kLayout);
    for (uint32_t step = 1; layout && step < 20; ++step) {
        void* window = CallVirtual<void*>(layout, 61, 0x06EB410Fu + step, 1);
        if (!window) continue;
        g_steps[step].window = window;
        g_steps[step].length = g_code.getAnimationTime(window);
    }
}

bool StepIs(uint32_t step, float length) {
    const float difference = g_steps[step].length - length;
    return g_steps[step].window && difference > -0.05f && difference < 0.05f;
}

// Which pack's loading screen this is, going by how long its animations are.
const char* ScreenName() {
    bool early = false;
    for (uint32_t step = 1; step < 10; ++step) early = early || g_steps[step].window;
    if (!early) return StepIs(10, 0.5f) ? "Into the Future" : "unknown";
    if (StepIs(4, 10.0f)) return "Seasons";
    if (StepIs(4, 8.0f)) return "University Life";
    if (StepIs(4, 4.0f) && g_steps[6].window) return "Pets";
    if (StepIs(4, 3.0f) && StepIs(5, 4.0f)) return "Showtime";
    if (StepIs(4, 3.2f)) return "Generations";
    if (StepIs(4, 2.9f)) return g_steps[3].window ? "Late Night" : "Island Paradise";
    if (StepIs(3, 2.0f)) return "World Adventures";
    if (StepIs(5, 1.0f) && StepIs(6, 1.0f) && StepIs(7, 1.0f)) return "Supernatural";
    if (StepIs(2, 0.7f)) return "Ambitions";
    if (StepIs(1, 0.75f)) return "Outdoor Living, Town Life, Master Suite, Sweet Treats or Diesel Stuff";
    if (StepIs(1, 1.0f)) return "Base Game, High-End Loft, Fast Lane, 70s 80s & 90s or Movie Stuff";
    return "unknown";
}

void LogScreen() {
    { Line line; line.S("  Loading screen: ").S(ScreenName()).Write(); }
    Line line;
    line.S("  Animation lengths by step:");
    for (uint32_t step = 1; step < 20; ++step) {
        if (!g_steps[step].window) continue;
        const uint32_t hundredths = static_cast<uint32_t>(static_cast<int>(g_steps[step].length * 100.0f + 0.5f));
        line.S(" ").U(step).S("=").U(hundredths / 100).S(".").Two(hundredths % 100);
    }
    line.Write();
}

// True when the last step we sent has started and its animation is over.
bool ScreenIsIdle() {
    return ScreenField<uint32_t>(kStepCount) == g_firstStep + g_shown && !ScreenField<uint8_t>(kAnimationPlaying) && !ScreenField<uint8_t>(kTextSwapping);
}

void Shift(Stopwatch& watch, int64_t ticks) {
    if (watch.start) watch.accumulated += ticks;
}

float AnimationTimeLeft();

float Seconds(int64_t ticks) {
    return static_cast<float>(static_cast<int>(ticks)) / static_cast<float>(static_cast<int>(g_ticksPerSecond));
}

float Elapsed(const Stopwatch& watch, int64_t now) {
    return watch.start ? Seconds(now - watch.start + watch.accumulated) : 0.0f;
}

float StepLength(uint32_t step) { return step < kMaxSteps ? g_steps[step].length : 0.0f; }

// Seconds of animation left to play at normal speed.
float Backlog(int64_t now) {
    float seconds = 0.0f;
    if (ScreenField<uint32_t>(kStepCount) != g_firstStep + g_shown) {
        seconds += StepLength(g_firstStep + g_shown); // sent, but not started yet
    } else if (ScreenField<uint8_t>(kAnimationPlaying)) {
        const float left = ScreenField<float>(kAnimationTime) - Elapsed(ScreenField<Stopwatch>(kAnimationWatch), now);
        if (left > 0.0f) seconds += left;
    }
    for (uint32_t i = g_shown + 1; i <= g_checkpoints; ++i) seconds += StepLength(g_firstStep + i);
    // The loading message changes at the first step after five seconds, which takes one.
    if (g_shown < g_checkpoints && Elapsed(ScreenField<Stopwatch>(kTextWatch), now) >= 5.0f) seconds += 1.0f;
    return seconds;
}

// When loading reaches each checkpoint on the PC this mod was tuned on, in hundredths
// of a second after the first one. Average of four launches with every expansion and
// stuff pack and many mods. From the third on, they were within 3% of each other.
const uint16_t kReferenceTimes[] = { 0, 79, 473, 476, 519, 565, 566, 706, 1208, 1235, 1235, 1235, 1237, 1244, 1245, 1246, 1252, 1360, 1910, 1927, 1929, 1931, 1933, 1944, 1947 };
constexpr uint32_t kReferenceCount = sizeof(kReferenceTimes) / sizeof(kReferenceTimes[0]);
constexpr float kSlowestFactor = 10.0f;
constexpr uint32_t kRecentTime = 400; // judge by at least this much of the reference launch
int64_t g_arrivals[kReferenceCount];
float g_loadFactor = 1.0f; // how long loading takes here, compared to that PC

float LoadFactor(uint32_t from, uint32_t to, int64_t time) {
    return Seconds(time - g_arrivals[from]) * 100.0f / static_cast<float>(kReferenceTimes[to] - kReferenceTimes[from]);
}

// Judges by the last few seconds of loading, not by the whole launch: a PC with a slow
// hard drive but a fast processor can start slowly and then speed up a lot.
void UpdateLoadFactor(int64_t now) {
    if (g_loadingDone || g_checkpoints < 1 || g_checkpoints > kReferenceCount) return;
    const uint32_t at = g_checkpoints - 1;
    uint32_t from = 0;
    while (from + 1 < at && kReferenceTimes[at] - kReferenceTimes[from + 1] >= kRecentTime) ++from;
    float factor = g_loadFactor;
    if (kReferenceTimes[at] - kReferenceTimes[from] >= kRecentTime) factor = LoadFactor(from, at, g_arrivals[at]);
    // If this step is already taking longer than that, the PC is slower than it looked.
    if (at + 1 < kReferenceCount) {
        const float soFar = LoadFactor(from, at + 1, now);
        if (soFar > factor) factor = soFar;
    }
    g_loadFactor = factor;
}

// Seconds the game would have waited at the checkpoints of this launch: for each step's
// animation, or a second when the loading message changes. The copyright notice is
// replaced at the first step after three seconds, counted from when the loading screen
// opened, and every message after that at the first step after five. Such a wait ends
// about two and a half turns of the main loop late, and a checkpoint without one still
// takes about a turn. That can match all 25 waits of each of four launches without the
// mod to 0.2 s. A launch with the mod can be a second off, because loading that runs
// slightly faster or slower can add or remove a message change.
float GameWaits(float tick) {
    const uint32_t count = g_checkpoints < kReferenceCount ? g_checkpoints : kReferenceCount;
    float time = 0.0f, total = 0.0f;
    float messageAt = -g_messageAge, messageTime = 3.0f;
    for (uint32_t i = 0; i < count; ++i) {
        float wait = StepLength(g_firstStep + i + 1);
        if (time - messageAt >= messageTime) {
            if (wait < 1.0f) wait = 1.0f;
            messageAt = time + 1.0f;
            messageTime = 5.0f;
        }
        wait += wait > 0.0f ? tick * 2.5f : tick;
        total += wait;
        time += wait;
        if (i + 1 < count) time += Seconds(g_arrivals[i + 1] - g_arrivals[i]);
    }
    return total;
}

// Seconds the animations get to catch up while the game is still loading. A faster PC
// gets no less than CatchUp: rushing the animations there would save a second or two at
// the end, but they would look worse than on a slower PC.
float CatchUpTime() {
    if (!g_adapt || g_loadFactor <= 1.0f) return g_catchUp;
    return g_catchUp * (g_loadFactor < kSlowestFactor ? g_loadFactor : kSlowestFactor);
}

// Decides how far animations move this update. The loading screen's own timers get
// the same treatment as the UI clock, so they still end together.
void ControlClock(int64_t now) {
    // After a hitch, continue instead of skipping ahead.
    const int64_t passed = now - g_lastUiUpdate;
    const int64_t longest = g_ticksPerSecond / 15;
    const int step = static_cast<int>(passed < longest ? passed : longest);

    // Pick a speed that clears the backlog in time, and keep it until that's done, so
    // one animation never plays at several speeds.
    float backlog = Backlog(now);
    if (g_loadingDone) {
        const float left = AnimationTimeLeft();
        if (left > backlog) backlog = left;
    }
    if (backlog > g_longestBacklog) g_longestBacklog = backlog;
    if (g_checkpoints - g_shown > g_longestQueue) g_longestQueue = g_checkpoints - g_shown;
    if (backlog < 0.02f) g_pace = 1.0f;
    UpdateLoadFactor(now);
    float needed = backlog / (g_loadingDone ? g_catchUp * 0.5f : CatchUpTime());
    if (needed > g_maxSpeed) needed = g_maxSpeed;
    if (needed > g_pace) g_pace = needed;

    const float change = 4.0f * Seconds(step); // no sudden changes
    if (g_speed < g_pace) g_speed = g_speed + change < g_pace ? g_speed + change : g_pace;
    else g_speed = g_speed - change > g_pace ? g_speed - change : g_pace;
    if (g_speed > g_highestSpeed) g_highestSpeed = g_speed;
    if (g_speed > 1.05f) g_fasterTime += step;
    g_heldTime += passed - step;

    const int64_t ticks = static_cast<int>(static_cast<float>(step) * g_speed) - passed;
    Shift(*g_code.uiClock, ticks);
    Shift(ScreenField<Stopwatch>(kTextWatch), ticks);
    Shift(ScreenField<Stopwatch>(kAnimationWatch), ticks);
}

// ---------------------------------------------------------------------------
// What is really still moving
//
// A timed effect moves its progress from -delay to 1 + end delay, in units of its
// own time, and shows it clamped to 0..1. Two-stage groups play backwards when their
// window appears, and then the end delay comes first. The game's length function
// leaves that out.

enum EffectOffset {
    kEffectTime = 0x18,
    kEffectTarget = 0x40,
    kEffectProgress = 0x48,
    kEffectForwardEnd = 0x4C,
    kEffectLoops = 0x61,
    kEffectRunning = 0x64,
};
void* g_effectMessages = nullptr; // the function all timed effects share, once checked

bool IsTimedEffect(void* messages) {
    if (messages == g_effectMessages) return true;
    if (g_effectMessages || !g_gameCode.Contains(reinterpret_cast<uint32_t>(messages))) return false;
    static const char* const uses[] = {
        "F3 0F 10 46 48 F3 0F 10 56 40 F3 0F 10 0D ?? ?? ?? ?? F3 0F 5C 4E 58", // progress, target, UI clock - start
        "F3 0F 5E 4E 18",                                                       // ... / time
        "8A 4E 61 84 C9",                                                       // if (loops)
        "8A 5E 64 C6 46 64 00",                                                 // running = false
        "F3 0F 10 46 4C",                                                       // forward end
    };
    for (const char* use : uses) {
        if (!FindPattern(static_cast<uint8_t*>(messages), 0x680, use)) return false;
    }
    g_effectMessages = messages;
    return true;
}

// Seconds until an effect stops changing anything on screen, at normal speed.
float EffectTimeLeft(const uint8_t* effect) {
    if (!IsTimedEffect((*reinterpret_cast<void** const*>(effect))[6])) return 0.0f;
    const auto number = [effect](EffectOffset offset) { return *reinterpret_cast<const float*>(effect + offset); };
    if (!effect[kEffectRunning] || effect[kEffectLoops]) return 0.0f;
    const bool forward = number(kEffectTarget) == number(kEffectForwardEnd);
    const float left = forward ? 1.0f - number(kEffectProgress) : number(kEffectProgress);
    return left > 0.0f ? left * number(kEffectTime) : 0.0f;
}

float WindowTimeLeft(void* window, int depth) {
    float longest = 0.0f;
    uint8_t* effect = nullptr;
    for (int i = 0; i < 64; ++i) {
        effect = CallVirtual<uint8_t*>(window, 68, effect);
        if (!effect) break;
        const float left = EffectTimeLeft(effect);
        if (left > longest) longest = left;
    }
    if (depth == 0) return longest;
    void** child = nullptr;
    void** end = nullptr;
    CallVirtual<void*>(window, 52, &child);
    CallVirtual<void*>(window, 53, &end);
    for (int i = 0; i < 256 && child && child != end; ++i, child = static_cast<void**>(*child)) {
        const float left = WindowTimeLeft(reinterpret_cast<uint8_t*>(child) + g_code.childOffset, depth - 1);
        if (left > longest) longest = left;
    }
    return longest;
}

float AnimationTimeLeft() {
    float longest = 0.0f;
    if (!g_code.canWalkWindows) return longest;
    for (uint32_t i = 1; i < 20; ++i) {
        if (!g_steps[i].window || !g_steps[i].started) continue;
        const float left = WindowTimeLeft(g_steps[i].window, 5);
        if (left > longest) longest = left;
    }
    return longest;
}

// Nobody waits for the animation, so the game is told to wake a task that doesn't
// exist. It looks the task up, doesn't find it, and does nothing.
constexpr uint32_t kNobodyLow = 0xFFFFFFF0u;
constexpr uint32_t kNobodyHigh = 0xFFFFFFFFu;
constexpr uint64_t kNobody = (static_cast<uint64_t>(kNobodyHigh) << 32) | kNobodyLow;

void ShowNextStep(int64_t now) {
    if (g_shown && ScreenIsIdle() && g_firstStep + g_shown < kMaxSteps && !g_steps[g_firstStep + g_shown].ended) g_steps[g_firstStep + g_shown].ended = now;
    if (g_shown == g_checkpoints) return;
    // An animation that never reports its end must not block the rest.
    const bool stuck = g_shown && now - g_shownAt > g_ticksPerSecond * 30;
    if (!ScreenIsIdle() && !stuck) return;
    if (stuck) g_firstStep = ScreenField<uint32_t>(kStepCount) - g_shown;
    g_code.postStep(kNobody);
    ++g_shown;
    g_shownAt = now;
    if (g_firstStep + g_shown < kMaxSteps) g_steps[g_firstStep + g_shown].started = now;
}

// One UI update while we control the screen. Runs on whichever thread's turn it is.
void RunUiUpdate(int64_t now, const char* source) {
    const int64_t passed = now - g_lastUiUpdate;
    g_updateIntervals.Add(passed);
    if (passed > g_frameTicks) RecordGap(passed, now, source);
    ControlClock(now);
    ShowNextStep(now);
    g_lastUiUpdate = now;
    ++g_framesThisStep;
    g_uiUpdate(0.0f, 0.0f);
}

void CheckProgress(int64_t now);
void RestoreUiUpdate();

// Every UI update from the script thread goes through here, ours and the game's own.
void __stdcall OnUiUpdate(float a, float b) {
    const bool ours = g_updating;
    if (g_startupActive && !ours && GetCurrentThreadId() == g_scriptThread) CheckProgress(Now()); // may turn everything off
    if (!g_startupActive || GetCurrentThreadId() != g_scriptThread) {
        // Afterwards this only measures the game's ticks for the log, for a few seconds.
        if (g_startupFinished && GetCurrentThreadId() == g_scriptThread && !(g_logEnabled && g_ticks.Add(Now()))) RestoreUiUpdate();
        g_uiUpdate(a, b);
        return;
    }

    if (!ours) TakeUi();
    const int64_t now = Now();
    g_updating = true; // a loading call from inside the update must not start another one
    if (g_screen) RunUiUpdate(now, ours ? g_currentCall : "main loop");
    else g_uiUpdate(a, b);
    g_updating = ours;
    if (!ours) {
        if (!g_screen && now - g_lastFrame > g_frameTicks) RecordGap(now - g_lastFrame, now, "main loop");
        g_previousCall = "main loop";
        g_lastFrame = Now();
        g_nextFrame = g_lastFrame + g_frameTicks;
    }
}

// ---------------------------------------------------------------------------
// The render thread's part. These replace virtual functions of the window manager
// and the script host while the loading screen is up. __fastcall with an unused
// second argument receives the same registers and stack as the originals' __thiscall.

struct Redirect {
    void** slot;
    void* original;
};
Redirect g_draw = {}, g_wakeTask = {}, g_handlersOff = {};

// The window manager draws the UI. Called on the render thread, once per frame.
void __fastcall OnDraw(void* self, void*, void* target) {
    if (g_startupActive) {
        static int64_t lastDraw = 0;
        const int64_t now = Now();
        if (lastDraw) g_drawIntervals.Add(now - lastDraw);
        lastDraw = now;
        g_lastFrameLow = static_cast<uint32_t>(now);
        if (InterlockedCompareExchange(&g_owner, kRenderThread, kFree) == kFree) {
            if (g_screen && now - g_lastUiUpdate > g_ticksPerSecond / 300) {
                g_updatingThread = GetCurrentThreadId();
                RunUiUpdate(now, "drawn frame");
                g_updatingThread = 0;
                ++g_renderUpdates;
                g_lastDrawLow = static_cast<uint32_t>(now);
            }
            InterlockedExchange(&g_owner, kFree);
        }
    }
    reinterpret_cast<void(__thiscall*)(void*, void*)>(g_draw.original)(self, target);
}

// The loading screen wakes the task that waits for its animation. Ours doesn't
// exist, and the script host must not be asked about it from the render thread.
void __fastcall OnWakeTask(void* self, void*, uint32_t low, uint32_t high, uint32_t argument) {
    if (low == kNobodyLow && high == kNobodyHigh) return;
    reinterpret_cast<void(__thiscall*)(void*, uint32_t, uint32_t, uint32_t)>(g_wakeTask.original)(self, low, high, argument);
}

// The game asks this before it calls any UI event handler written in C#, and drops
// the event if the answer is yes. The script engine can't run on the render thread.
uint32_t __fastcall OnAreHandlersOff(void* self, void*) {
    if (g_updatingThread && g_updatingThread == GetCurrentThreadId()) { ++g_eventsDropped; return 1; }
    return reinterpret_cast<uint32_t(__thiscall*)(void*)>(g_handlersOff.original)(self);
}

bool ChangePointer(void** pointer, void* value);

// Returns null if the render thread can take over the updates, otherwise the reason.
const char* SetUpSharing(void* windowManager) {
    if (!g_smooth) return "Smooth=0";
    if (!g_haveUiTable) return "the script functions for the UI weren't found";
    if (!g_haveGate) return "the check before C# UI handlers wasn't found";
    void* host = g_code.getScriptHost();
    if (!host) return "no script host";
    void** managerTable = *static_cast<void***>(windowManager);
    void** hostTable = *static_cast<void***>(host);
    g_draw = { managerTable + 12, managerTable[12] };
    g_wakeTask = { hostTable + 73, hostTable[73] };
    g_handlersOff = { hostTable + 13, hostTable[13] };

    const auto matches = [](void* function, const char* start, const char* later) {
        uint8_t* p = static_cast<uint8_t*>(function);
        return g_gameCode.Contains(reinterpret_cast<uint32_t>(p)) && FindPattern(p, 1, start) && (!later || FindPattern(p, 0x100, later));
    };
    if (!matches(g_draw.original, "53 56 8B F1 83 7E 2C 00 57 75", "8D 7E 38 68")) return "the window manager's draw function is different";
    if (!matches(g_wakeTask.original, "83 EC 54 56 57 8B F9", "C2 0C 00")) return "the script host's wake function is different";
    if (!matches(g_handlersOff.original, "8A 81 ?? ?? ?? ?? C3", nullptr)) return "the script host's handler check is different";

    if (!ChangePointer(g_wakeTask.slot, reinterpret_cast<void*>(&OnWakeTask)) || !ChangePointer(g_handlersOff.slot, reinterpret_cast<void*>(&OnAreHandlersOff)) ||
        !ChangePointer(g_draw.slot, reinterpret_cast<void*>(&OnDraw))) return "couldn't change the function tables";
    g_canShare = true;
    return nullptr;
}

void RemoveSharing() {
    const auto restore = [](const Redirect& redirect, void* ours) {
        if (redirect.slot && *redirect.slot == ours) ChangePointer(redirect.slot, redirect.original);
    };
    restore(g_draw, reinterpret_cast<void*>(&OnDraw));
    restore(g_wakeTask, reinterpret_cast<void*>(&OnWakeTask));
    restore(g_handlersOff, reinterpret_cast<void*>(&OnAreHandlersOff));
}

// If another mod has redirected it after us, ours has to stay, and only passes it on.
void RestoreUiUpdate() {
    if (g_uiUpdateRestored || !g_haveCode || *g_code.uiUpdateSlot != reinterpret_cast<void*>(&OnUiUpdate)) return;
    g_uiUpdateRestored = ChangePointer(g_code.uiUpdateSlot, reinterpret_cast<void*>(g_uiUpdate));
}

// Turns the mod off until the game is started again.
void ShutOff(int64_t now) {
    if (g_screen) {
        RemoveSharing();
        CallVirtual<int>(g_screen, 1); // release our reference
    }
    InterlockedExchange(&g_startupActive, 0);
    InterlockedExchange(&g_watching, 0);
    g_screen = nullptr;
    g_menuAt = now;
    g_startupFinished = true;
}

// The backup, for when the game never removes the loading screen. Whatever it does
// next, it does without us.
void GiveUp(const char* why) {
    if (g_startupFinished) return;
    if (g_startupActive) TakeUi();
    else g_scriptThread = GetCurrentThreadId(); // never saw a checkpoint
    g_gaveUp = true;
    ShutOff(Now());
    Line line;
    Stamp(line).S("Turned off early: ").S(why).Write();
}

// Called once per turn of the main loop. The loop gets no turns while a loading step
// is running, so a slow PC isn't mistaken for a stuck one: only time in which the game
// runs normally and nothing is loading counts.
constexpr int kStuckSeconds = 30;

void CheckProgress(int64_t now) {
    const int64_t passed = now - g_lastTurn;
    const int64_t longest = g_ticksPerSecond / 10;
    g_lastTurn = now;
    g_idleTime += passed < longest ? passed : longest;
    if (g_idleTime > g_ticksPerSecond * kStuckSeconds) GiveUp("loading stopped before the main menu opened");
}

void RecordGap(int64_t gap, int64_t now, const char* call) {
    if (gap > g_longestThisStep) g_longestThisStep = gap;
    int slot = -1;
    for (int i = 0; i < 12; ++i) {
        if (gap > g_hitches[i].length) { slot = i; break; }
    }
    if (slot < 0) return;
    for (int i = 11; i > slot; --i) g_hitches[i] = g_hitches[i - 1];
    g_hitches[slot] = { gap, now, g_checkpoints, g_shown, g_previousCall, call };
}

// Bytes left on this thread's stack. The script thread has 512 KB. The main loop
// updates the UI from near the bottom of it, but we do it from deeper down.
uint32_t StackLeft() {
    const uint32_t lowestAddress = __readfsdword(0xE0C); // TEB.DeallocationStack
    volatile char here = 0;
    return reinterpret_cast<uint32_t>(&here) - lowestAddress;
}
constexpr uint32_t kStackNeeded = 128 * 1024;

void DrawFrame(int64_t now) {
    int64_t end = now;
    if (g_enabled) {
        if (!g_frames && !g_screen) { Line line; Stamp(line).S("Drawing the first frame during loading").Write(); }
        g_updating = true;
        OnUiUpdate(0.0f, 0.0f);
        g_updating = false;
        end = Now();
    }
    const int64_t cost = end - now;
    g_totalUpdate += cost;
    if (cost > g_slowestUpdate) g_slowestUpdate = cost;
    ++g_frames;
    if (!g_screen) ++g_framesThisStep;

    // Aim for one frame per FrameMs, but always load for at least four times as long
    // as the update took. The cap keeps one slow update from freezing the screen.
    int64_t loadFor = g_frameTicks - cost;
    if (loadFor < cost * 4) loadFor = cost * 4;
    if (loadFor > g_ticksPerSecond / 4) loadFor = g_ticksPerSecond / 4;
    g_lastFrame = end;
    g_nextFrame = end + loadFor;
}

// Called whenever a loading step uses one of the hooked script functions.
void OnLoadingCall(const char* call) {
    if (!g_startupActive || g_updating) return;
    if (GetCurrentThreadId() != g_scriptThread) return;
    if (g_finished) return; // don't show a half-built menu

    const int64_t now = Now();
    g_currentCall = call;
    if (g_getCurrentTask() != g_startupTask) {
        TakeUi();
        // With the game's own waits, the startup task may be asleep at a checkpoint. The
        // message that wakes it must be handled by the main loop, not from in here.
        ++g_otherTaskCalls;
        if (!g_screen) return;
    } else if (g_waitingAtCheckpoint) {
        g_waitingAtCheckpoint = false;
        g_totalWait += now - g_checkpointTime;
        g_resumeTime = now;
        g_framesThisStep = 0;
        g_longestThisStep = 0;
        if (!g_screen) {
            g_lastFrame = now;
            g_nextFrame = now + g_frameTicks;
            g_previousCall = call;
            return;
        }
    }

    if (g_owner != kScriptThread) {
        // The render thread keeps the screen moving. Step in if it has stopped drawing.
        g_previousCall = call;
        if (now < g_nextFrame || RenderThreadIsDrawing(now)) return;
        TakeUi();
        if (StackLeft() >= kStackNeeded) DrawFrame(Now());
        ShareUi();
        return;
    }
    if (now < g_nextFrame) { g_previousCall = call; return; }

    const uint32_t stack = StackLeft();
    if (stack < g_leastStack) g_leastStack = stack;
    if (stack < kStackNeeded) { ++g_lowStackSkips; g_previousCall = call; return; }

    if (!g_screen) RecordGap(now - g_lastFrame, now, call);
    DrawFrame(now);
    g_previousCall = call;
}

// Begins or ends one entry of the startup list. The list itself calls this, so here
// the script thread is certainly not in the middle of anything that uses the UI.
void OnLoadEvent(const char* call, bool begins) {
    OnLoadingCall(call);
    if (!g_startupActive || g_updating || g_finished || GetCurrentThreadId() != g_scriptThread || g_getCurrentTask() != g_startupTask) return;
    g_idleTime = 0;
    if (begins) ++g_openEntries;
    else if (g_openEntries) --g_openEntries;
    ShareUi();
}

bool FinishAnimations(int64_t start);
void EndStep(int64_t now);

// The UI is built from layers with fixed numbers. This one holds the main menu.
constexpr uint32_t kMainMenuLayer = 0x0372D506;

// Something that may use the UI, or let other script tasks run. The script thread
// keeps the UI until the next entry of the startup list.
void OnUiCall(const char* call, const uint32_t* arguments) {
    if (SameText(call, "ScriptCore.UIManager::UIManager_RegisterEventImpl")) ++g_handlersRegistered;
    if (!g_startupActive || GetCurrentThreadId() != g_scriptThread) return;
    if (!g_haveCode && !g_updating) CheckProgress(Now()); // otherwise the UI update does this
    if (!g_startupActive) return;
    if (g_owner != kScriptThread) {
        ++g_takenBack;
        g_previousCall = call;
        TakeUi();
    }

    // LoadLayoutAndAddToWindowByIDImpl(ulong instance, uint group, uint type, uint layer).
    // The main menu covers the loading screen, so this is the last chance to finish.
    if (g_screen && !g_finished && !g_updating && !g_openEntries && SameText(call, "ScriptCore.UIManager::UIManager_LoadLayoutAndAddToWindowByIDImpl") &&
        arguments[4] == kMainMenuLayer) {
        g_menuLoading = true;
        g_idleTime = 0;
        const int64_t now = Now();
        EndStep(now);
        g_finished = FinishAnimations(now);
        g_finishedAt = Now();
        Line line;
        Stamp(line).S(g_finished ? "Animations finished, the main menu can load" : "The game isn't drawing, so the main menu loads without waiting for the animations").Write();
    }
}

void OnStepsDone() {
    OnUiCall("StartupComplete", nullptr);
    g_idleTime = 0;
    g_stepsDone = true;
}

void EndStep(int64_t now) {
    if (!g_checkpoints || g_waitingAtCheckpoint) return;
    const int64_t gap = now - g_lastFrame;
    if (!g_screen && gap > g_frameTicks) RecordGap(gap, now, "end of step");
    Line line;
    Stamp(line).S("Checkpoint ").U(g_checkpoints).S(" waited ").Ms(ToMicroseconds(g_resumeTime - g_checkpointTime));
    line.S(", next step took ").Ms(ToMicroseconds(now - g_resumeTime)).S(" (").U(g_framesThisStep);
    line.S(g_enabled ? " updates" : " updates possible").S(", longest gap ").Ms(ToMicroseconds(g_longestThisStep)).S(")");
    if (g_screen) line.S(", screen at step ").U(g_shown);
    line.Write();
}

// Looks for the loading screen. Afterwards checkpoints are queued instead of waited for.
void TakeOverScreen(int64_t now) {
    void* windowManager = g_code.getWindowManager();
    if (!windowManager) return;
    CallVirtual<int>(windowManager, 7, &FindScreen, static_cast<void*>(nullptr)); // run at the next UI update
    g_updating = true;
    g_uiUpdate(0.0f, 0.0f);
    g_updating = false;
    g_lastUiUpdate = now;
    g_lastDrawLow = static_cast<uint32_t>(now);
    g_lastFrameLow = static_cast<uint32_t>(now);
    { Line line; Stamp(line).S(g_screen ? "Loading screen found: loading no longer waits for its animations" : "Loading screen NOT found: keeping the game's own waits").Write(); }
    if (!g_screen) return;
    g_messageAge = Elapsed(ScreenField<Stopwatch>(kTextWatch), now);
    LogScreen();
    const char* problem = SetUpSharing(windowManager);
    Line line;
    if (problem) line.S("  Updating animations from the loading steps only: ").S(problem);
    else line.S("  Updating animations on the render thread");
    line.Write();
}

// Returns true to carry on loading, false for the game's own wait.
bool OnCheckpoint() {
    if (g_startupFinished) return false;
    if (g_startupActive) TakeUi();
    if (g_menuLoading) g_menuLoading = g_finished = g_loadingDone = g_stepsDone = false; // more to load after all
    const int64_t now = Now();
    if (!g_checkpoints) {
        g_scriptThread = GetCurrentThreadId();
        g_startupTask = g_getCurrentTask();
        g_firstCheckpoint = now;
        g_lastFrame = now;
        g_lastTurn = now;
        g_openEntries = 2; // the list itself and its first checkpoint began before we were watching
        InterlockedExchange(&g_startupActive, 1);
        if (g_enabled && g_dontWait && g_haveCode) TakeOverScreen(now);
    } else {
        EndStep(now);
    }
    if (g_checkpoints < kReferenceCount) g_arrivals[g_checkpoints] = now;
    ++g_checkpoints;
    if (g_firstStep + g_checkpoints < kMaxSteps) g_steps[g_firstStep + g_checkpoints].reached = now;
    g_checkpointTime = now;
    g_idleTime = 0;
    g_waitingAtCheckpoint = true;
    g_previousCall = "checkpoint";
    return g_screen != nullptr;
}

// Loading is done. Plays what is left of the queue. Returns false if the game stops
// drawing: minimized, or the render thread is itself waiting for this thread.
bool FinishAnimations(int64_t start) {
    g_loadingDone = true;
    bool drawing = true;
    g_stepsDone = false; // nothing but our own loop is running now, so sharing is fine
    g_currentCall = "finishing";
    int64_t allShown = 0;
    for (;;) {
        if (!g_screen) break; // turned off in the meantime
        const int64_t now = Now();
        if (g_shown != g_checkpoints || !ScreenIsIdle()) {
            allShown = 0;
        } else {
            if (!allShown) allShown = now;
            g_tailTime = now - allShown;
            if (AnimationTimeLeft() < 0.01f || g_tailTime > g_ticksPerSecond * 6) break;
        }
        if (now - start > g_ticksPerSecond * 20) break; // never keep the player from the menu
        if (g_canShare && static_cast<uint32_t>(now) - g_lastFrameLow > static_cast<uint32_t>(g_ticksPerSecond / 5)) { drawing = false; break; }
        if (now >= g_nextFrame && !RenderThreadIsDrawing(now)) DrawFrame(now);
        ShareUi();
        Sleep(1);
        TakeUi();
    }
    g_stepsDone = true;
    g_finishTime += Now() - start;
    if (!drawing) g_stoppedDrawing = true;
    return drawing;
}

void OnStartupScreenRemoved() {
    if (!g_startupActive) return;
    TakeUi();
    int64_t now = Now();
    const bool tookOver = g_screen != nullptr;
    if (!g_menuLoading) { // no menu, for example when the game starts straight into a world
        EndStep(now);
        if (tookOver) FinishAnimations(now);
    }
    now = Now();
    g_tookOver = tookOver;
    ShutOff(now);

    const uint32_t total = ToMicroseconds(now - g_firstCheckpoint);
    const uint32_t wait = ToMicroseconds(g_totalWait);
    { Line line; line.S("").Write(); }
    { Line line; Stamp(line).S("Main menu reached").Write(); }
    { Line line; line.S("  First checkpoint to main menu: ").Sec(total).S(", of which ").Sec(wait).S(" was spent waiting at ").U(g_checkpoints).S(" checkpoints").Write(); }
    if (g_backgroundMs >= 0) {
        Line line;
        if (g_backgroundMs < 200) line.S("  The game's window was in front the whole time");
        else line.S("  Another window was in front for ").Sec(static_cast<uint32_t>(g_backgroundMs) * 1000).S(" of that, which slows the game's drawing down");
        line.Write();
    }
    { Line line; line.S(g_enabled ? "  Screen updates from loading steps: " : "  Screen updates that would have been possible (Enabled=0): ").U(g_frames).S(", costing ").Ms(ToMicroseconds(g_totalUpdate)).S(" in total, slowest ").Ms(ToMicroseconds(g_slowestUpdate)).Write(); }
    if (tookOver) {
        { Line line; line.S("  Animations: ").U(g_shown).S(" of ").U(g_checkpoints).S(" steps shown, longest queue ").U(g_longestQueue).S(" steps and ").Sec(static_cast<uint32_t>(static_cast<int>(g_longestBacklog * 1000000.0f))).S(", waited ").Ms(ToMicroseconds(g_finishTime)).S(" at the end for the last ones").Write(); }
        if (g_tailTime > g_ticksPerSecond / 50) { Line line; line.S("    ").Ms(ToMicroseconds(g_tailTime)).S(" of that was for animations that are longer than the game says").Write(); }
        if (!g_code.canWalkWindows) { Line line; line.S("    Couldn't check for animations that are longer than the game says").Write(); }
        { Line line; line.S("  Animation speed: up to ").U(static_cast<uint32_t>(static_cast<int>(g_highestSpeed * 100.0f))).S("%, faster than normal for ").Ms(ToMicroseconds(g_fasterTime)).S(", held still during hitches for ").Ms(ToMicroseconds(g_heldTime)).Write(); }
        if (g_dontWait && g_checkpoints >= 3 && g_checkpoints <= kReferenceCount) {
            const float percent = Seconds(g_checkpointTime - g_firstCheckpoint) * 10000.0f / static_cast<float>(kReferenceTimes[g_checkpoints - 1]);
            Line line;
            line.S("  Loading took ").U(static_cast<uint32_t>(percent + 0.5f)).S("% as long as on the PC this mod was tuned on");
            line.S(g_adapt ? "" : " (not used, Adapt=0)").Write();
        }
        for (uint32_t i = 1; i < 20; ++i) {
            const Step& step = g_steps[i];
            if (step.length < 0.6f || !step.started) continue;
            Line line;
            line.S("    Step ").U(i).S(": ").Sec(static_cast<uint32_t>(static_cast<int>(step.length * 1000000.0f))).S(" long, started ").Sec(ToMicroseconds(step.started - step.reached)).S(" after its checkpoint");
            if (step.ended) line.S(", took ").Sec(ToMicroseconds(step.ended - step.started));
            line.Write();
        }
        {
            Line line;
            if (g_menuLoading) line.S("  The main menu took ").Ms(ToMicroseconds(now - g_finishedAt)).S(" to load after the last animation");
            else line.S("  Didn't see the main menu load, so the last animations may have been covered by it");
            line.Write();
            if (g_stoppedDrawing) { Line stopped; stopped.S("  The game stopped drawing while the last animations played, so they were cut short").Write(); }
        }
        g_updateIntervals.Write("Time between animation updates");
        g_drawIntervals.Write("Time between drawn frames");
        { Line line; line.S("  Updates on the render thread: ").U(g_renderUpdates).S(", UI taken back ").U(g_takenBack).S(" times, C# UI handlers registered ").U(g_handlersRegistered).S(", UI events dropped ").U(g_eventsDropped).Write(); }
    }
    { Line line; line.S("  Calls from other script tasks: ").U(g_otherTaskCalls).Write(); }
    if (g_leastStack != 0xFFFFFFFF) { Line line; line.S("  Least stack space seen: ").U(g_leastStack / 1024).S(" KB, frames skipped because of it: ").U(g_lowStackSkips).Write(); }
    { Line line; line.S("  Longest gaps between animation updates:").Write(); }
    for (const Hitch& hitch : g_hitches) {
        if (!hitch.length) break;
        Line line;
        line.S("    ").Ms(ToMicroseconds(hitch.length)).S(" at ").Sec(ToMicroseconds(hitch.at - g_loadTime)).S(", after checkpoint ").U(hitch.checkpoint);
        if (tookOver) line.S(", screen at step ").U(hitch.shown);
        line.S(", between ").S(hitch.before).S(" and ").S(hitch.after).Write();
    }
}

// ---------------------------------------------------------------------------
// Hooks

enum Kind { kLoading, kLoadEvent, kCheckpoint, kUses, kStepsDone, kRemoved, kWorldLoad };

struct Hook {
    const char* name;      // name in the game's table
    const char* label;     // name in our log
    Kind kind;
    bool required;
};

const Hook kHooks[] = {
    { "ScriptCore.GameUtils::GameUtils_StartupYield", "StartupYield", kCheckpoint, true },
    { "ScriptCore.GameUtils::GameUtils_RemoveStartupScreen", "RemoveStartupScreen", kRemoved, true },
    { "ScriptCore.Simulator::Simulator_LoadXmlAsDocument", "LoadXmlAsDocument", kLoading, true },
    { "ScriptCore.Simulator::Simulator_LoadXmlAsString", "LoadXmlAsString", kLoading, false },
    { "ScriptCore.Simulator::Simulator_LoadNthXmlAsDocument", "LoadNthXmlAsDocument", kLoading, false },
    { "ScriptCore.Simulator::Simulator_LoadNthXmlAsString", "LoadNthXmlAsString", kLoading, false },
    { "ScriptCore.GameUtils::GameUtils_BeginLoadEvent", "BeginLoadEvent", kLoadEvent, false },
    { "ScriptCore.GameUtils::GameUtils_EndLoadEvent", "EndLoadEvent", kLoadEvent, false },
    { "ScriptCore.CASUtils::CASUtils_KeySearchMoveNextImpl", "KeySearchMoveNext", kLoading, false },
    { "ScriptCore.LocalizedStringService::LocalizedStringService_GetLocalizedStringByUInt64", "GetLocalizedString", kLoading, false },
    { "ScriptCore.LocalizedStringService::LocalizedStringService_GetLocalizedStringByString", "GetLocalizedString", kLoading, false },
    { "ScriptCore.GameUtils::GameUtils_StartupComplete", "StartupComplete", kStepsDone, false },
    { "ScriptCore.Simulator::Simulator_SleepImpl", "Sleep", kUses, false },
    { "ScriptCore.GameUtils::GameUtils_TransitionToLoadWorldImpl", "TransitionToLoadWorld", kWorldLoad, false },
};
constexpr int kHookCount = sizeof(kHooks) / sizeof(kHooks[0]);

// Mono's own reflection functions. The game's first step and many script mods scan
// every class at startup, and call nothing else for up to a second.
const char* const kBuiltIns[] = { "type_is_assignable_from", "GetFields_internal", "GetCustomAttributesInternal", "GetTypes", "get_attributes" };
constexpr int kMaxThunks = kHookCount + 12 + 160;

struct Thunk {
    const char* label;
    Kind kind;
    void** pointer;   // the table entry to change
};
Thunk g_thunks[kMaxThunks];
int g_thunkCount = 0;

// `saved` points to what the thunk pushed: the flags, eight registers, then the
// return address and the original's arguments.
// Returns nonzero to skip the original (checkpoints only).
int __cdecl OnHook(int index, const uint32_t* saved) {
    const Thunk& thunk = g_thunks[index];
    switch (thunk.kind) {
    case kLoading: OnLoadingCall(thunk.label); break;
    case kLoadEvent: OnLoadEvent(thunk.label, thunk.label[0] == 'B'); break; // BeginLoadEvent or EndLoadEvent
    case kUses: OnUiCall(thunk.label, saved + 10); break;
    case kStepsDone: OnStepsDone(); break;
    case kCheckpoint: return OnCheckpoint();
    case kRemoved: OnStartupScreenRemoved(); break;
    case kWorldLoad: GiveUp("a world started loading"); break;
    }
    return 0;
}

// cmp g_watching,0 / je to the last jmp
// pushad / pushfd / push esp / push index / call OnHook / add esp,8 / popfd / popad / jmp original
// The arguments stay where they are and every register is restored, so this works
// for any of the functions without knowing its signature.
//
// For a checkpoint, a nonzero result goes to Simulator.Sleep(0) instead of the
// original. That gives the other script tasks their turn, as a wait would have done,
// and then carries on.
constexpr int kThunkSize = 64;

void WriteThunk(uint8_t* thunk, int index, void* original, void* sleep) {
    uint8_t* p = thunk;
    const auto bytes = [&p](std::initializer_list<int> list) { for (int b : list) *p++ = static_cast<uint8_t>(b); };
    const auto value = [&p](int32_t v) { *reinterpret_cast<int32_t*>(p) = v; p += 4; };
    const auto relative = [&p](const void* target) { *reinterpret_cast<int32_t*>(p) = static_cast<const uint8_t*>(target) - (p + 4); p += 4; };

    bytes({ 0x83, 0x3D });
    value(reinterpret_cast<int32_t>(&g_watching));
    bytes({ 0x00, 0x74, sleep ? 22 : 18 });
    bytes({ 0x60, 0x9C, 0x54, 0x68 });
    value(index);
    bytes({ 0xE8 });
    relative(reinterpret_cast<const void*>(&OnHook));
    bytes({ 0x83, 0xC4, 0x08 });
    if (sleep) bytes({ 0x85, 0xC0, 0x75, 0x07 });              // test eax,eax / jne over the next 7 bytes
    bytes({ 0x9D, 0x61, 0xE9 });
    relative(original);
    if (sleep) {
        bytes({ 0x9D, 0x61, 0xC7, 0x44, 0x24, 0x04, 0, 0, 0, 0, 0xE9 }); // popfd / popad / mov [esp+4],0 / jmp Sleep
        relative(sleep);
    }
    while (p < thunk + kThunkSize) *p++ = 0xCC;
}

bool ChangePointer(void** pointer, void* value) {
    DWORD old = 0;
    if (!VirtualProtect(pointer, sizeof(void*), PAGE_READWRITE, &old)) return false;
    InterlockedExchange(reinterpret_cast<volatile LONG*>(pointer), reinterpret_cast<LONG>(value));
    DWORD ignored = 0;
    VirtualProtect(pointer, sizeof(void*), old, &ignored);
    return true;
}

enum Result { kNotReady, kInstalled, kFailed };

Result Install(const GameImage& image, bool lastTry) {
    const UiUpdateFn uiUpdate = FindUiUpdate(image.code);
    ScriptFunctionEntry* getTask = FindScriptFunction(image, "ScriptCore.Simulator::Simulator_GetCurrentTaskImpl");
    ScriptFunctionEntry* entries[kHookCount];
    bool complete = uiUpdate && getTask;
    for (int i = 0; i < kHookCount; ++i) {
        // If one thing is missing the game is still unpacking, so don't search on.
        entries[i] = complete ? FindScriptFunction(image, kHooks[i].name) : nullptr;
        if (kHooks[i].required && !entries[i]) complete = false;
    }
    if (!complete) {
        if (lastTry) {
            Line line;
            Stamp(line).S("Not installed: this game version doesn't match. UI update ").S(uiUpdate ? "found" : "NOT found").S(", script functions ").S(getTask ? "found" : "NOT found").Write();
            if (!uiUpdate) LogSimilarCode(image.code);
            for (int i = 0; uiUpdate && getTask && i < kHookCount; ++i) {
                if (kHooks[i].required && !entries[i]) { Line missing; missing.S("  Missing: ").S(kHooks[i].name).Write(); }
            }
        }
        return kNotReady;
    }

    ScriptFunctionEntry* sleep = nullptr;
    bool haveStepsDone = false;
    bool canWalk = false;
    int32_t childOffset = 0;

    for (int i = 0; i < kHookCount; ++i) {
        if (!entries[i]) continue;
        g_thunks[g_thunkCount++] = { kHooks[i].label, kHooks[i].kind, &entries[i]->function };
        if (kHooks[i].kind == kUses) sleep = entries[i];
        if (kHooks[i].kind == kStepsDone) haveStepsDone = true;
    }
    BuiltInFunctions builtIns;
    if (FindBuiltInFunctions(image, builtIns)) {
        for (const char* wanted : kBuiltIns) {
            for (int i = 0; i < builtIns.count && g_thunkCount < kMaxThunks; ++i) {
                if (builtIns.functions[i] && SameText(builtIns.names[i], wanted)) g_thunks[g_thunkCount++] = { wanted, kLoading, &builtIns.functions[i] };
            }
        }
    }

    // How the game goes through a window's children and effects.
    if (ScriptFunctionEntry* getChild = FindScriptFunction(image, "ScriptCore.UIManager::UIManager_GetChildByIndexImpl")) {
        uint8_t* code = static_cast<uint8_t*>(getChild->function);
        uint8_t* offset = nullptr;
        if (image.code.Contains(reinterpret_cast<uint32_t>(code)) && FindPattern(code, 0x80, "8B 92 D0 00 00 00 8D 44 24 10 50 8B CE FF D2") &&
            FindPattern(code, 0x90, "8B 90 D4 00 00 00 8D 4C 24 08 51 8B CE FF D2")) offset = FindPattern(code, 0xB0, "8B 0D ?? ?? ?? ?? 8D 34 01");
        if (offset) {
            const uint32_t address = *reinterpret_cast<uint32_t*>(offset + 2);
            if (image.data[0].Contains(address) || image.data[1].Contains(address)) {
                childOffset = *reinterpret_cast<int32_t*>(address);
                canWalk = childOffset > -64 && childOffset < 64;
            }
        }
    }

    // Everything scripts can do with the UI is in one table.
    static const char kUiClass[] = "ScriptCore.UIManager::";
    const auto isUiEntry = [&](const ScriptFunctionEntry* entry) {
        const uint32_t name = reinterpret_cast<uint32_t>(entry->name);
        if (!image.data[0].Contains(name) && !image.data[1].Contains(name)) return false;
        for (int i = 0; kUiClass[i]; ++i) {
            if (entry->name[i] != kUiClass[i]) return false;
        }
        return IsCode(image, entry->function);
    };
    ScriptFunctionEntry* ui = FindScriptFunction(image, "ScriptCore.UIManager::UIManager_GetMainWindowImpl");
    int uiCount = 0;
    if (ui) {
        while (isUiEntry(ui - 1)) --ui;
        for (; isUiEntry(ui) && g_thunkCount < kMaxThunks; ++ui, ++uiCount) g_thunks[g_thunkCount++] = { ui->name, kUses, &ui->function };
    }
    g_haveUiTable = uiCount >= 100 && g_thunkCount < kMaxThunks && sleep && haveStepsDone;
    g_gameCode = image.code;
    g_haveGate = FindPattern(image.code.begin, static_cast<int>(image.code.end - image.code.begin) - 64,
        "3B FB 0F 84 ?? ?? ?? ?? 8B 07 8B 50 34 8B CF FF D2 84 C0 0F 85 ?? ?? ?? ?? 39 5E 28 0F 84") != nullptr;

    // Everything needed to stop waiting. Without it, the mod still keeps the screen moving.
    uint8_t* where = nullptr;
    const char* problem = sleep ? FindScreenCode(image, entries[0]->function, uiUpdate, g_code, where) : "Simulator.Sleep";
    g_code.childOffset = childOffset;
    g_code.canWalkWindows = canWalk && !problem && FindPattern(reinterpret_cast<uint8_t*>(g_code.getAnimationTime), 0x20, "8B 90 10 01 00 00 6A 00 8B CF");

    uint8_t* memory = static_cast<uint8_t*>(VirtualAlloc(nullptr, kMaxThunks * kThunkSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!memory) return kFailed;
    for (int i = 0; i < g_thunkCount; ++i) {
        WriteThunk(memory + i * kThunkSize, i, *g_thunks[i].pointer, g_thunks[i].kind == kCheckpoint && sleep ? sleep->function : nullptr);
    }
    DWORD old = 0;
    if (!VirtualProtect(memory, kMaxThunks * kThunkSize, PAGE_EXECUTE_READ, &old)) return kFailed;
    FlushInstructionCache(GetCurrentProcess(), memory, kMaxThunks * kThunkSize);

    g_uiUpdate = uiUpdate;
    g_getCurrentTask = reinterpret_cast<GetCurrentTaskFn>(getTask->function);
    if (!problem && !ChangePointer(g_code.uiUpdateSlot, reinterpret_cast<void*>(&OnUiUpdate))) problem = "UI update table (couldn't change it)";
    g_haveCode = !problem;

    int installed = 0;
    for (int i = 0; i < g_thunkCount; ++i) {
        if (ChangePointer(g_thunks[i].pointer, memory + i * kThunkSize)) ++installed;
    }
    { Line line; Stamp(line).S("Installed. UI update at ").Hex(reinterpret_cast<uint32_t>(uiUpdate)).S(", ").U(installed).S(" functions redirected, ").U(uiCount).S(" of them for the UI").Write(); }
    if (problem) {
        { Line line; line.S("  Keeping the game's own waits, because this didn't match: ").S(problem).Write(); }
        if (where) { LogBytes("Code", where, 96); LogBytes("Code", where + 96, 96); }
    }
    return kInstalled;
}

// ---------------------------------------------------------------------------
// Startup

// Runs on our own thread until just after the main menu opens. Only for the log.
void WatchStartup() {
    typedef HWND(WINAPI* GetForegroundFn)();
    typedef DWORD(WINAPI* GetWindowProcessFn)(HWND, DWORD*);
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    const auto getForeground = user32 ? reinterpret_cast<GetForegroundFn>(reinterpret_cast<void*>(GetProcAddress(user32, "GetForegroundWindow"))) : nullptr;
    const auto getWindowProcess = user32 ? reinterpret_cast<GetWindowProcessFn>(reinterpret_cast<void*>(GetProcAddress(user32, "GetWindowThreadProcessId"))) : nullptr;
    const DWORD thisProcess = GetCurrentProcessId();

    int64_t behind = 0;
    int64_t last = Now();
    int64_t finished = 0;
    if (getForeground && getWindowProcess) g_backgroundMs = 0;
    for (;;) {
        Sleep(50);
        const int64_t now = Now();
        if (g_startupActive && g_backgroundMs >= 0) {
            DWORD process = 0;
            HWND window = getForeground();
            if (window) getWindowProcess(window, &process);
            if (process && process != thisProcess) {
                behind += now - last;
                g_backgroundMs = static_cast<LONG>(ToMicroseconds(behind) / 1000);
            }
        }
        last = now;
        if (g_startupFinished && !finished) finished = now;
        if (finished && now - finished > g_ticksPerSecond * 3) break;
        if (now - g_loadTime > g_ticksPerSecond * 1800) return; // never got there
    }

    const float tick = g_ticks.Typical();
    Line line;
    Stamp(line);
    if (tick > 0.0f) {
        uint32_t rate = static_cast<uint32_t>(static_cast<int>(1.0f / tick + 0.5f));
        if (rate > 100) rate = (rate + 5) / 10 * 10;
        line.S("The game runs at about ").U(rate).S(rate > 45 ? " ticks per second, more than its normal 30 (Smooth Patch or similar)" : " ticks per second");
    } else {
        line.S("Couldn't measure the game's ticks per second");
    }
    line.Write();
    {
        Line off;
        off.S(g_uiUpdateRestored || !g_haveCode || *g_code.uiUpdateSlot == reinterpret_cast<void*>(&OnUiUpdate) ? "  Turned off until the next launch" : "  Turned off until the next launch, but another mod's redirect still goes through this one").Write();
    }
    if (!g_tookOver || !g_dontWait) return;
    const float gameWaits = GameWaits(tick > 0.0f ? tick : 1.0f / 30.0f);
    float saved = gameWaits - Seconds(g_totalWait) - Seconds(g_finishTime);
    if (saved < 0.0f) saved = 0.0f;
    Line result;
    result.S("  Waiting avoided: about ").Tenths(saved).S(", give or take a second (the game would have waited about ").Tenths(gameWaits).S(" for the animations)").Write();
}

DWORD WINAPI Worker(LPVOID) {
    wchar_t path[MAX_PATH];
    const bool previousFailed = KeepPreviousLog();
    Line::LogPath(path, L".ini");
    g_logEnabled = GetPrivateProfileIntW(L"Settings", L"Log", 1, path) != 0;
    g_enabled = GetPrivateProfileIntW(L"Settings", L"Enabled", 1, path) != 0;
    g_dontWait = GetPrivateProfileIntW(L"Settings", L"DontWait", 1, path) != 0;
    int maxSpeed = static_cast<int>(GetPrivateProfileIntW(L"Settings", L"MaxSpeed", 3, path));
    if (maxSpeed < 1) maxSpeed = 1;
    if (maxSpeed > 10) maxSpeed = 10;
    g_maxSpeed = static_cast<float>(maxSpeed);
    g_smooth = GetPrivateProfileIntW(L"Settings", L"Smooth", 1, path) != 0;
    int catchUp = static_cast<int>(GetPrivateProfileIntW(L"Settings", L"CatchUp", 5, path));
    if (catchUp < 1) catchUp = 1;
    if (catchUp > 60) catchUp = 60;
    g_catchUp = static_cast<float>(catchUp);
    g_adapt = GetPrivateProfileIntW(L"Settings", L"Adapt", 1, path) != 0;
    int frameMs = static_cast<int>(GetPrivateProfileIntW(L"Settings", L"FrameMs", 16, path));
    if (frameMs < 5) frameMs = 5;
    if (frameMs > 200) frameMs = 200;
    g_frameTicks = g_ticksPerSecond * frameMs / 1000;

    GameImage image;
    if (!ReadGameImage(image)) return 0;
    { Line line; line.S("Faster Loading Screen ").S(FLS_VERSION).Write(); }
    { Line line; line.S("Game: ").S(BuildName(image.timeDateStamp)).S(" (").Hex(image.timeDateStamp).S(")").Write(); }
    LogPc();
    { Line line; line.S("Settings: Enabled=").U(g_enabled ? 1 : 0).S(" DontWait=").U(g_dontWait ? 1 : 0).S(" Smooth=").U(g_smooth ? 1 : 0).S(" CatchUp=").U(static_cast<uint32_t>(catchUp)).S(" Adapt=").U(g_adapt ? 1 : 0).S(" MaxSpeed=").U(static_cast<uint32_t>(maxSpeed)).S(" FrameMs=").U(static_cast<uint32_t>(frameMs)).Write(); }

    if (previousFailed) { Line line; line.S("The previous launch didn't get to the main menu. Its log is FasterLoadingScreen.previous.log").Write(); }

    // The script engine reads the tables several seconds after launch. The EA App's
    // exe may still be unpacking when we load, so keep trying for a while.
    auto result = kNotReady;
    for (int attempt = 0; attempt < 40; ++attempt) {
        result = Install(image, attempt == 39);
        if (result != kNotReady) break;
        Sleep(100);
    }
    if (g_logEnabled) {
        Sleep(5000); // until the other mods have loaded
        LogOtherModules();
        if (result == kInstalled) WatchStartup();
    }
    return 0;
}

bool IsGameProcess() {
    wchar_t path[MAX_PATH] = {};
    if (!GetModuleFileNameW(nullptr, path, MAX_PATH)) return false;
    const wchar_t* name = path;
    for (const wchar_t* p = path; *p; ++p) {
        if (*p == L'\\' || *p == L'/') name = p + 1;
    }
    return lstrcmpiW(name, L"TS3.exe") == 0 || lstrcmpiW(name, L"TS3W.exe") == 0;
}

} // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(module);
    if (!IsGameProcess()) return TRUE;

    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    g_ticksPerSecond = frequency.QuadPart;
    g_loadTime = Now();

    const DWORD length = GetModuleFileNameW(module, g_basePath, MAX_PATH);
    if (!length || length >= MAX_PATH - 1) return TRUE;
    for (DWORD i = length; i > 0 && g_basePath[i] != L'\\'; --i) {
        if (g_basePath[i] == L'.') { g_basePath[i] = 0; break; }
    }

    // The game keeps pointers to our thunks, so never let this module be unloaded.
    HMODULE pinned = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&DllMain), &pinned);

    HANDLE thread = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr);
    if (thread) CloseHandle(thread);
    return TRUE;
}
