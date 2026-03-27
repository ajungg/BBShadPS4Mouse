/*
 * Bloodborne (shadPS4) Mouse Camera & FOV Control
 * ================================================
 * Standalone C++ DLL replacement for the CheatEngine script
 * "shadPS4BBMouseandFOV_v.1.03" by imedved.
 *
 * Build as a 64-bit DLL, then inject into the shadPS4 process
 * (e.g. with a simple injector or by renaming to a proxy DLL).
 *
 * F1  - Toggle mouse camera control
 * F2  - Toggle FOV override
 * +/- - Adjust mouse sensitivity (by 100)
 * Numpad +/- - Adjust FOV (by 0.05)
 *
 * Lock-on target switching: While locked on (Tab), flick the mouse
 * left/right/up/down to switch targets (Elden Ring-style). Sends
 * configurable key presses (default J/L/I/K) which shadPS4 maps to
 * right-stick directions.
 *
 * Uses runtime signature scanning to locate hook sites, so it works
 * across different shadPS4 versions (0.13, 0.14, 0.15, etc.) without
 * hardcoded offsets.
 */

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <atomic>
#include <vector>

// ---------------------------------------------------------------------------
// Configuration defaults
// ---------------------------------------------------------------------------
static constexpr int    DEFAULT_SENSITIVITY = 1200;
static constexpr float  DEFAULT_FOV         = 0.8f;
static constexpr int    SCREEN_CENTER_X     = 960;
static constexpr int    SCREEN_CENTER_Y     = 540;
static constexpr float  PITCH_MAX           =  1.71f;
static constexpr float  PITCH_MIN           = -1.94f;
static constexpr float  PI_F                = 3.14159265358979323846f;

// Lock-on target switching (mouse flick -> J/L key press)
static constexpr int    DEFAULT_FLICK_THRESHOLD = 105; // accumulated pixels to trigger a switch
static constexpr DWORD  FLICK_WINDOW_MS        = 150;  // time window over which to accumulate delta
static constexpr DWORD  FLICK_COOLDOWN_MS      = 300;  // minimum ms between target switches
static constexpr DWORD  DEFAULT_FLICK_KEY_HOLD_MS = 80; // how long to hold the key down (ms)
static constexpr DWORD  DEFAULT_FLICK_PAUSE_MS = 200;  // how long to pause camera writes after flick (ms)

// ---------------------------------------------------------------------------
// shadPS4 virtual base address.
// ---------------------------------------------------------------------------
static uintptr_t g_base = 0; // resolved at init

// ---------------------------------------------------------------------------
// Runtime-resolved addresses (found via signature scanning)
// ---------------------------------------------------------------------------
static uintptr_t g_addrCameraHook  = 0; // code-cave injection point
static uintptr_t g_addrFovHook     = 0; // FOV injection point
static uintptr_t g_addrMonocular   = 0; // monocular pointer (data section)

// Dynamic NOP patch list: all game instructions that write to camera struct
// fields we need to control (+0x130, +0x140, +0x144, +0x150, +0x294).
struct NopPatchEntry {
    uintptr_t addr;
    size_t    len;
    uint8_t   saved[16]; // saved original bytes for restoration
};
static std::vector<NopPatchEntry> g_nopPatches;

// Saved original bytes for restoration (captured from live memory)
static uint8_t g_savedCameraHook[18]; // 18 bytes at camera hook site
static uint8_t g_savedFovHook[15];    // 15 bytes at FOV hook site

// ---------------------------------------------------------------------------
// Global state
// ---------------------------------------------------------------------------
static std::atomic<bool> g_mouseEnabled{false};
static std::atomic<bool> g_fovEnabled{false};
static std::atomic<bool> g_running{true};

static int   g_sensitivity  = DEFAULT_SENSITIVITY;
static float g_fov          = DEFAULT_FOV;
static float g_pitchCurrent = 0.0f;
static float g_yawCurrent   = 0.0f;
static bool  g_pitchYawInit = false;
static int   g_lockOnFlag   = 0;
static bool  g_nopsActive   = false; // are NOP patches currently applied?

// Lock-on target switch via key press (J = right stick left, L = right stick right)
static DWORD g_lastFlickTime    = 0;     // tick of last target switch
static DWORD g_flickKeyHoldMs   = DEFAULT_FLICK_KEY_HOLD_MS;  // configurable
static DWORD g_flickPauseMs     = DEFAULT_FLICK_PAUSE_MS;     // configurable
static int   g_flickThreshold   = DEFAULT_FLICK_THRESHOLD;    // configurable

// Flick accumulator: tracks mouse delta over a sliding time window
static int   g_flickAccumX      = 0;     // accumulated horizontal delta
static int   g_flickAccumY      = 0;     // accumulated vertical delta
static DWORD g_flickAccumStart  = 0;     // when accumulation started

// Flick key state
static bool  g_flickKeyHeld     = false; // is a flick key currently held down?
static DWORD g_flickKeyDownAt   = 0;     // when was the key pressed?
static WORD  g_flickKeyVk       = 0;     // which VK is held?
static WORD  g_flickKeyScan     = 0;     // scancode of held key

// Camera pause: after a flick, we stop writing camera values for a bit
// so the game's lock-on camera transition can happen smoothly
static DWORD g_cameraPauseUntil = 0;     // GetTickCount() value until which camera writes are paused

// Configurable flick keys (VK codes, defaults: J=left, L=right, I=up, K=down)
static WORD g_flickKeyLeft  = 'J';
static WORD g_flickKeyRight = 'L';
static WORD g_flickKeyUp    = 'I';
static WORD g_flickKeyDown  = 'K';

// "pitch" base pointer -- the r13 value captured by the code cave.
static volatile uintptr_t g_pitchBase = 0;

// "fov" base pointer -- captured by the FOV code cave.
static volatile uintptr_t g_fovBase = 0;

// Settings file (resolved to DLL directory in DllMain)
static char g_settingsPath[MAX_PATH] = "shadPS4BBMouseandFOV.ini"; // fallback

// DLL module handle (saved in DllMain)
static HMODULE g_hModule = nullptr;

// Allocated code-cave buffers
static void* g_cameraCave = nullptr;
static void* g_fovCave    = nullptr;

