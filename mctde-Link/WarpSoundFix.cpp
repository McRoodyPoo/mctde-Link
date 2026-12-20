/*
    WarpSoundFix  -  mctde-Link (built into d3d9.dll)

    Keeps the Traversal Trinket's sounds alive through a cutscene warp. Reversible; on by
    default via [WarpSoundFix] Enabled=1.

    ---- What goes wrong (static RE of the PTDE DARKSOULS.exe, image base 0x00400000) ----
    The trinket warps everyone with PlayCutsceneAndWarpAllPlayers. About 0.5 s into that, the
    game's sound manager runs command case 33 (0x006E91D1..0x006E9258), which walks the sound
    objects of the command's group and stops each one. The trinket's own sound belongs to that
    group, so it was cut off almost as soon as it started. ebx = the sound object:

        006E9217  8B D8                 mov  ebx, eax
        006E9219  85 DB                 test ebx, ebx
        006E921B  0F 84 A4 FB FF FF     jz   0x006E8DC5
        006E9221  8B 93 2C 01 00 00     mov  edx, [ebx+0x12C]   ; the object's group
        006E9227  3B 55 0C              cmp  edx, [ebp+0xC]     ; the command's group
        006E922A  75 2C                 jne  0x006E9258         ; other group: next object
        006E922C  8B 03                 mov  eax, [ebx]         ; ---- the 44 bytes we replace
        006E922E  8B 50 2C              mov  edx, [eax+0x2C]
        006E9231  8B CB                 mov  ecx, ebx
        006E9233  FF D2                 call edx                ; vtable +0x2C: flags
        006E9235  A8 10                 test al, 0x10
        006E9237  75 1F                 jne  0x006E9258         ; flagged: leave it playing
        006E9239  8B 03                 mov  eax, [ebx]
        006E923B  8B 50 30              mov  edx, [eax+0x30]
        006E923E  8B CB                 mov  ecx, ebx
        006E9240  FF D2                 call edx                ; vtable +0x30: which stop to use
        006E9242  84 C0                 test al, al
        006E9244  8B 03                 mov  eax, [ebx]
        006E9246  8B CB                 mov  ecx, ebx
        006E9248  74 07                 je   0x006E9251
        006E924A  8B 50 1C              mov  edx, [eax+0x1C]
        006E924D  FF D2                 call edx                ; vtable +0x1C ()
        006E924F  EB 07                 jmp  0x006E9258
        006E9251  8B 50 18              mov  edx, [eax+0x18]
        006E9254  6A 01                 push 1
        006E9256  FF D2                 call edx                ; vtable +0x18 (1): stop now
        006E9258  8B 44 24 28           mov  eax, [esp+0x28]    ; next object

    ---- The fix -----------------------------------------------------------------------
    A sound object keeps its event name as ASCII at [ebx+4]. The mod's own events in
    sound\frpg_smain are all named s1000900xx; vanilla has a single name that starts with
    "s1" (s123456789). So the replacement tests the first two characters and skips the object
    when they are "s1", then does exactly what the original did. `mov edx,[eax+N]; call edx`
    becomes `call [eax+N]` (one byte shorter, four times) to make room for the test:

        006E922C  66 81 7B 04 73 31     cmp  word ptr [ebx+4], 0x3173   ; "s1"
        006E9232  74 24                 je   0x006E9258                 ; ours: leave it playing
        006E9234  8B 03                 mov  eax, [ebx]
        006E9236  8B CB                 mov  ecx, ebx
        006E9238  FF 50 2C              call [eax+0x2C]
        006E923B  A8 10                 test al, 0x10
        006E923D  75 19                 jne  0x006E9258
        006E923F  8B 03                 mov  eax, [ebx]
        006E9241  8B CB                 mov  ecx, ebx
        006E9243  FF 50 30              call [eax+0x30]
        006E9246  84 C0                 test al, al
        006E9248  8B 03                 mov  eax, [ebx]
        006E924A  8B CB                 mov  ecx, ebx
        006E924C  74 05                 je   0x006E9253
        006E924E  FF 50 1C              call [eax+0x1C]
        006E9251  EB 05                 jmp  0x006E9258
        006E9253  6A 01                 push 1
        006E9255  FF 50 18              call [eax+0x18]

    Only rel8 jumps and register-relative calls, so the bytes are position independent. The
    one register the original left different is edx (it held the last call target); edx is
    caller-saved and is dead after a call either way.

    These are the same 44 bytes that were first tried as an on-disk exe patch and confirmed in
    game (the trinket's sound now plays through the warp). An exe that already has them is
    recognised below and counted as done.

    Checked outside the game: the signature below matches exactly once in the original exe;
    this module, run against a mapped copy of that exe, changes those 44 bytes and nothing
    else and puts them back on restore; and the original and replacement bytes, executed
    natively against a recording fake sound object, make the same calls in the same order for
    every flag/stop combination whenever the name does not start with "s1".

    ---- When it is written ------------------------------------------------------------
    From Direct3DCreate9, long before any cutscene warp can happen. PatchEngine freezes the
    other threads while it writes, but a thread frozen INSIDE one of the calls above would
    return into the middle of a rewritten instruction; nothing runs case 33 that early.

    ---- Why AoB, not the absolute RVA ------------------------------------------------
    Per mctde-Link house rules the site is located by a signature that is unique in the image
    (verified: exactly one match), so the patch survives relocation and minor build drift. The
    expected RVA is logged as a sanity cross-check, and is where we look to report what is
    there when neither the original nor the replacement is found.
*/
#include <windows.h>
#include <string>
#include <vector>
#include <cstdio>

