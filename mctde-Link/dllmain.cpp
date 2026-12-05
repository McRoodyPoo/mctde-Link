#include "pch.h"

#include <windows.h>
#include <string>
#include <cstring>
#include <cstdio>
#include <vector>
#include <algorithm>
#include "D3DOverlay.h"
#include "PhantomUnleashed.h"
#include "HideSoulCounter.h"

#ifdef MCTDE_LINK_SINGLE_DLL
extern "C" void McTDE_NetOverlay_OnProcessAttach(HMODULE hModule);
extern "C" void McTDE_NetOverlay_OnProcessDetach(int processTerminating);
extern "C" __declspec(dllexport) void initialize_plugin();
extern "C" void McTDE_VersionChecker_Start();
#endif

HMODULE g_realD3D9 = NULL;

typedef void* (WINAPI* Direct3DCreate9_t)(UINT SDKVersion);
typedef HRESULT(WINAPI* Direct3DCreate9Ex_t)(UINT SDKVersion, void** ppD3D);

Direct3DCreate9_t g_realDirect3DCreate9 = NULL;
Direct3DCreate9Ex_t g_realDirect3DCreate9Ex = NULL;

const char* HUB_INI_FILE = ".\\mctde-link.ini";
const char* HUB_LOG_FILE = "mctde-link.log";

HWND g_gameWindow = NULL;

static volatile LONG g_compatChainloadState = 0;
static bool g_hubLoggingConfigured = false;
static bool g_hubLoggingEnabled = false;

// ------------------------------------------------------------
// Path helpers
// ------------------------------------------------------------

std::string GetExeDirectory()
{
    char exePath[MAX_PATH] = { 0 };

    if (GetModuleFileNameA(NULL, exePath, MAX_PATH) == 0)
    {
        return ".";
    }

    char* lastSlash = strrchr(exePath, '\\');
    if (!lastSlash)
    {
        return ".";
    }

    *lastSlash = '\0';
    return std::string(exePath);
}