// ---------------------------------------------------------------------------
// Forward declarations
// ---------------------------------------------------------------------------
static bool SafeRead(uintptr_t addr, void* buf, size_t size);
static void SaveOriginalBytes(uintptr_t addr, uint8_t* buf, size_t len);
static void SimulateKeyUp();

// ---------------------------------------------------------------------------
// Signature scanning
// ---------------------------------------------------------------------------
static uintptr_t ScanPattern(uintptr_t start, size_t size,
                              const uint8_t* pattern, size_t patLen) {
    uintptr_t end = start + size;
    uintptr_t cursor = start;

    while (cursor < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery((LPCVOID)cursor, &mbi, sizeof(mbi)))
            break;

        uintptr_t regionBase = (uintptr_t)mbi.BaseAddress;
        uintptr_t regionEnd  = regionBase + mbi.RegionSize;

        uintptr_t scanStart = (cursor > regionBase) ? cursor : regionBase;
        uintptr_t scanEnd   = (regionEnd < end) ? regionEnd : end;

        if (mbi.State == MEM_COMMIT &&
            !(mbi.Protect & PAGE_NOACCESS) &&
            !(mbi.Protect & PAGE_GUARD)) {

            const uint8_t* base = (const uint8_t*)scanStart;
            size_t scanLen = (size_t)(scanEnd - scanStart);

            if (scanLen >= patLen) {
                for (size_t i = 0; i <= scanLen - patLen; i++) {
                    if (memcmp(base + i, pattern, patLen) == 0) {
                        return scanStart + i;
                    }
                }
            }
        }

        cursor = regionEnd;
    }
    return 0;
}

static std::vector<uintptr_t> ScanPatternAll(uintptr_t start, size_t size,
                                              const uint8_t* pattern, size_t patLen) {
    std::vector<uintptr_t> results;
    uintptr_t cursor = start;
    uintptr_t end = start + size;
    while (cursor < end) {
        uintptr_t found = ScanPattern(cursor, (size_t)(end - cursor), pattern, patLen);
        if (!found) break;
        results.push_back(found);
        cursor = found + 1;
    }
    return results;
}

// ---------------------------------------------------------------------------
// Signature definitions
// ---------------------------------------------------------------------------
static const uint8_t SIG_CAMERA_HOOK[] = {
    0xC4, 0xC1, 0x7A, 0x10, 0x85, 0x40, 0x01, 0x00, 0x00,
    0xC4, 0xC1, 0x7A, 0x10, 0x8D, 0x50, 0x01, 0x00, 0x00
};

struct NopScanTarget {
    uint32_t displacement;
};

static const NopScanTarget NOP_TARGETS[] = {
    { 0x00000130 },
    { 0x00000140 },
    { 0x00000144 },
    { 0x00000150 },
    { 0x00000294 },
};

static const uint8_t VEX_VMOVSS_STORE_PREFIX[] = { 0xC4, 0xC1, 0x7A, 0x11 };

static bool IsR13Disp32ModRM(uint8_t modrm) {
    return (modrm & 0xC7) == 0x85;
}

static const uint8_t SIG_FOV_HOOK[] = {
    0xC5, 0xFA, 0x11, 0x46, 0x50,
    0xC5, 0xFA, 0x10, 0x47, 0x58,
    0xC5, 0xFA, 0x11, 0x46, 0x54
};

// ---------------------------------------------------------------------------
// Resolve all addresses via signature scanning.
// ---------------------------------------------------------------------------
static bool ResolveAddresses() {
    constexpr size_t CODE_SCAN_SIZE = 256ULL * 1024 * 1024;

    g_addrCameraHook = ScanPattern(g_base, CODE_SCAN_SIZE,
                                    SIG_CAMERA_HOOK, sizeof(SIG_CAMERA_HOOK));
    if (!g_addrCameraHook) return false;

    constexpr size_t NOP_SEARCH_RADIUS = 32 * 1024;
    uintptr_t nopScanStart = (g_addrCameraHook > NOP_SEARCH_RADIUS)
                                 ? (g_addrCameraHook - NOP_SEARCH_RADIUS) : g_base;
    uintptr_t nopScanEnd = g_addrCameraHook + NOP_SEARCH_RADIUS;

    g_nopPatches.clear();

    auto prefixMatches = ScanPatternAll(nopScanStart, (size_t)(nopScanEnd - nopScanStart),
                                         VEX_VMOVSS_STORE_PREFIX, sizeof(VEX_VMOVSS_STORE_PREFIX));

    for (uintptr_t addr : prefixMatches) {
        uint8_t modrm = 0;
        uint32_t disp = 0;
        if (!SafeRead(addr + 4, &modrm, 1)) continue;
        if (!IsR13Disp32ModRM(modrm)) continue;
        if (!SafeRead(addr + 5, &disp, 4)) continue;

        bool isTarget = false;
        for (const auto& t : NOP_TARGETS) {
            if (disp == t.displacement) {
                isTarget = true;
                break;
            }
        }

        if (isTarget) {
            if (addr >= g_addrCameraHook && addr < g_addrCameraHook + 18)
                continue;

            NopPatchEntry entry{};
            entry.addr = addr;
            entry.len = 9;
            SaveOriginalBytes(addr, entry.saved, 9);
            g_nopPatches.push_back(entry);
        }
    }

    if (g_nopPatches.empty()) return false;

    g_addrFovHook = ScanPattern(g_base, CODE_SCAN_SIZE,
                                 SIG_FOV_HOOK, sizeof(SIG_FOV_HOOK));
    if (!g_addrFovHook) return false;

    // Monocular pointer (optional)
    {
        static const uintptr_t MONO_CANDIDATES[] = {
            0x0553E8D0,
        };
        for (auto off : MONO_CANDIDATES) {
            uintptr_t addr = g_base + off;
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery((LPCVOID)addr, &mbi, sizeof(mbi)) &&
                mbi.State == MEM_COMMIT &&
                !(mbi.Protect & PAGE_NOACCESS)) {
                uintptr_t val = 0;
                SIZE_T bytesRead = 0;
                if (ReadProcessMemory(GetCurrentProcess(), (LPCVOID)addr,
                                      &val, sizeof(val), &bytesRead) &&
                    bytesRead == sizeof(val) && val != 0) {
                    g_addrMonocular = addr;
                    break;
                }
            }
        }
    }

    return true;
}