#include "WarpSoundFix.h"
#include "PatchEngine.h"

// mctde-Link's shared logger (writes to the overlay log when [Settings] EnableLogging=1).
extern "C" void McTDE_NetOverlay_Log(const char* text);

namespace {

// 21 invariant bytes immediately before the stop logic (0x006E9217..0x006E922B). They are
// staged together with the replacement so PatchEngine::Verify() has real opcode bytes to
// confirm.
const uint8_t PREFIX[] = {
    0x8B,0xD8,                           // mov  ebx,eax
    0x85,0xDB,                           // test ebx,ebx
    0x0F,0x84,0xA4,0xFB,0xFF,0xFF,       // jz   0x006E8DC5
    0x8B,0x93,0x2C,0x01,0x00,0x00,       // mov  edx,[ebx+0x12C]
    0x3B,0x55,0x0C,                      // cmp  edx,[ebp+0xC]
    0x75,0x2C,                           // jne  0x006E9258
};

// The original 44 bytes at 0x006E922C.
const uint8_t ORIGINAL[] = {
    0x8B,0x03,                           // mov  eax,[ebx]
    0x8B,0x50,0x2C,                      // mov  edx,[eax+0x2C]
    0x8B,0xCB,                           // mov  ecx,ebx
    0xFF,0xD2,                           // call edx
    0xA8,0x10,                           // test al,0x10
    0x75,0x1F,                           // jne  0x006E9258
    0x8B,0x03,                           // mov  eax,[ebx]
    0x8B,0x50,0x30,                      // mov  edx,[eax+0x30]
    0x8B,0xCB,                           // mov  ecx,ebx
    0xFF,0xD2,                           // call edx
    0x84,0xC0,                           // test al,al
    0x8B,0x03,                           // mov  eax,[ebx]
    0x8B,0xCB,                           // mov  ecx,ebx
    0x74,0x07,                           // je   0x006E9251
    0x8B,0x50,0x1C,                      // mov  edx,[eax+0x1C]
    0xFF,0xD2,                           // call edx
    0xEB,0x07,                           // jmp  0x006E9258
    0x8B,0x50,0x18,                      // mov  edx,[eax+0x18]
    0x6A,0x01,                           // push 1
    0xFF,0xD2,                           // call edx
};

// The replacement 44 bytes.
const uint8_t PATCHED[] = {
    0x66,0x81,0x7B,0x04,0x73,0x31,       // cmp  word ptr [ebx+4],0x3173   ; "s1"
    0x74,0x24,                           // je   0x006E9258                ; ours: keep playing
    0x8B,0x03,                           // mov  eax,[ebx]
    0x8B,0xCB,                           // mov  ecx,ebx
    0xFF,0x50,0x2C,                      // call [eax+0x2C]
    0xA8,0x10,                           // test al,0x10
    0x75,0x19,                           // jne  0x006E9258
    0x8B,0x03,                           // mov  eax,[ebx]
    0x8B,0xCB,                           // mov  ecx,ebx
    0xFF,0x50,0x30,                      // call [eax+0x30]
    0x84,0xC0,                           // test al,al
    0x8B,0x03,                           // mov  eax,[ebx]
    0x8B,0xCB,                           // mov  ecx,ebx
    0x74,0x05,                           // je   0x006E9253
    0xFF,0x50,0x1C,                      // call [eax+0x1C]
    0xEB,0x05,                           // jmp  0x006E9258
    0x6A,0x01,                           // push 1
    0xFF,0x50,0x18,                      // call [eax+0x18]
};

// 11 bytes right after the stop logic (0x006E9258): unchanged, signature context only.
const uint8_t TAIL[] = {
    0x8B,0x44,0x24,0x28,                 // mov  eax,[esp+0x28]
    0x40,                                // inc  eax
    0x89,0x44,0x24,0x28,                 // mov  [esp+0x28],eax
    0x3B,0xC7,                           // cmp  eax,edi
};

static_assert(sizeof(ORIGINAL) == 44 && sizeof(PATCHED) == 44, "the stop logic is exactly 44 bytes");

const uint32_t EXPECTED_RVA = 0x2E9217u; // start of PREFIX in the analyzed build (cross-check only)

bool            g_applied = false;
mp::PatchEngine g_engine;

// ---- paths / logging (own file; mirrors EquipCursorFix's pattern) -----------
std::string ModuleDir() {
    HMODULE self = nullptr;
    GetModuleHandleExA(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCSTR>(&ModuleDir), &self);
    char path[MAX_PATH] = { 0 };
    GetModuleFileNameA(self, path, MAX_PATH);
    char* slash = strrchr(path, '\\');
    if (slash) *(slash + 1) = '\0'; else lstrcpyA(path, ".\\");
    return std::string(path);
}
std::string IniPath() { return ModuleDir() + "mctde-link.ini"; }
std::string LogPath() { return ModuleDir() + "WarpSoundFix.log"; }

void LogSink(const std::string& msg) {
    const std::string line = "[WarpSoundFix] " + msg;
    static const std::string path = LogPath();
    HANDLE f = CreateFileA(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        const std::string out = line + "\r\n";
        DWORD wrote = 0;
        WriteFile(f, out.data(), (DWORD)out.size(), &wrote, nullptr);
        CloseHandle(f);
    }
    McTDE_NetOverlay_Log(line.c_str());
    OutputDebugStringA((line + "\n").c_str());
}

// Route mp::Log (used by the PatchEngine too) to our file for the duration of this module's
// work. The patch modules gated before us run to completion first, so taking the sink here
// is safe.
void EnsureLogSink() {
    static bool once = false;
    if (!once) { DeleteFileA(LogPath().c_str()); once = true; }
    mp::SetLogSink(&LogSink);
}

// ---- the main module's .text ------------------------------------------------
bool TextRange(uintptr_t* begin, uintptr_t* end) {
    *begin = *end = 0;
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    if (!base) { mp::Log("scan: GetModuleHandle(NULL) returned null."); return false; }

    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) { mp::Log("scan: bad DOS header."); return false; }
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) { mp::Log("scan: bad NT header."); return false; }

    auto sec = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (memcmp(sec->Name, ".text", 5) == 0) {
            *begin = base + sec->VirtualAddress;
            *end   = *begin + sec->Misc.VirtualSize;
            return true;
        }
    }
    mp::Log("scan: .text not found.");
    return false;
}