bool IsAbsolutePathA(const char* path)
{
    if (!path || !path[0])
    {
        return false;
    }

    // C:\folder or D:/folder
    if (((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z')) &&
        path[1] == ':' &&
        (path[2] == '\\' || path[2] == '/'))
    {
        return true;
    }

    // UNC path: \\server\share
    return (path[0] == '\\' && path[1] == '\\');
}

std::string ResolveGamePath(const char* path)
{
    if (!path || !path[0])
    {
        return "";
    }

    if (IsAbsolutePathA(path))
    {
        return std::string(path);
    }

    std::string base = GetExeDirectory();
    if (!base.empty() && base[base.size() - 1] != '\\' && base[base.size() - 1] != '/')
    {
        base += "\\";
    }

    return base + path;
}

std::string GetHubIniPath()
{
    return ResolveGamePath(HUB_INI_FILE);
}

std::string GetHubLogPath()
{
    return ResolveGamePath(HUB_LOG_FILE);
}

std::string GetFileNameOnly(const std::string& path)
{
    size_t slash = path.find_last_of("\\/");
    if (slash == std::string::npos)
    {
        return path;
    }

    return path.substr(slash + 1);
}

bool EqualsIgnoreCaseA(const std::string& a, const std::string& b)
{
    return _stricmp(a.c_str(), b.c_str()) == 0;
}

// ------------------------------------------------------------
// Logging
// ------------------------------------------------------------

bool IsHubLoggingEnabled()
{
    if (!g_hubLoggingConfigured)
    {
        std::string iniPath = GetHubIniPath();
        g_hubLoggingEnabled = GetPrivateProfileIntA("Settings", "EnableLogging", 0, iniPath.c_str()) != 0;
        g_hubLoggingConfigured = true;
    }

    return g_hubLoggingEnabled;
}

void CleanupHubLogIfDisabled()
{
    if (IsHubLoggingEnabled())
        return;

    std::string logPath = GetHubLogPath();
    DeleteFileA(logPath.c_str());
}

void WriteHubLog(const char* message)
{
    if (!IsHubLoggingEnabled())
        return;

    std::string logPath = GetHubLogPath();

    HANDLE file = CreateFileA(
        logPath.c_str(),
        FILE_APPEND_DATA,
        FILE_SHARE_READ,
        NULL,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        NULL
    );

    if (file != INVALID_HANDLE_VALUE)
    {
        DWORD written = 0;
        WriteFile(file, message, (DWORD)strlen(message), &written, NULL);
        WriteFile(file, "\r\n", 2, &written, NULL);
        CloseHandle(file);
    }
}

void WriteHubLogString(const std::string& message)
{
    WriteHubLog(message.c_str());
}

std::string GetWindowsErrorMessage(DWORD errorCode)
{
    char errorText[1024] = { 0 };

    FormatMessageA(
        FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        NULL,
        errorCode,
        0,
        errorText,
        sizeof(errorText),
        NULL
    );

    return std::string(errorText);
}

// ------------------------------------------------------------
// Sean-style helper exports
// Phantom_Break.dll expects these from d3d9.dll.
// ------------------------------------------------------------

HWND __cdecl get_game_window()
{
    if (g_gameWindow)
    {
        return g_gameWindow;
    }

    g_gameWindow = FindWindowA(NULL, "DARK SOULS");

    if (!g_gameWindow)
    {
        g_gameWindow = GetForegroundWindow();
    }

    return g_gameWindow;
}

bool __cdecl console_is_open()
{
    return false;
}

bool __cdecl print_console(std::string& message)
{
    std::string logMessage = "[Phantom_Break] ";
    logMessage += message;

    WriteHubLogString(logMessage);

    return true;
}

// ------------------------------------------------------------
// Load the real d3d9.dll we forward to
// ------------------------------------------------------------
//
// Default: the system d3d9.dll (System32 / SysWOW64). [Compatibility] RealD3D9Path can
// point at a different D3D9 implementation instead -- e.g. DXVK's d3d9.dll renamed to
// d3d9_dxvk.dll and placed next to this DLL -- so the game renders through Vulkan while
// mctde-Link still owns the d3d9.dll slot. Relative paths resolve against the game folder.
// If the configured DLL is missing, is mctde-Link itself, or lacks Direct3DCreate9, we log
// it and fall back to the system d3d9.dll so the game still starts.

static HMODULE GetOwnModule()
{
    HMODULE self = NULL;
    GetModuleHandleExA(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        (LPCSTR)&GetOwnModule,
        &self);
    return self;
}

static HMODULE TryLoadConfiguredD3D9()
{
    std::string iniPath = GetHubIniPath();
    char configured[MAX_PATH] = { 0 };
    GetPrivateProfileStringA("Compatibility", "RealD3D9Path", "", configured, MAX_PATH, iniPath.c_str());

    if (configured[0] == '\0')
    {
        return NULL;
    }

    std::string path = ResolveGamePath(configured);
    HMODULE module = LoadLibraryA(path.c_str());

    if (!module)
    {
        DWORD errorCode = GetLastError();
        std::string message = "Failed to load [Compatibility] RealD3D9Path: ";
        message += path;
        message += ". Error code: ";
        message += std::to_string(errorCode);
        message += ". Message: ";
        message += GetWindowsErrorMessage(errorCode);
        message += " Falling back to system d3d9.dll.";
        WriteHubLogString(message);
        return NULL;
    }

    if (module == GetOwnModule())
    {
        // Pointing at ourselves would make Direct3DCreate9 call itself forever.
        FreeLibrary(module);
        WriteHubLogString("[Compatibility] RealD3D9Path points at mctde-Link's own d3d9.dll; ignoring it. "
                          "Rename the other D3D9 DLL (e.g. d3d9_dxvk.dll). Falling back to system d3d9.dll.");
        return NULL;
    }

    if (!GetProcAddress(module, "Direct3DCreate9"))
    {
        FreeLibrary(module);
        WriteHubLogString("[Compatibility] RealD3D9Path has no Direct3DCreate9 export: " + path +
                          ". Falling back to system d3d9.dll.");
        return NULL;
    }

    WriteHubLogString("Loaded real d3d9 from [Compatibility] RealD3D9Path: " + path);
    return module;
}

void LoadRealD3D9()
{
    // Called from both HubThread and the game's main thread (Direct3DCreate9), which can race.
    // Publish g_realD3D9 LAST, after the function pointers, so a thread that sees it non-NULL
    // never reads a NULL Direct3DCreate9 (that made the game's D3D init fail). No lock: a lock
    // held across LoadLibrary can deadlock against the loader lock. If two threads both load,
    // the loser drops its extra reference; both resolved the same module and pointers.
    if (InterlockedCompareExchangePointer((PVOID volatile*)&g_realD3D9, NULL, NULL))
    {
        return;
    }

    HMODULE module = TryLoadConfiguredD3D9();

    if (!module)
    {
        char systemPath[MAX_PATH] = { 0 };

        if (GetSystemDirectoryA(systemPath, MAX_PATH) == 0)
        {
            WriteHubLog("GetSystemDirectoryA failed.");
            return;
        }

        std::string realPath = std::string(systemPath) + "\\d3d9.dll";

        module = LoadLibraryA(realPath.c_str());

        if (!module)
        {
            DWORD errorCode = GetLastError();

            std::string message = "Failed to load real system d3d9.dll. Error code: ";
            message += std::to_string(errorCode);
            message += ". Message: ";
            message += GetWindowsErrorMessage(errorCode);

            WriteHubLogString(message);
            return;
        }

        WriteHubLog("Loaded real system d3d9.dll.");
    }

    Direct3DCreate9_t create9 =
        (Direct3DCreate9_t)GetProcAddress(module, "Direct3DCreate9");

    Direct3DCreate9Ex_t create9Ex =
        (Direct3DCreate9Ex_t)GetProcAddress(module, "Direct3DCreate9Ex");

    g_realDirect3DCreate9 = create9;
    g_realDirect3DCreate9Ex = create9Ex;

    if (InterlockedCompareExchangePointer((PVOID volatile*)&g_realD3D9, module, NULL) != NULL)
    {
        // Another thread published first; keep its handle and drop our extra reference.
        FreeLibrary(module);
        return;
    }

    if (create9)
        WriteHubLog("Found Direct3DCreate9.");
    else
        WriteHubLog("Could not find Direct3DCreate9.");

    if (create9Ex)
        WriteHubLog("Found Direct3DCreate9Ex.");
    else
        WriteHubLog("Could not find Direct3DCreate9Ex.");
}

// ------------------------------------------------------------
// Plugin support
// ------------------------------------------------------------

typedef void(__cdecl* InitializePluginFunc)();

void TryInitializePlugin(HMODULE loadedDll, const char* dllName)
{
    FARPROC initProc = GetProcAddress(loadedDll, "initialize_plugin");

    if (!initProc)
    {
        std::string message = dllName;
        message += " has no initialize_plugin export; leaving it loaded as a DllMain-only compatibility DLL.";
        WriteHubLogString(message);
        return;
    }

    std::string message = "Calling initialize_plugin for ";
    message += dllName;
    message += ".";

    WriteHubLogString(message);

    InitializePluginFunc initializePlugin = (InitializePluginFunc)initProc;
    initializePlugin();

    message = "Finished initialize_plugin for ";
    message += dllName;
    message += ".";

    WriteHubLogString(message);

    FARPROC renderProc = GetProcAddress(loadedDll, "render_overlay");

    if (renderProc)
    {
        message = "Found render_overlay in ";
        message += dllName;
        message += ", but mctde-Link does not call foreign render_overlay callbacks. DllMain/initialize_plugin startup is still supported.";

        WriteHubLogString(message);
    }
}

// ------------------------------------------------------------
// Load one DLL
// ------------------------------------------------------------

void LoadOneDll(const char* dllName)
{
    if (!dllName || strlen(dllName) == 0)
    {
        return;
    }

    std::string resolvedPath = ResolveGamePath(dllName);
    std::string fileName = GetFileNameOnly(resolvedPath);

    // Do not recursively load another d3d9 proxy through the compatibility chainloader.
    if (EqualsIgnoreCaseA(fileName, "d3d9.dll"))
    {
        std::string skipMessage = "Skipping ";
        skipMessage += resolvedPath;
        skipMessage += " because d3d9.dll is mctde-Link's own proxy slot.";
        WriteHubLogString(skipMessage);
        return;
    }

    // The in-frame overlay is now drawn inside d3d9.dll itself. A leftover copy of the old
    // standalone overlay companion would double-hook the device (it created its own throwaway
    // device and patched the shared Present/Reset vtable) and destabilize DSFix. Refuse to load
    // it so a stale file in the chainload folder never breaks things -- no user cleanup needed.
    if (EqualsIgnoreCaseA(fileName, "mctde_overlay.dll"))
    {
        std::string skipMessage = "Skipping ";
        skipMessage += resolvedPath;
        skipMessage += " because the in-frame overlay is now built into d3d9.dll (obsolete companion).";
        WriteHubLogString(skipMessage);
        return;
    }

    std::string attemptMessage = "Attempting to load compatibility DLL ";
    attemptMessage += resolvedPath;
    attemptMessage += ".";

    WriteHubLogString(attemptMessage);

    HMODULE loadedDll = LoadLibraryA(resolvedPath.c_str());

    if (!loadedDll)
    {
        DWORD errorCode = GetLastError();

        std::string message = "Failed to load ";
        message += resolvedPath;
        message += ". Error code: ";
        message += std::to_string(errorCode);
        message += ". Message: ";
        message += GetWindowsErrorMessage(errorCode);

        WriteHubLogString(message);
        return;
    }

    std::string successMessage = "Loaded compatibility DLL ";
    successMessage += resolvedPath;
    successMessage += ".";

    WriteHubLogString(successMessage);

    TryInitializePlugin(loadedDll, resolvedPath.c_str());
}

// ------------------------------------------------------------
// Load DLLs from mctde-link.ini
// ------------------------------------------------------------

void LoadGenericDlls()
{
    WriteHubLog("Loading GenericDLL entries from mctde-link.ini.");

    std::string iniPath = GetHubIniPath();
    char dllName[MAX_PATH] = { 0 };

    for (int i = 0; i < 32; i++)
    {
        ZeroMemory(dllName, sizeof(dllName));

        char keyName[32] = { 0 };
        sprintf_s(keyName, sizeof(keyName), "GenericDLL%d", i);

        GetPrivateProfileStringA(
            "DLLs",
            keyName,
            "",
            dllName,
            MAX_PATH,
            iniPath.c_str()
        );

        if (strlen(dllName) == 0)
        {
            continue;
        }

        LoadOneDll(dllName);
    }

    WriteHubLog("Finished loading GenericDLL entries.");
}

void LoadDllsFromFolder(const char* folderName)
{
    if (!folderName || !folderName[0])
    {
        return;
    }

    std::string folder = ResolveGamePath(folderName);
    std::string mask = folder;
    if (!mask.empty() && mask[mask.size() - 1] != '\\' && mask[mask.size() - 1] != '/')
    {
        mask += "\\";
    }
    mask += "*.dll";

    WIN32_FIND_DATAA findData;
    ZeroMemory(&findData, sizeof(findData));

    HANDLE find = FindFirstFileA(mask.c_str(), &findData);
    if (find == INVALID_HANDLE_VALUE)
    {
        std::string message = "Compatibility chainload folder not found or empty: ";
        message += folder;
        WriteHubLogString(message);
        return;
    }

    std::vector<std::string> dlls;

    do
    {
        if (findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
        {
            continue;
        }

        std::string name = findData.cFileName;
        if (EqualsIgnoreCaseA(name, "d3d9.dll"))
        {
            continue;
        }

        std::string full = folder;
        if (!full.empty() && full[full.size() - 1] != '\\' && full[full.size() - 1] != '/')
        {
            full += "\\";
        }
        full += name;
        dlls.push_back(full);
    }
    while (FindNextFileA(find, &findData));

    FindClose(find);

    std::sort(dlls.begin(), dlls.end(), [](const std::string& a, const std::string& b) {
        return _stricmp(a.c_str(), b.c_str()) < 0;
    });

    std::string message = "Loading compatibility chainload folder: ";
    message += folder;
    WriteHubLogString(message);

    for (size_t i = 0; i < dlls.size(); i++)
    {
        LoadOneDll(dlls[i].c_str());
    }

    WriteHubLog("Finished loading compatibility chainload folder.");
}

void LoadCompatibilityDllsOnce()
{
    LONG previous = InterlockedCompareExchange(&g_compatChainloadState, 1, 0);

    if (previous == 2)
    {
        return;
    }

    if (previous == 1)
    {
        // Re-entrant LoadLibrary/DllMain paths can happen with hook DLLs. Do not wait here;
        // waiting can deadlock if the DLL being loaded touches d3d9 during its own startup.
        WriteHubLog("Compatibility DLL chainload pass already in progress; skipping re-entrant call.");
        return;
    }

    WriteHubLog("Starting compatibility DLL chainload pass.");

    LoadGenericDlls();

    std::string iniPath = GetHubIniPath();
    char folderName[MAX_PATH] = { 0 };
    GetPrivateProfileStringA(
        "Compatibility",
        "ChainloadFolder",
        "mctde-Link_Chainload",
        folderName,
        MAX_PATH,
        iniPath.c_str()
    );

    if (strlen(folderName) > 0)
    {
        LoadDllsFromFolder(folderName);
    }

    WriteHubLog("Finished compatibility DLL chainload pass.");
    InterlockedExchange(&g_compatChainloadState, 2);
}

// ------------------------------------------------------------
// Built-in mctde-Link modules
// ------------------------------------------------------------

void StartBuiltInModules()
{
    // Load third-party compatibility DLLs before the built-in overlay begins its delayed hook setup.
    // This lets DllMain-driven mods such as PTDE Practice Tool's dinput8/hudhook DLL install early.
    LoadCompatibilityDllsOnce();

#ifdef MCTDE_LINK_SINGLE_DLL
    WriteHubLog("Starting built-in MCTDE_NetOverlay module.");
    initialize_plugin();

    WriteHubLog("Starting built-in VersionChecker module.");
    McTDE_VersionChecker_Start();

    // NOTE: PhantomUnleashed is intentionally NOT started here. It must gate synchronously on
    // the game's main thread (see Direct3DCreate9 / Direct3DCreate9Ex) so the phantom-cap
    // patches and pool segregation are in place BEFORE the game opens. Starting it on this
    // HubThread would race the game's own startup.
#endif
}

// ------------------------------------------------------------
// Main hub thread
// ------------------------------------------------------------

DWORD WINAPI HubThread(LPVOID)
{
    CleanupHubLogIfDisabled();
    WriteHubLog("----------------------------------------");
    WriteHubLog("MCTDE d3d9 hub started.");

    g_gameWindow = FindWindowA(NULL, "DARK SOULS");

    if (g_gameWindow)
        WriteHubLog("Found DARK SOULS window.");
    else
        WriteHubLog("Could not find DARK SOULS window yet.");

    LoadRealD3D9();

    // Install the in-frame overlay's device hooks now -- before the chainload pass (DSFix /
    // Phantom_Break) and before the game creates its device -- so our Present draw lands inner
    // to DSFix's frame composite (otherwise DSFix paints over the overlay during gameplay).
    D3DOverlay_InstallEarly((void*)g_realDirect3DCreate9);

    StartBuiltInModules();

    WriteHubLog("mctde-Link single-dll d3d9 finished loading.");

    return 0;
}

// ------------------------------------------------------------
// Launcher guard
// mctde_launcher.exe sets MCTDE_VIA_LAUNCHER=1 on the game process it spawns. If the game was
// started WITHOUT the launcher (env var absent) -- whether by Steam launching DARKSOULS.exe
// directly or a folder double-click -- close the game and reopen the launcher, so play always
// goes through it. Only enforced when a launcher is present beside the game, and can be turned
// off with [Launcher] RequireLauncher=0 in mctde-link.ini.
//
// On Linux (Wine / Proton) the launcher is the native mctde-launcher when it's in the folder:
// see OpenNativeLauncher(). mctde_launcher.exe is only the fallback there.
//
// The reopened launcher is started "clean" so it isn't tied to Steam's PTDE session:
//   * CREATE_BREAKAWAY_FROM_JOB pulls it out of Steam's kill-on-close job (Steam launches the
//     game inside one); otherwise Steam keeps counting the app as running after we close it.
//   * We strip the inherited Steam* env vars (SteamClientLaunch / SteamAppId / SteamGameId /
//     ...). Steam treats a child carrying those as a continuation of the PTDE session, which is
//     why a hand-opened launcher shows Spacewar but a mod-reopened one stayed on PTDE. With them
//     gone, the reopened launcher behaves like a hand-opened one and Steam drops PTDE.
// ------------------------------------------------------------

// Remove every Steam* variable from THIS process's environment. Safe because the caller
// ExitProcess()es right after spawning the launcher, which inherits this cleaned environment.
static void StripSteamEnvFromCurrentProcess()
{
    LPWCH block = GetEnvironmentStringsW();
    if (!block) return;
    std::vector<std::wstring> names;
    for (LPWCH p = block; *p; )
    {
        std::wstring entry(p);
        p += entry.size() + 1;
        size_t eq = entry.find(L'=');
        if (eq == std::wstring::npos || eq == 0) continue;   // skip drive entries like "=C:"
        if (_wcsnicmp(entry.c_str(), L"Steam", 5) == 0)
            names.push_back(entry.substr(0, eq));
    }
    FreeEnvironmentStringsW(block);
    for (const std::wstring& n : names)
        SetEnvironmentVariableW(n.c_str(), NULL);
}

// Quote one argument for a Windows command line (CommandLineToArgvW rules; Wine splits the same
// way when it builds a Unix argv).
static std::wstring QuoteArgW(const std::wstring& a)
{
    std::wstring out = L"\"";
    size_t bs = 0;
    for (wchar_t c : a)
    {
        if (c == L'\\') { ++bs; out += c; continue; }
        if (c == L'"') out.append(bs + 1, L'\\');
        bs = 0;
        out += c;
    }
    out.append(bs, L'\\');
    return out + L"\"";
}

// Linux: open the native launcher (mctde-launcher, a Linux program with no .exe) that sits beside
// the game, from inside Wine / Proton. Returns true once it is opening.
//
// Wine starts a Unix program when CreateProcess is pointed at one, so a small sh script does the
// work and reports on its stdout:
//   - it first tries the launcher right here (plain Wine, Proton without a container);
//   - inside Proton's Steam Linux Runtime container the host's Qt isn't visible and that fails, so
//     it asks the Steam client to run the launcher outside the container
//     (steam-runtime-launch-client --alongside-steam).
// Each route is probed with `mctde-launcher --help` before it's used, and the script prints "ok"
// only once a probe passed. Anything else -- not Wine, no native launcher, no sh, no working
// route, no answer in time -- returns false and the caller carries on as it would without one.
static bool OpenNativeLauncher()
{
    HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    if (!ntdll || !GetProcAddress(ntdll, "wine_get_version")) return false;   // real Windows

    wchar_t exePath[MAX_PATH] = { 0 };
    if (!GetModuleFileNameW(NULL, exePath, MAX_PATH)) return false;
    std::wstring dirW = exePath;
    size_t slash = dirW.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return false;
    dirW.resize(slash);                                   // the DATA folder, no trailing separator
    DWORD attr = GetFileAttributesW((dirW + L"\\mctde-launcher").c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) return false;

    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    typedef char*    (__cdecl *ToUnixFn)(const wchar_t*);
    typedef wchar_t* (__cdecl *ToDosFn)(const char*);
    ToUnixFn toUnix = k32 ? (ToUnixFn)GetProcAddress(k32, "wine_get_unix_file_name") : nullptr;
    ToDosFn  toDos  = k32 ? (ToDosFn)GetProcAddress(k32, "wine_get_dos_file_name") : nullptr;
    if (!toUnix || !toDos) return false;

    char* ud = toUnix(dirW.c_str());
    if (!ud) return false;
    wchar_t unixDir[2048] = { 0 };
    int n = MultiByteToWideChar(CP_UTF8, 0, ud, -1, unixDir, 2048);
    HeapFree(GetProcessHeap(), 0, ud);
    if (n <= 0 || unixDir[0] != L'/') return false;

    wchar_t* shDos = toDos("/bin/sh");
    if (!shDos) return false;
    std::wstring sh = shDos;
    HeapFree(GetProcessHeap(), 0, shDos);

    // $1 = the DATA folder. The WINE* variables are this Wine's own bookkeeping; they must not
    // follow the launcher into the Proton run it starts on PLAY.
    static const wchar_t* script =
        L"d=$1; l=\"$d/mctde-launcher\"\n"
        L"[ -x \"$l\" ] || { echo fail; exit 0; }\n"
        L"if \"$l\" --help >/dev/null 2>&1; then\n"
        L"  echo ok\n"
        L"  unset WINELOADER WINEDLLPATH WINESERVER WINEPREFIX WINEDATADIR WINEHOMEDIR WINEBUILDDIR"
        L" WINECONFIGDIR WINEUSERNAME WINEDLLDIR0 WINEDLLDIR1 WINELOADERNOEXEC WINEPRELOADRESERVE\n"
        L"  cd \"$d\" && exec \"$l\" --dir \"$d\" >/dev/null 2>&1\n"
        L"fi\n"
        L"for c in steam-runtime-launch-client"
        L" /usr/lib/pressure-vessel/from-host/bin/steam-runtime-launch-client"
        L" /run/pressure-vessel/pv-from-host/bin/steam-runtime-launch-client; do\n"
        L"  command -v \"$c\" >/dev/null 2>&1 || continue\n"
        L"  \"$c\" --alongside-steam -- \"$l\" --help >/dev/null 2>&1 || continue\n"
        L"  echo ok\n"
        L"  exec \"$c\" --alongside-steam --directory=\"$d\" -- \"$l\" --dir \"$d\" >/dev/null 2>&1\n"
        L"done\n"
        L"echo fail\n";

    // The verdict comes back through a temp file used as the script's stdout. (Not a pipe: Wine
    // can't hand one of its pipes to a Unix child, only a real file.)
    wchar_t tmpDir[MAX_PATH] = { 0 }, tmpFile[MAX_PATH] = { 0 };
    if (!GetTempPathW(MAX_PATH, tmpDir) || !GetTempFileNameW(tmpDir, L"mct", 0, tmpFile)) return false;
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE wr = CreateFileW(tmpFile, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, NULL);
    if (wr == INVALID_HANDLE_VALUE) { DeleteFileW(tmpFile); return false; }

    std::wstring cmd = QuoteArgW(sh) + L" -c " + QuoteArgW(script) + L" sh " + QuoteArgW(unixDir);
    std::vector<wchar_t> cb(cmd.begin(), cmd.end()); cb.push_back(0);
    STARTUPINFOW si = { sizeof(si) };
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    PROCESS_INFORMATION pi = { 0 };
    BOOL started = CreateProcessW(sh.c_str(), cb.data(), NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
    CloseHandle(wr);
    if (!started) { DeleteFileW(tmpFile); return false; }
    // Wine returns no handles for a Unix child; close whatever came back.
    if (pi.hThread) CloseHandle(pi.hThread);
    if (pi.hProcess) CloseHandle(pi.hProcess);

    // Wait for the script's verdict: "ok" (the launcher is opening) or "fail". The probes take
    // well under a second; the limit only covers a route that hangs.
    bool ok = false;
    for (int i = 0; i < 100; ++i)                         // up to ~10 s
    {
        Sleep(100);
        HANDLE rd = CreateFileW(tmpFile, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                NULL, OPEN_EXISTING, 0, NULL);
        if (rd == INVALID_HANDLE_VALUE) continue;
        char buf[64] = { 0 }; DWORD r = 0;
        ReadFile(rd, buf, sizeof(buf) - 1, &r, NULL);
        CloseHandle(rd);
        if (strstr(buf, "ok")) { ok = true; break; }
        if (strstr(buf, "fail")) break;
    }
    DeleteFileW(tmpFile);
    return ok;
}

void EnforceLauncherOnce()
{
    static volatile LONG done = 0;
    if (InterlockedExchange(&done, 1) != 0) return;   // run at most once per process

    // Launched by the launcher? Then proceed normally.
    char env[8] = { 0 };
    if (GetEnvironmentVariableA("MCTDE_VIA_LAUNCHER", env, sizeof(env)) > 0 && env[0] == '1')
        return;

    std::string iniPath = GetHubIniPath();
    if (GetPrivateProfileIntA("Launcher", "RequireLauncher", 1, iniPath.c_str()) == 0)
        return;   // feature disabled

    // Linux: the native launcher takes over when it's in the folder. It starts the game through
    // Proton itself, so no .exe launcher is needed there.
    if (OpenNativeLauncher())
    {
        WriteHubLog("Game started without the launcher; opened the native Linux launcher (mctde-launcher) and exiting.");
        ExitProcess(0);
    }

    std::string launcher = ResolveGamePath("mctde_launcher.exe");
    DWORD attr = GetFileAttributesA(launcher.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY))
        return;   // no launcher present -- don't strand the player with no way back in

    WriteHubLog("Game started without the launcher; reopening mctde_launcher.exe (clean) and exiting.");

    // Strip Steam's session env so the reopened launcher isn't seen as part of the PTDE session.
    StripSteamEnvFromCurrentProcess();

    STARTUPINFOA si = { sizeof(si) };
    PROCESS_INFORMATION pi = { 0 };
    std::string dir = GetExeDirectory();
    std::string cmd = "\"" + launcher + "\"";

    // Try to break the launcher out of Steam's kill-on-close job; fall back to a plain launch
    // if breakaway is refused (no job, or the job forbids it).
    std::vector<char> cb(cmd.begin(), cmd.end()); cb.push_back(0);
    BOOL launched = CreateProcessA(launcher.c_str(), cb.data(), NULL, NULL, FALSE,
                                   CREATE_BREAKAWAY_FROM_JOB, NULL, dir.c_str(), &si, &pi);
    if (!launched)
    {
        std::vector<char> cb2(cmd.begin(), cmd.end()); cb2.push_back(0);
        launched = CreateProcessA(launcher.c_str(), cb2.data(), NULL, NULL, FALSE,
                                  0, NULL, dir.c_str(), &si, &pi);
    }
    if (launched)
    {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    ExitProcess(0);   // close the game; the launcher is now up
}

// ------------------------------------------------------------
// Direct3D exports
// The d3d9.def file controls export names.
// ------------------------------------------------------------

extern "C" void* WINAPI Direct3DCreate9(UINT SDKVersion)
{
    EnforceLauncherOnce();   // may relaunch the launcher and exit before anything else runs
#ifdef MCTDE_LINK_SINGLE_DLL
    // PhantomUnleashed gate: runs synchronously on the GAME'S MAIN THREAD at its first D3D
    // touch -- before device creation and any multiplayer/session init. Shows the opt-in
    // prompt and applies the phantom-cap patches + pool segregation while the game is still
    // blocked here, so they are guaranteed to be in place before the game opens. Idempotent.
    PhantomUnleashed_Start();
    // Same gate point: blank the HUD soul-counter number if [HideSoulCounter] opts in.
    // Idempotent; runs on the game's main thread before device creation.
    HideSoulCounter_Start();
#endif

    LoadCompatibilityDllsOnce();
    LoadRealD3D9();

    if (!g_realDirect3DCreate9)
    {
        WriteHubLog("Direct3DCreate9 failed because real function was not found.");
        return NULL;
    }

    void* result = g_realDirect3DCreate9(SDKVersion);

    if (result)
    {
        WriteHubLog("Direct3DCreate9 succeeded.");
        D3DOverlay_HookFactory(result, false);
    }
    else
        WriteHubLog("Direct3DCreate9 returned NULL.");

    return result;
}

extern "C" HRESULT WINAPI Direct3DCreate9Ex(UINT SDKVersion, void** ppD3D)
{
    EnforceLauncherOnce();
#ifdef MCTDE_LINK_SINGLE_DLL
    // See Direct3DCreate9 above: gate PhantomUnleashed on the game's main thread before it
    // proceeds. Idempotent -- whichever Create entry the game uses, this runs exactly once.
    PhantomUnleashed_Start();
    // Same gate point: blank the HUD soul-counter number if [HideSoulCounter] opts in.
    // Idempotent; runs on the game's main thread before device creation.
    HideSoulCounter_Start();
#endif

    LoadCompatibilityDllsOnce();
    LoadRealD3D9();

    if (!g_realDirect3DCreate9Ex)
    {
        WriteHubLog("Direct3DCreate9Ex failed because real function was not found.");
        return E_FAIL;
    }

    HRESULT result = g_realDirect3DCreate9Ex(SDKVersion, ppD3D);

    if (SUCCEEDED(result))
    {
        WriteHubLog("Direct3DCreate9Ex succeeded.");
        if (ppD3D && *ppD3D)
            D3DOverlay_HookFactory(*ppD3D, true);
    }
    else
        WriteHubLog("Direct3DCreate9Ex failed.");

    return result;
}

// ------------------------------------------------------------
// DLL entry point
// ------------------------------------------------------------

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(hModule);

#ifdef MCTDE_LINK_SINGLE_DLL
        McTDE_NetOverlay_OnProcessAttach(hModule);
#endif

        HANDLE thread = CreateThread(
            NULL,
            0,
            HubThread,
            NULL,
            0,
            NULL
        );

        if (thread)
        {
            CloseHandle(thread);
        }
    }

    if (reason == DLL_PROCESS_DETACH)
    {
#ifdef MCTDE_LINK_SINGLE_DLL
        // reserved != NULL means the whole process is terminating (ExitProcess), not a
        // FreeLibrary unload; teardown must do next to nothing in that case (see the
        // zombie-process note in McTDE_NetOverlay_OnProcessDetach).
        McTDE_NetOverlay_OnProcessDetach(reserved != NULL);
#endif

        // reserved != NULL means the process is terminating: other threads (DXVK's workers
        // included) are already gone and the loader will detach the real d3d9 itself. Calling
        // FreeLibrary here would run its teardown against dead threads and can hang or crash
        // on exit. Only free it on a real dynamic unload.
        if (g_realD3D9 && reserved == NULL)
        {
            FreeLibrary(g_realD3D9);
            g_realD3D9 = NULL;
        }
    }

    return TRUE;
}