// ---------------------------------------------------------------------------
// Cursor hide/show
// ---------------------------------------------------------------------------
static HWND g_gameWindow = nullptr;
static WNDPROC g_origWndProc = nullptr;

static BOOL CALLBACK EnumWindowsCallback(HWND hwnd, LPARAM lParam) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(hwnd)) {
        char title[256]{};
        GetWindowTextA(hwnd, title, sizeof(title));
        if (title[0] != '\0') {
            *(HWND*)lParam = hwnd;
            return FALSE;
        }
    }
    return TRUE;
}

static HWND FindGameWindow() {
    HWND hwnd = nullptr;
    EnumWindows(EnumWindowsCallback, (LPARAM)&hwnd);
    return hwnd;
}

static LRESULT CALLBACK HookWndProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    if (uMsg == WM_SETCURSOR && g_mouseEnabled.load()) {
        SetCursor(NULL);
        return TRUE;
    }
    return CallWindowProc(g_origWndProc, hWnd, uMsg, wParam, lParam);
}

static void HideCursor() {
    if (!g_gameWindow)
        g_gameWindow = FindGameWindow();
    if (!g_gameWindow)
        return;

    if (!g_origWndProc) {
        g_origWndProc = (WNDPROC)SetWindowLongPtr(g_gameWindow, GWLP_WNDPROC, (LONG_PTR)HookWndProc);
    }
}

static void RestoreCursors() {
    if (g_origWndProc && g_gameWindow) {
        SetWindowLongPtr(g_gameWindow, GWLP_WNDPROC, (LONG_PTR)g_origWndProc);
        g_origWndProc = nullptr;
    }
    SetCursor(LoadCursor(NULL, IDC_ARROW));
}

// ---------------------------------------------------------------------------
// Utility: safe memory read/write
// ---------------------------------------------------------------------------
static bool SafeRead(uintptr_t addr, void* buf, size_t size) {
    SIZE_T read = 0;
    return ReadProcessMemory(GetCurrentProcess(), (LPCVOID)addr, buf, size, &read) && read == size;
}

template<typename T>
static T SafeRead(uintptr_t addr, T defaultVal = {}) {
    T val = defaultVal;
    SafeRead(addr, &val, sizeof(T));
    return val;
}

static bool PatchBytes(uintptr_t addr, const uint8_t* bytes, size_t len) {
    DWORD oldProtect;
    if (!VirtualProtect((LPVOID)addr, len, PAGE_EXECUTE_READWRITE, &oldProtect))
        return false;
    memcpy((void*)addr, bytes, len);
    VirtualProtect((LPVOID)addr, len, oldProtect, &oldProtect);
    FlushInstructionCache(GetCurrentProcess(), (LPCVOID)addr, len);
    return true;
}

static bool NopBytes(uintptr_t addr, size_t len) {
    DWORD oldProtect;
    if (!VirtualProtect((LPVOID)addr, len, PAGE_EXECUTE_READWRITE, &oldProtect))
        return false;
    memset((void*)addr, 0x90, len);
    VirtualProtect((LPVOID)addr, len, oldProtect, &oldProtect);
    FlushInstructionCache(GetCurrentProcess(), (LPCVOID)addr, len);
    return true;
}

static void SaveOriginalBytes(uintptr_t addr, uint8_t* buf, size_t len) {
    memcpy(buf, (const void*)addr, len);
}

// ---------------------------------------------------------------------------
// Console output helper
// ---------------------------------------------------------------------------
static void InitConsole() {
    // Attach to the parent process console (the injector's console window).
    // If that fails (e.g. no parent console), do nothing -- no output.
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* dummy = nullptr;
        freopen_s(&dummy, "CONOUT$", "w", stdout);
        freopen_s(&dummy, "CONOUT$", "w", stderr);
    }
}

// ---------------------------------------------------------------------------
// Settings load/save
// ---------------------------------------------------------------------------

// Parse a single-character key name (A-Z, 0-9) or a VK name to a VK code.
// Returns 0 on failure.
static WORD ParseKeyName(const std::string& s) {
    if (s.empty()) return 0;

    // Single printable character: A-Z, 0-9
    if (s.size() == 1) {
        char c = (char)toupper((unsigned char)s[0]);
        if (c >= 'A' && c <= 'Z') return (WORD)c;
        if (c >= '0' && c <= '9') return (WORD)c;
    }

    // Accept "0xNN" hex VK code
    if (s.size() >= 3 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        try {
            unsigned long v = std::stoul(s, nullptr, 16);
            if (v > 0 && v <= 0xFF) return (WORD)v;
        } catch (...) {}
    }

    return 0;
}

static const char* VkToKeyName(WORD vk, char* buf, size_t bufSize) {
    if (vk >= 'A' && vk <= 'Z') {
        snprintf(buf, bufSize, "%c", (char)vk);
        return buf;
    }
    if (vk >= '0' && vk <= '9') {
        snprintf(buf, bufSize, "%c", (char)vk);
        return buf;
    }
    snprintf(buf, bufSize, "0x%02X", vk);
    return buf;
}

static void WriteDefaultSettings() {
    std::ofstream out(g_settingsPath);
    if (!out.is_open()) {
        printf("[BBMouse] WARNING: Could not create settings file: %s\n", g_settingsPath);
        return;
    }
    char kl[8], kr[8], ku[8], kd[8];
    out << "# Bloodborne Mouse & FOV Control Settings\n";
    out << "# Edit values below. Invalid values will be ignored (defaults used).\n";
    out << "#\n";
    out << "# Flick keys: single letter (A-Z, 0-9) or hex VK code (e.g. 0x4A).\n";
    out << "# These are the keys shadPS4 maps to right-stick directions for lock-on switching.\n";
    out << "\n";
    out << "[Settings]\n";
    out << "sensitivity = " << DEFAULT_SENSITIVITY << "\n";
    out << "fov = " << DEFAULT_FOV << "\n";
    out << "flick_threshold = " << DEFAULT_FLICK_THRESHOLD << "\n";
    out << "flick_key_hold_ms = " << DEFAULT_FLICK_KEY_HOLD_MS << "\n";
    out << "flick_pause_ms = " << DEFAULT_FLICK_PAUSE_MS << "\n";
    out << "flick_left_key = " << VkToKeyName(g_flickKeyLeft, kl, sizeof(kl)) << "\n";
    out << "flick_right_key = " << VkToKeyName(g_flickKeyRight, kr, sizeof(kr)) << "\n";
    out << "flick_up_key = " << VkToKeyName(g_flickKeyUp, ku, sizeof(ku)) << "\n";
    out << "flick_down_key = " << VkToKeyName(g_flickKeyDown, kd, sizeof(kd)) << "\n";
    printf("[BBMouse] Created default settings: %s\n", g_settingsPath);
}