// Bounded AoB scan. Returns the number of matches for `sig` (-1 if the image could not be
// read); writes the first match address to *out.
int ScanText(const std::vector<uint8_t>& sig, uintptr_t* out) {
    *out = 0;
    uintptr_t scanBegin = 0, scanEnd = 0;
    if (!TextRange(&scanBegin, &scanEnd)) return -1;

    int count = 0;
    for (uintptr_t p = scanBegin; p + sig.size() <= scanEnd; ++p) {
        const uint8_t* q = reinterpret_cast<const uint8_t*>(p);
        if (q[0] != sig[0]) continue; // cheap reject
        if (memcmp(q, sig.data(), sig.size()) == 0) {
            if (count == 0) *out = p;
            ++count;
        }
    }
    return count;
}

// PREFIX + body (+ TAIL when asked): the scan signature, and without TAIL the staged patch.
std::vector<uint8_t> Join(const uint8_t* body, bool withTail) {
    std::vector<uint8_t> v(PREFIX, PREFIX + sizeof(PREFIX));
    v.insert(v.end(), body, body + sizeof(ORIGINAL));
    if (withTail) v.insert(v.end(), TAIL, TAIL + sizeof(TAIL));
    return v;
}

// Neither signature is in the image. Say what IS at the address the analyzed build has the
// 44 bytes at, so a report from a player shows what they are running.
void LogUnknownSite() {
    uintptr_t textBegin = 0, textEnd = 0;
    if (!TextRange(&textBegin, &textEnd)) return;
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    const uintptr_t site = base + EXPECTED_RVA + sizeof(PREFIX);
    if (site < textBegin || site + sizeof(ORIGINAL) > textEnd) {
        mp::Log("the analyzed build's address is outside this exe's .text.");
        return;
    }
    const uint8_t* q = reinterpret_cast<const uint8_t*>(site);
    std::string hex;
    char b[16];
    for (size_t i = 0; i < sizeof(ORIGINAL); ++i) { sprintf_s(b, sizeof(b), "%02X ", q[i]); hex += b; }
    hex.pop_back();
    sprintf_s(b, sizeof(b), "%08X", (unsigned)site);
    mp::Log("bytes where the analyzed build has the stop logic (0x" + std::string(b) + "): [" + hex + "]");
}

