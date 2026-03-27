/*
 * DLL Injector for BBMouseAndFOV.dll
 * ===================================
 * Finds the shadPS4 process, injects the DLL, and exits.
 *
 * Usage:
 *   1. Start shadPS4 and load Bloodborne.
 *   2. Run this injector:  BBMouseInjector.exe
 *      - It auto-detects shadPS4.exe and injects BBMouseAndFOV.dll
 *        from the same directory.
 *   3. Press F1 in-game to enable mouse camera.
 *
 * How DLL injection works (simplified):
 *   - We find the target process (shadPS4) by name.
 *   - We allocate memory inside that process and write the full path
 *     of our DLL into it.
 *   - We create a remote thread in that process that calls LoadLibraryA()
 *     with our DLL path as the argument.
 *   - Windows loads our DLL into the target process, DllMain runs,
 *     and our code starts executing inside shadPS4.
 */

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <TlHelp32.h>
#include <cstdio>
#include <string>

// ---------------------------------------------------------------------------
// Find a process ID by executable name
// ---------------------------------------------------------------------------
static DWORD FindProcessByName(const wchar_t* processName) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;

    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);

    DWORD pid = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, processName) == 0) {
                pid = pe.th32ProcessID;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }

    CloseHandle(snap);
    return pid;
}

// ---------------------------------------------------------------------------
// Get the full path to the DLL (same directory as this injector)
// ---------------------------------------------------------------------------
static std::string GetDllPath() {
    char exePath[MAX_PATH]{};
    GetModuleFileNameA(nullptr, exePath, MAX_PATH);

    // Strip the exe filename, keep the directory
    std::string dir(exePath);
    size_t lastSlash = dir.find_last_of("\\/");
    if (lastSlash != std::string::npos)
        dir = dir.substr(0, lastSlash + 1);

    return dir + "BBMouseAndFOV.dll";
}

// ---------------------------------------------------------------------------
// Inject a DLL into a target process
// ---------------------------------------------------------------------------
enum class InjectResult {
    Success,
    OpenProcessFailed,
    AllocFailed,
    WriteFailed,
    ThreadFailed,
    LoadLibraryFailed,
};

static const char* InjectResultStr(InjectResult r) {
    switch (r) {
    case InjectResult::Success:             return "Success";
    case InjectResult::OpenProcessFailed:   return "Failed to open target process (try running as Administrator)";
    case InjectResult::AllocFailed:         return "Failed to allocate memory in target process";
    case InjectResult::WriteFailed:         return "Failed to write DLL path into target process";
    case InjectResult::ThreadFailed:        return "Failed to create remote thread in target process";
    case InjectResult::LoadLibraryFailed:   return "Remote LoadLibrary call failed (DLL not loaded)";
    }
    return "Unknown error";
}

static InjectResult InjectDll(DWORD pid, const char* dllPath) {
    // Open the target process with the permissions we need:
    //   - PROCESS_CREATE_THREAD:       to call CreateRemoteThread
    //   - PROCESS_VM_OPERATION:        to call VirtualAllocEx
    //   - PROCESS_VM_WRITE:            to call WriteProcessMemory
    //   - PROCESS_VM_READ:             to read back results
    //   - PROCESS_QUERY_INFORMATION:   to query the thread exit code
    HANDLE hProcess = OpenProcess(
        PROCESS_CREATE_THREAD | PROCESS_VM_OPERATION |
        PROCESS_VM_WRITE | PROCESS_VM_READ | PROCESS_QUERY_INFORMATION,
        FALSE, pid);

    if (!hProcess)
        return InjectResult::OpenProcessFailed;

    // Allocate memory in the target process for our DLL path string
    size_t pathLen = strlen(dllPath) + 1;
    void* remoteMem = VirtualAllocEx(hProcess, nullptr, pathLen,
        MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);

    if (!remoteMem) {
        CloseHandle(hProcess);
        return InjectResult::AllocFailed;
    }

    // Write the DLL path into the allocated memory
    SIZE_T written = 0;
    if (!WriteProcessMemory(hProcess, remoteMem, dllPath, pathLen, &written) ||
        written != pathLen) {
        VirtualFreeEx(hProcess, remoteMem, 0, MEM_RELEASE);
        CloseHandle(hProcess);
        return InjectResult::WriteFailed;
    }

    // Get the address of LoadLibraryA in kernel32.dll.
    // Since kernel32 is loaded at the same address in every process,
    // we can use our own address.
    FARPROC loadLibAddr = GetProcAddress(GetModuleHandleA("kernel32.dll"), "LoadLibraryA");

    // Create a thread in the target process that calls:
    //   LoadLibraryA("C:\\...\\BBMouseAndFOV.dll")
    HANDLE hThread = CreateRemoteThread(
        hProcess,
        nullptr,                                    // default security
        0,                                          // default stack size
        (LPTHREAD_START_ROUTINE)loadLibAddr,        // thread entry = LoadLibraryA
        remoteMem,                                  // argument = pointer to DLL path
        0,                                          // run immediately
        nullptr);

    if (!hThread) {
        VirtualFreeEx(hProcess, remoteMem, 0, MEM_RELEASE);
        CloseHandle(hProcess);
        return InjectResult::ThreadFailed;
    }

    // Wait for LoadLibraryA to finish (up to 10 seconds)
    WaitForSingleObject(hThread, 10000);

    // Check if LoadLibrary returned a non-null HMODULE (success)
    DWORD exitCode = 0;
    GetExitCodeThread(hThread, &exitCode);

    CloseHandle(hThread);
    VirtualFreeEx(hProcess, remoteMem, 0, MEM_RELEASE);
    CloseHandle(hProcess);

    // exitCode is the return value of LoadLibraryA (truncated to DWORD).
    // 0 means it failed.
    if (exitCode == 0)
        return InjectResult::LoadLibraryFailed;

    return InjectResult::Success;
}