static void LoadSettings() {
    // If the file doesn't exist, create it with defaults
    {
        DWORD attr = GetFileAttributesA(g_settingsPath);
        if (attr == INVALID_FILE_ATTRIBUTES) {
            WriteDefaultSettings();
            return; // defaults are already set in globals
        }
    }

    std::ifstream in(g_settingsPath);
    if (!in.is_open()) {
        printf("[BBMouse] WARNING: Could not open settings file: %s\n", g_settingsPath);
        return;
    }

    printf("[BBMouse] Loading settings from: %s\n", g_settingsPath);

    std::string line;
    int lineNum = 0;
    while (std::getline(in, line)) {
        lineNum++;

        // Skip empty lines and comments
        if (line.empty() || line[0] == '#') continue;

        // Skip section headers like [Settings]
        if (line[0] == '[') continue;

        // Parse "key = value" format (with optional spaces around '=')
        size_t eqPos = line.find('=');
        if (eqPos == std::string::npos) {
            printf("[BBMouse] WARNING: Line %d malformed (no '=' separator): %s\n", lineNum, line.c_str());
            continue;
        }

        // Trim key (strip trailing spaces)
        std::string key = line.substr(0, eqPos);
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t'))
            key.pop_back();

        // Trim value (strip leading spaces)
        std::string valStr = line.substr(eqPos + 1);
        size_t valStart = valStr.find_first_not_of(" \t");
        if (valStart != std::string::npos)
            valStr = valStr.substr(valStart);
        else
            valStr.clear();
        // Strip trailing spaces/CR
        while (!valStr.empty() && (valStr.back() == ' ' || valStr.back() == '\t' || valStr.back() == '\r'))
            valStr.pop_back();

        if (key == "sensitivity") {
            try {
                int v = std::stoi(valStr);
                if (v >= 100 && v <= 2000) {
                    g_sensitivity = v;
                } else {
                    printf("[BBMouse] WARNING: Line %d: sensitivity %d out of range [100-2000], using default %d\n",
                           lineNum, v, DEFAULT_SENSITIVITY);
                }
            } catch (...) {
                printf("[BBMouse] WARNING: Line %d: invalid sensitivity value '%s', using default %d\n",
                       lineNum, valStr.c_str(), DEFAULT_SENSITIVITY);
            }
        } else if (key == "fov") {
            try {
                float v = std::stof(valStr);
                if (v >= 0.2f && v <= 2.0f) {
                    g_fov = v;
                } else {
                    printf("[BBMouse] WARNING: Line %d: fov %.2f out of range [0.2-2.0], using default %.2f\n",
                           lineNum, v, DEFAULT_FOV);
                }
            } catch (...) {
                printf("[BBMouse] WARNING: Line %d: invalid fov value '%s', using default %.2f\n",
                       lineNum, valStr.c_str(), DEFAULT_FOV);
            }
        } else if (key == "flick_threshold") {
            try {
                int v = std::stoi(valStr);
                if (v >= 1 && v <= 500) {
                    g_flickThreshold = v;
                } else {
                    printf("[BBMouse] WARNING: Line %d: flick_threshold %d out of range [1-500], using default %d\n",
                           lineNum, v, DEFAULT_FLICK_THRESHOLD);
                }
            } catch (...) {
                printf("[BBMouse] WARNING: Line %d: invalid flick_threshold value '%s', using default %d\n",
                       lineNum, valStr.c_str(), DEFAULT_FLICK_THRESHOLD);
            }
        } else if (key == "flick_key_hold_ms") {
            try {
                int v = std::stoi(valStr);
                if (v >= 10 && v <= 500) {
                    g_flickKeyHoldMs = (DWORD)v;
                } else {
                    printf("[BBMouse] WARNING: Line %d: flick_key_hold_ms %d out of range [10-500], using default %d\n",
                           lineNum, v, (int)DEFAULT_FLICK_KEY_HOLD_MS);
                }
            } catch (...) {
                printf("[BBMouse] WARNING: Line %d: invalid flick_key_hold_ms value '%s', using default %d\n",
                       lineNum, valStr.c_str(), (int)DEFAULT_FLICK_KEY_HOLD_MS);
            }
        } else if (key == "flick_pause_ms") {
            try {
                int v = std::stoi(valStr);
                if (v >= 0 && v <= 2000) {
                    g_flickPauseMs = (DWORD)v;
                } else {
                    printf("[BBMouse] WARNING: Line %d: flick_pause_ms %d out of range [0-2000], using default %d\n",
                           lineNum, v, (int)DEFAULT_FLICK_PAUSE_MS);
                }
            } catch (...) {
                printf("[BBMouse] WARNING: Line %d: invalid flick_pause_ms value '%s', using default %d\n",
                       lineNum, valStr.c_str(), (int)DEFAULT_FLICK_PAUSE_MS);
            }
        } else if (key == "flick_left_key") {
            WORD vk = ParseKeyName(valStr);
            if (vk) { g_flickKeyLeft = vk; }
            else { printf("[BBMouse] WARNING: Line %d: invalid flick_left_key '%s', using default J\n", lineNum, valStr.c_str()); }
        } else if (key == "flick_right_key") {
            WORD vk = ParseKeyName(valStr);
            if (vk) { g_flickKeyRight = vk; }
            else { printf("[BBMouse] WARNING: Line %d: invalid flick_right_key '%s', using default L\n", lineNum, valStr.c_str()); }
        } else if (key == "flick_up_key") {
            WORD vk = ParseKeyName(valStr);
            if (vk) { g_flickKeyUp = vk; }
            else { printf("[BBMouse] WARNING: Line %d: invalid flick_up_key '%s', using default I\n", lineNum, valStr.c_str()); }
        } else if (key == "flick_down_key") {
            WORD vk = ParseKeyName(valStr);
            if (vk) { g_flickKeyDown = vk; }
            else { printf("[BBMouse] WARNING: Line %d: invalid flick_down_key '%s', using default K\n", lineNum, valStr.c_str()); }
        } else {
            printf("[BBMouse] WARNING: Line %d: unknown setting '%s'\n", lineNum, key.c_str());
        }
    }

    char kl[8], kr[8], ku[8], kd[8];
    printf("[BBMouse] Settings: sensitivity=%d fov=%.2f flick_threshold=%d flick_key_hold_ms=%d flick_pause_ms=%d\n",
           g_sensitivity, g_fov, g_flickThreshold, (int)g_flickKeyHoldMs, (int)g_flickPauseMs);
    printf("[BBMouse] Flick keys: left=%s right=%s up=%s down=%s\n",
           VkToKeyName(g_flickKeyLeft, kl, sizeof(kl)),
           VkToKeyName(g_flickKeyRight, kr, sizeof(kr)),
           VkToKeyName(g_flickKeyUp, ku, sizeof(ku)),
           VkToKeyName(g_flickKeyDown, kd, sizeof(kd)));
}