bool g_enabled = true, g_verifyOnly = false, g_started = false;

} // namespace

void WarpSoundFix_Start() {
    if (g_started) return;       // idempotent
    g_started = true;
    EnsureLogSink();

    const std::string ini = IniPath();
    g_enabled    = GetPrivateProfileIntA("WarpSoundFix", "Enabled",    1, ini.c_str()) != 0;
    g_verifyOnly = GetPrivateProfileIntA("WarpSoundFix", "VerifyOnly", 0, ini.c_str()) != 0;

    mp::Log("----------------------------------------");
    mp::Log("Start: Enabled=" + std::to_string(g_enabled ? 1 : 0)
            + " VerifyOnly=" + std::to_string(g_verifyOnly ? 1 : 0));

    if (!g_enabled) { mp::Log("Disabled this run; leaving the sound manager untouched."); return; }

    uintptr_t site = 0;
    const int matches = ScanText(Join(ORIGINAL, true), &site);
    if (matches == 0) {
        uintptr_t fixedSite = 0;
        if (ScanText(Join(PATCHED, true), &fixedSite) == 1) {
            char b[112];
            sprintf_s(b, sizeof(b), "site @ 0x%08X already carries the fix (patched exe or another DLL);"
                                    " nothing to do.", (unsigned)(fixedSite + sizeof(PREFIX)));
            mp::Log(b);
        } else {
            mp::Log("signature not found; leaving the exe alone (wrong/packed exe, unsupported"
                    " build, or a different patch at this site?).");
            LogUnknownSite();
        }
        return;
    }
    if (matches != 1) {
        mp::Log("signature " + std::string(matches < 0 ? "scan failed" : "ambiguous") + " (matches="
                + std::to_string(matches) + "); skipping to stay safe.");
        return;
    }

    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    const uint32_t  rva  = (uint32_t)(site - base);
    char b[112];
    sprintf_s(b, sizeof(b), "warp sound stop: site @ 0x%08X (rva 0x%X, expected 0x%X)%s",
              (unsigned)site, rva, EXPECTED_RVA,
              (rva == EXPECTED_RVA) ? "" : "  [rva differs -- AoB authoritative]");
    mp::Log(b);

    // Stage PREFIX + PATCHED at the start of PREFIX. The 21 PREFIX bytes are rewritten with
    // themselves; they exist so Verify() confirms real, invariant opcode bytes at the site.
    g_engine.Stage(site, Join(PATCHED, false), sizeof(PREFIX),
                   "cutscene warp: do not stop sounds whose event name starts with \"s1\"");

    const int mism = g_engine.Verify();

    if (g_verifyOnly) {
        mp::Log("VerifyOnly mode: not writing. Set [WarpSoundFix] VerifyOnly=0 to apply.");
        return;
    }
    if (mism != 0) {
        mp::Log("Refusing to apply: " + std::to_string(mism) + " mismatch(es).");
        return;
    }
    if (g_engine.Commit()) {
        g_applied = true;
        mp::Log("Applied: a cutscene warp no longer stops the mod's own (s1...) sounds.");
    } else {
        mp::Log("Apply failed; engine rolled back.");
    }
}

void WarpSoundFix_Restore() {
    if (!g_applied) return;       // idempotent: nothing committed
    EnsureLogSink();
    g_engine.RestoreAll();
    g_applied = false;
}