// ---------------------------------------------------------------------------
// Console colors for pretty output
// ---------------------------------------------------------------------------
static void SetColor(WORD color) {
    HANDLE hConsole = GetStdHandle(STD_OUTPUT_HANDLE);
    SetConsoleTextAttribute(hConsole, color);
}

static constexpr WORD COLOR_DEFAULT = FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE;
static constexpr WORD COLOR_GREEN   = FOREGROUND_GREEN | FOREGROUND_INTENSITY;
static constexpr WORD COLOR_RED     = FOREGROUND_RED | FOREGROUND_INTENSITY;
static constexpr WORD COLOR_YELLOW  = FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_INTENSITY;
static constexpr WORD COLOR_CYAN    = FOREGROUND_GREEN | FOREGROUND_BLUE | FOREGROUND_INTENSITY;

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------
int main() {
    SetColor(COLOR_CYAN);
    printf("=============================================\n");
    printf("  Bloodborne Mouse & FOV - DLL Injector\n");
    printf("  Based on CE script by imedved (v1.03)\n");
    printf("=============================================\n\n");
    SetColor(COLOR_DEFAULT);

    // --- Locate the DLL ---
    std::string dllPath = GetDllPath();
    DWORD attrs = GetFileAttributesA(dllPath.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        SetColor(COLOR_RED);
        printf("[ERROR] DLL not found: %s\n", dllPath.c_str());
        printf("        Make sure BBMouseAndFOV.dll is in the same folder as this injector.\n");
        SetColor(COLOR_DEFAULT);
        printf("\nPress any key to exit...\n");
        getchar();
        return 1;
    }
    printf("[OK] DLL found: %s\n", dllPath.c_str());

    // --- Find shadPS4 process ---
    // Try common executable names for shadPS4
    static const wchar_t* processNames[] = {
        L"shadPS4.exe",
        L"shadps4.exe",
        L"Shadps4.exe",
        L"shadPS4-Win64.exe",
        L"shadPS4-qt.exe",
    };

    DWORD pid = 0;
    const wchar_t* foundName = nullptr;

    printf("[..] Searching for shadPS4 process...\n");

    for (const auto* name : processNames) {
        pid = FindProcessByName(name);
        if (pid) {
            foundName = name;
            break;
        }
    }

    if (!pid) {
        SetColor(COLOR_YELLOW);
        printf("[WAIT] shadPS4 not found. Waiting for it to start...\n");
        printf("       (Start shadPS4 and load Bloodborne, or press Ctrl+C to cancel)\n");
        SetColor(COLOR_DEFAULT);

        // Poll every 2 seconds until we find it
        while (!pid) {
            Sleep(2000);
            for (const auto* name : processNames) {
                pid = FindProcessByName(name);
                if (pid) {
                    foundName = name;
                    break;
                }
            }
        }

        // Give the emulator time to initialize and map the game
        SetColor(COLOR_YELLOW);
        printf("[WAIT] Found shadPS4! Waiting 10 seconds for game to load...\n");
        SetColor(COLOR_DEFAULT);
        Sleep(10000);
    }

    SetColor(COLOR_GREEN);
    printf("[OK] Found: %ls (PID: %lu)\n", foundName, pid);
    SetColor(COLOR_DEFAULT);

    // --- Inject ---
    printf("[..] Injecting DLL...\n");
    InjectResult result = InjectDll(pid, dllPath.c_str());

    if (result == InjectResult::Success) {
        SetColor(COLOR_GREEN);
        printf("\n[SUCCESS] DLL injected successfully!\n\n");
        SetColor(COLOR_CYAN);
        printf("  Controls:\n");
        printf("    F1          - Toggle mouse camera\n");
        printf("    F2          - Toggle FOV override\n");
        printf("    +/-         - Adjust mouse sensitivity\n");
        printf("    Numpad +/-  - Adjust FOV\n\n");
        SetColor(COLOR_DEFAULT);
    } else {
        SetColor(COLOR_RED);
        printf("\n[FAILED] %s\n", InjectResultStr(result));
        if (result == InjectResult::OpenProcessFailed) {
            printf("         Try running this injector as Administrator.\n");
        }
        SetColor(COLOR_DEFAULT);
    }

    printf("Press any key to exit...\n");
    getchar();
    return (result == InjectResult::Success) ? 0 : 1;
}