static void SaveSettings() {
    std::ofstream out(g_settingsPath);
    if (!out.is_open()) return;
    char kl[8], kr[8], ku[8], kd[8];
    out << "# Bloodborne Mouse & FOV Control Settings\n";
    out << "# Edit values below. Invalid values will be ignored (defaults used).\n";
    out << "#\n";
    out << "# Flick keys: single letter (A-Z, 0-9) or hex VK code (e.g. 0x4A).\n";
    out << "# These are the keys shadPS4 maps to right-stick directions for lock-on switching.\n";
    out << "\n";
    out << "[Settings]\n";
    out << "sensitivity = " << g_sensitivity << "\n";
    out << "fov = " << g_fov << "\n";
    out << "flick_threshold = " << g_flickThreshold << "\n";
    out << "flick_key_hold_ms = " << g_flickKeyHoldMs << "\n";
    out << "flick_pause_ms = " << g_flickPauseMs << "\n";
    out << "flick_left_key = " << VkToKeyName(g_flickKeyLeft, kl, sizeof(kl)) << "\n";
    out << "flick_right_key = " << VkToKeyName(g_flickKeyRight, kr, sizeof(kr)) << "\n";
    out << "flick_up_key = " << VkToKeyName(g_flickKeyUp, ku, sizeof(ku)) << "\n";
    out << "flick_down_key = " << VkToKeyName(g_flickKeyDown, kd, sizeof(kd)) << "\n";
}

// ---------------------------------------------------------------------------
// Resolve the shadPS4 emulator base address.
// ---------------------------------------------------------------------------
static uintptr_t ResolveShadPS4Base() {
    constexpr uintptr_t FIXED_BASE = 0x800000000ULL;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery((LPCVOID)FIXED_BASE, &mbi, sizeof(mbi)) &&
        mbi.State == MEM_COMMIT) {
        return FIXED_BASE;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Code Cave: Camera Hook
// ---------------------------------------------------------------------------
static uint8_t g_cameraCaveCode[128];
static size_t  g_cameraCaveSize = 0;

static void BuildCameraCave(uintptr_t returnAddr) {
    uint8_t* p = g_cameraCaveCode;

    // vmovss xmm0, [r13+0x140]
    static const uint8_t inst1[] = { 0xC4, 0xC1, 0x7A, 0x10, 0x85, 0x40, 0x01, 0x00, 0x00 };
    memcpy(p, inst1, sizeof(inst1)); p += sizeof(inst1);

    // vmovss xmm1, [r13+0x150]
    static const uint8_t inst2[] = { 0xC4, 0xC1, 0x7A, 0x10, 0x8D, 0x50, 0x01, 0x00, 0x00 };
    memcpy(p, inst2, sizeof(inst2)); p += sizeof(inst2);

    // mov dword ptr [r13+0x130], 0x3F333333  (float 0.7)
    *p++ = 0x41; *p++ = 0xC7; *p++ = 0x85;
    *p++ = 0x30; *p++ = 0x01; *p++ = 0x00; *p++ = 0x00;
    uint32_t floatBits;
    float fval = 0.7f;
    memcpy(&floatBits, &fval, 4);
    memcpy(p, &floatBits, 4); p += 4;

    // Store r13 into g_pitchBase: mov rax, &g_pitchBase; mov [rax], r13
    *p++ = 0x48; *p++ = 0xB8;
    uintptr_t pitchAddr = (uintptr_t)&g_pitchBase;
    memcpy(p, &pitchAddr, 8); p += 8;
    *p++ = 0x4C; *p++ = 0x89; *p++ = 0x28;

    // jmp returnAddr (absolute indirect)
    *p++ = 0xFF; *p++ = 0x25;
    *p++ = 0x00; *p++ = 0x00; *p++ = 0x00; *p++ = 0x00;
    memcpy(p, &returnAddr, 8); p += 8;

    g_cameraCaveSize = (size_t)(p - g_cameraCaveCode);
}

// ---------------------------------------------------------------------------
// Code Cave: FOV Hook
// ---------------------------------------------------------------------------
static uint8_t g_fovCaveCode[160];
static size_t  g_fovCaveSize = 0;

static void BuildFovCave(uintptr_t returnAddr) {
    uint8_t* p = g_fovCaveCode;

    *p++ = 0x9C; // pushfq
    *p++ = 0x50; // push rax

    // mov rax, &g_fovBase
    *p++ = 0x48; *p++ = 0xB8;
    uintptr_t fovAddr = (uintptr_t)&g_fovBase;
    memcpy(p, &fovAddr, 8); p += 8;

    // mov rax, [rax]
    *p++ = 0x48; *p++ = 0x8B; *p++ = 0x00;

    // cmp rax, rsi
    *p++ = 0x48; *p++ = 0x39; *p++ = 0xF0;

    // jae skip
    *p++ = 0x73;
    uint8_t* jaeOffset = p;
    *p++ = 0x00;

    // mov dword ptr [rsi+0x50], DEFAULT_FOV bits
    *p++ = 0xC7; *p++ = 0x46; *p++ = 0x50;
    uint32_t fovBits;
    float fovVal = DEFAULT_FOV;
    memcpy(&fovBits, &fovVal, 4);
    memcpy(p, &fovBits, 4); p += 4;

    // Store rsi into g_fovBase
    *p++ = 0x48; *p++ = 0xB8;
    memcpy(p, &fovAddr, 8); p += 8;
    *p++ = 0x48; *p++ = 0x89; *p++ = 0x30;

    // skip:
    *jaeOffset = (uint8_t)(p - (jaeOffset + 1));

    *p++ = 0x58; // pop rax
    *p++ = 0x9D; // popfq

    // vmovss xmm0, [rdi+58]
    *p++ = 0xC5; *p++ = 0xFA; *p++ = 0x10; *p++ = 0x47; *p++ = 0x58;

    // vmovss [rsi+54], xmm0
    *p++ = 0xC5; *p++ = 0xFA; *p++ = 0x11; *p++ = 0x46; *p++ = 0x54;

    // jmp returnAddr
    *p++ = 0xFF; *p++ = 0x25;
    *p++ = 0x00; *p++ = 0x00; *p++ = 0x00; *p++ = 0x00;
    memcpy(p, &returnAddr, 8); p += 8;

    g_fovCaveSize = (size_t)(p - g_fovCaveCode);
}

// ---------------------------------------------------------------------------
// Write a 14-byte absolute jump (FF 25) to `target`, at `site`.
// ---------------------------------------------------------------------------
static bool WriteAbsoluteJump(uintptr_t site, uintptr_t target, size_t totalSize) {
    uint8_t buf[32] = {};
    if (totalSize > sizeof(buf)) return false;

    buf[0] = 0xFF;
    buf[1] = 0x25;
    buf[2] = buf[3] = buf[4] = buf[5] = 0x00;
    memcpy(&buf[6], &target, 8);

    for (size_t i = 14; i < totalSize; i++)
        buf[i] = 0x90;

    return PatchBytes(site, buf, totalSize);
}

// ---------------------------------------------------------------------------
// Simulated key press/release for lock-on target switching
// ---------------------------------------------------------------------------
static void SimulateKeyDown(WORD vk) {
    INPUT inp{};
    inp.type = INPUT_KEYBOARD;
    inp.ki.wVk = vk;
    inp.ki.wScan = (WORD)MapVirtualKey(vk, MAPVK_VK_TO_VSC);
    inp.ki.dwFlags = 0;
    SendInput(1, &inp, sizeof(INPUT));

    g_flickKeyHeld   = true;
    g_flickKeyDownAt = GetTickCount();
    g_flickKeyVk     = vk;
    g_flickKeyScan   = inp.ki.wScan;
}

static void SimulateKeyUp() {
    if (!g_flickKeyHeld) return;

    INPUT inp{};
    inp.type = INPUT_KEYBOARD;
    inp.ki.wVk = g_flickKeyVk;
    inp.ki.wScan = g_flickKeyScan;
    inp.ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(1, &inp, sizeof(INPUT));

    g_flickKeyHeld = false;
    g_flickKeyVk   = 0;
}

// Release held flick key if hold duration has elapsed. Called from main loop.
static void UpdateFlickKey() {
    if (g_flickKeyHeld && (GetTickCount() - g_flickKeyDownAt >= g_flickKeyHoldMs)) {
        SimulateKeyUp();
    }
}

// ---------------------------------------------------------------------------
// Install / Uninstall camera hook
// ---------------------------------------------------------------------------
static bool InstallCameraHook() {
    if (!g_addrCameraHook) return false;

    uintptr_t hookSite = g_addrCameraHook;
    uintptr_t returnAddr = hookSite + 18;

    SaveOriginalBytes(hookSite, g_savedCameraHook, 18);
    BuildCameraCave(returnAddr);

    g_cameraCave = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!g_cameraCave) return false;
    memcpy(g_cameraCave, g_cameraCaveCode, g_cameraCaveSize);
    FlushInstructionCache(GetCurrentProcess(), g_cameraCave, g_cameraCaveSize);

    // NOP out all game instructions that write to camera struct fields
    for (auto& entry : g_nopPatches) {
        NopBytes(entry.addr, entry.len);
    }
    g_nopsActive = true;

    if (!WriteAbsoluteJump(hookSite, (uintptr_t)g_cameraCave, 18)) {
        VirtualFree(g_cameraCave, 0, MEM_RELEASE);
        g_cameraCave = nullptr;
        return false;
    }

    return true;
}

static void UninstallCameraHook() {
    if (!g_cameraCave) return;

    PatchBytes(g_addrCameraHook, g_savedCameraHook, sizeof(g_savedCameraHook));
    if (g_nopsActive) {
        for (auto& entry : g_nopPatches) {
            PatchBytes(entry.addr, entry.saved, entry.len);
        }
        g_nopsActive = false;
    }

    SimulateKeyUp(); // release any held flick key

    VirtualFree(g_cameraCave, 0, MEM_RELEASE);
    g_cameraCave = nullptr;
    g_pitchBase = 0;
    g_pitchYawInit = false;
    g_lockOnFlag = 0;
    g_cameraPauseUntil = 0;
}

// ---------------------------------------------------------------------------
// Install / Uninstall FOV hook
// ---------------------------------------------------------------------------
static bool InstallFovHook() {
    if (!g_addrFovHook) return false;

    uintptr_t hookSite = g_addrFovHook;
    uintptr_t returnAddr = hookSite + 15;

    SaveOriginalBytes(hookSite, g_savedFovHook, 15);
    BuildFovCave(returnAddr);

    g_fovCave = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!g_fovCave) return false;
    memcpy(g_fovCave, g_fovCaveCode, g_fovCaveSize);
    FlushInstructionCache(GetCurrentProcess(), g_fovCave, g_fovCaveSize);

    if (!WriteAbsoluteJump(hookSite, (uintptr_t)g_fovCave, 15)) {
        VirtualFree(g_fovCave, 0, MEM_RELEASE);
        g_fovCave = nullptr;
        return false;
    }

    return true;
}

static void UninstallFovHook() {
    if (!g_fovCave) return;

    PatchBytes(g_addrFovHook, g_savedFovHook, sizeof(g_savedFovHook));

    VirtualFree(g_fovCave, 0, MEM_RELEASE);
    g_fovCave = nullptr;
    g_fovBase = 0;
}

// ---------------------------------------------------------------------------
// Dynamic NOP patch management -- apply/restore during lock-on transitions
// ---------------------------------------------------------------------------
static void ApplyNopPatches() {
    if (g_nopsActive) return;
    for (auto& entry : g_nopPatches) {
        NopBytes(entry.addr, entry.len);
    }
    g_nopsActive = true;
}

static void RestoreNopPatches() {
    if (!g_nopsActive) return;
    for (auto& entry : g_nopPatches) {
        PatchBytes(entry.addr, entry.saved, entry.len);
    }
    g_nopsActive = false;
}

// ---------------------------------------------------------------------------
// Mouse camera logic
// ---------------------------------------------------------------------------
static void MouseMove() {
    uintptr_t base = g_pitchBase;
    if (!base) return;

    // Check lock-on flag at [pitch + 0x154]
    float lockon = SafeRead<float>(base + 0x154, 0.0f);
    if (lockon == 1.0f) {
        // Lock-on is active -- let the game control the camera.
        if (g_lockOnFlag == 0) {
            RestoreNopPatches();
            g_lockOnFlag = 1;
        }

        // Detect mouse flick to switch lock-on target (horizontal and vertical).
        // Accumulate mouse delta over a time window to detect flicks reliably
        // (single-frame deltas are too small at 1ms polling).
        POINT cursorPos;
        GetCursorPos(&cursorPos);
        int xDelta = cursorPos.x - SCREEN_CENTER_X;
        int yDelta = cursorPos.y - SCREEN_CENTER_Y;
        SetCursorPos(SCREEN_CENTER_X, SCREEN_CENTER_Y);

        DWORD now = GetTickCount();

        // Reset accumulator if the time window has expired
        if (now - g_flickAccumStart > FLICK_WINDOW_MS) {
            g_flickAccumX = 0;
            g_flickAccumY = 0;
            g_flickAccumStart = now;
        }

        g_flickAccumX += xDelta;
        g_flickAccumY += yDelta;

        if (!g_flickKeyHeld && (now - g_lastFlickTime >= FLICK_COOLDOWN_MS)) {
            int absX = g_flickAccumX > 0 ? g_flickAccumX : -g_flickAccumX;
            int absY = g_flickAccumY > 0 ? g_flickAccumY : -g_flickAccumY;

            // Determine dominant axis: only fire one direction per flick
            if (absX >= g_flickThreshold || absY >= g_flickThreshold) {
                if (absX >= absY) {
                    // Horizontal flick
                    if (g_flickAccumX > 0) {
                        SimulateKeyDown(g_flickKeyRight);
                    } else {
                        SimulateKeyDown(g_flickKeyLeft);
                    }
                } else {
                    // Vertical flick
                    if (g_flickAccumY > 0) {
                        SimulateKeyDown(g_flickKeyDown);
                    } else {
                        SimulateKeyDown(g_flickKeyUp);
                    }
                }
                g_lastFlickTime = now;
                g_flickAccumX = 0;
                g_flickAccumY = 0;
            }
        }

        return;
    } else if (g_lockOnFlag == 1) {
        // Lock-on just ended -- re-apply NOP patches for mouse control.
        g_pitchCurrent = SafeRead<float>(base + 0x140, g_pitchCurrent);
        g_yawCurrent   = SafeRead<float>(base + 0x144, g_yawCurrent);
        ApplyNopPatches();
        SimulateKeyUp();
        g_lockOnFlag = 0;
        g_cameraPauseUntil = 0;
    }

    // If camera is paused (after a flick), consume mouse delta but don't write
    if (GetTickCount() < g_cameraPauseUntil) {
        POINT cursorPos;
        GetCursorPos(&cursorPos);
        SetCursorPos(SCREEN_CENTER_X, SCREEN_CENTER_Y);
        return;
    }

    // Determine pitch/yaw addresses (monocular vs normal)
    uintptr_t pitchWriteAddr, yawWriteAddr;

    int monocular = 0;
    if (g_addrMonocular) {
        uintptr_t monoBase = SafeRead<uintptr_t>(g_addrMonocular, 0);
        if (monoBase) {
            uintptr_t monoPtr1 = SafeRead<uintptr_t>(monoBase + 0x68, 0);
            if (monoPtr1) {
                monocular = SafeRead<int>(monoPtr1 + 0x84, 0);
            }
            if (monocular != 0) {
                uintptr_t monoPtr2 = monoPtr1 ? SafeRead<uintptr_t>(monoPtr1 + 0x68, 0) : 0;
                pitchWriteAddr = monoPtr2 + 0x148;
                yawWriteAddr   = monoPtr2 + 0x14C;
            }
        }
    }

    if (monocular == 0) {
        pitchWriteAddr = base + 0x140;
        yawWriteAddr   = base + 0x144;
    }

    // Initialize pitch/yaw from game state on first run
    if (!g_pitchYawInit) {
        g_pitchCurrent = SafeRead<float>(base + 0x140, 0.0f);
        g_yawCurrent   = SafeRead<float>(base + 0x144, 0.0f);
        g_pitchYawInit = true;
    }

    // Get mouse position and compute delta from screen center
    POINT cursorPos;
    GetCursorPos(&cursorPos);
    int xMovement = cursorPos.x - SCREEN_CENTER_X;
    int yMovement = cursorPos.y - SCREEN_CENTER_Y;

    // Sensitivity
    int sens = g_sensitivity;
    if (sens < 100)  sens = g_sensitivity = 100;
    if (sens > 2000) sens = g_sensitivity = 2000;
    float s = (float)(2100 - sens);

    // Update pitch (vertical)
    g_pitchCurrent += (float)yMovement / s;
    if (g_pitchCurrent > PITCH_MAX) g_pitchCurrent = PITCH_MAX;
    if (g_pitchCurrent < PITCH_MIN) g_pitchCurrent = PITCH_MIN;

    // Update yaw (horizontal) with wrapping
    g_yawCurrent += (float)xMovement / s;
    if (g_yawCurrent > PI_F)  g_yawCurrent -= PI_F * 2.0f;
    if (g_yawCurrent < -PI_F) g_yawCurrent += PI_F * 2.0f;

    // Write values to game memory using direct pointer writes
    volatile float* pPitch = (volatile float*)pitchWriteAddr;
    volatile float* pYaw   = (volatile float*)yawWriteAddr;
    *pPitch = g_pitchCurrent;
    *pYaw   = g_yawCurrent;

    // Also write +0x150 to match +0x140
    if (monocular == 0) {
        volatile float* pPitchCopy = (volatile float*)(base + 0x150);
        *pPitchCopy = g_pitchCurrent;
    }

    // Re-center mouse
    SetCursorPos(SCREEN_CENTER_X, SCREEN_CENTER_Y);
}

// ---------------------------------------------------------------------------
// FOV update
// ---------------------------------------------------------------------------
static void UpdateFov() {
    uintptr_t base = g_fovBase;
    if (!base) return;

    volatile float* pFov = (volatile float*)(base + 0x50);
    float currentFov = *pFov;
    if (currentFov < 0.2f) currentFov = 0.2f;
    if (currentFov > 2.0f)  currentFov = 2.0f;
    g_fov = currentFov;
}

// ---------------------------------------------------------------------------
// Main thread: hotkey handling + mouse loop
// ---------------------------------------------------------------------------
static DWORD WINAPI MainThread(LPVOID /*param*/) {
    InitConsole();
    Sleep(3000);

    g_base = ResolveShadPS4Base();
    if (!g_base) {
        MessageBoxA(nullptr,
            "Failed to find shadPS4 game memory base (0x800000000).\n"
            "Make sure this DLL is injected into the shadPS4 process while a game is running.",
            "BB Mouse Control", MB_ICONERROR);
        return 1;
    }

    if (!ResolveAddresses()) {
        MessageBoxA(nullptr,
            "Failed to find camera/FOV code patterns in game memory.\n"
            "This version of the game may not be compatible.",
            "BB Mouse Control", MB_ICONERROR);
        return 1;
    }

    LoadSettings();
    SetCursorPos(SCREEN_CENTER_X, SCREEN_CENTER_Y);

    ULONGLONG lastSaveTime = GetTickCount64();
    int prevSensitivity = g_sensitivity;
    float prevFov = g_fov;

    while (g_running.load()) {
        // --- F1: Toggle mouse camera ---
        if (GetAsyncKeyState(VK_F1) & 1) {
            if (!g_mouseEnabled.load()) {
                if (InstallCameraHook()) {
                    g_mouseEnabled.store(true);
                    SetCursorPos(SCREEN_CENTER_X, SCREEN_CENTER_Y);
                    HideCursor();
                }
            } else {
                g_mouseEnabled.store(false);
                UninstallCameraHook();
                RestoreCursors();
            }
            Sleep(200);
        }

        // --- F2: Toggle FOV override ---
        if (GetAsyncKeyState(VK_F2) & 1) {
            if (!g_fovEnabled.load()) {
                if (InstallFovHook()) {
                    g_fovEnabled.store(true);
                }
            } else {
                g_fovEnabled.store(false);
                UninstallFovHook();
            }
            Sleep(200);
        }

        // --- +/- keys: Adjust sensitivity ---
        if (GetAsyncKeyState(VK_OEM_PLUS) & 1) {
            g_sensitivity = min(g_sensitivity + 100, 2000);
        }
        if (GetAsyncKeyState(VK_OEM_MINUS) & 1) {
            g_sensitivity = max(g_sensitivity - 100, 100);
        }

        // --- Numpad +/-: Adjust FOV ---
        if (g_fovEnabled.load() && g_fovBase) {
            volatile float* pFov = (volatile float*)(g_fovBase + 0x50);
            if (GetAsyncKeyState(VK_ADD) & 1) {
                float fov = *pFov;
                fov = min(fov + 0.05f, 2.0f);
                *pFov = fov;
                g_fov = fov;
            }
            if (GetAsyncKeyState(VK_SUBTRACT) & 1) {
                float fov = *pFov;
                fov = max(fov - 0.05f, 0.2f);
                *pFov = fov;
                g_fov = fov;
            }
        }

        // --- Mouse movement (when enabled) ---
        if (g_mouseEnabled.load()) {
            MouseMove();
        }

        // --- Release held flick key after hold duration ---
        UpdateFlickKey();

        // --- FOV tracking (when enabled) ---
        if (g_fovEnabled.load()) {
            UpdateFov();
        }

        // --- Save settings periodically (every 1 second) ---
        ULONGLONG now = GetTickCount64();
        if (now - lastSaveTime >= 1000) {
            if (g_sensitivity != prevSensitivity || g_fov != prevFov) {
                SaveSettings();
                prevSensitivity = g_sensitivity;
                prevFov = g_fov;
            }
            lastSaveTime = now;
        }

        Sleep(1);
    }

    // Cleanup
    if (g_mouseEnabled.load()) {
        UninstallCameraHook();
        RestoreCursors();
    }
    if (g_fovEnabled.load()) UninstallFovHook();
    SaveSettings();

    return 0;
}

// ---------------------------------------------------------------------------
// DLL Entry Point
// ---------------------------------------------------------------------------
BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID /*reserved*/) {
    switch (reason) {
    case DLL_PROCESS_ATTACH:
        g_hModule = hModule;
        // Resolve settings path to the directory containing the DLL
        {
            char dllPath[MAX_PATH]{};
            if (GetModuleFileNameA(hModule, dllPath, MAX_PATH)) {
                // Strip filename to get directory
                char* lastSlash = strrchr(dllPath, '\\');
                if (lastSlash) {
                    *(lastSlash + 1) = '\0';
                    snprintf(g_settingsPath, MAX_PATH, "%sshadPS4BBMouseandFOV.ini", dllPath);
                }
            }
        }
        DisableThreadLibraryCalls(hModule);
        CreateThread(nullptr, 0, MainThread, nullptr, 0, nullptr);
        break;
    case DLL_PROCESS_DETACH:
        g_running.store(false);
        Sleep(100);
        break;
    }
    return TRUE;
}
