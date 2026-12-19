/*
    EquipCursorFix  -  mctde-Link (built into d3d9.dll)

    Makes the equipment menu reopen an EMPTY slot's item list on the remembered row instead
    of the bottom row. Reversible; on by default via [EquipCursorFix] Enabled=1.

    ---- How it was found (static RE of the PTDE DARKSOULS.exe, image base 0x00400000) ----
    The item list is FrpgMenuDlgEquipList (vtable 0x011B995C), a FrpgMenuDlgListbox with
        [this+0xF4]  visible rows          [this+0x100] cursor row inside the window
        [this+0x104] total rows            [this+0x108] scroll top (first visible item)
    Its list-open routine (VA 0x00CA1C40, called from 0x00CA1F30) builds the item list for
    the slot and picks the starting cursor:
      * slot has something equipped -> find that item in the list and select it;
      * slot is EMPTY (or the item is not in the list) -> fall back to a per-slot
        "last position" table at 0x012DEB60 (20 dwords, -1 = none). The equip handler
        stores (scrollTop << 16) | cursorRow there each time you pick an item for that slot
        (0x00CA39A3).

    The fallback is where it goes wrong:

        00CA1E2C  8B C8                 mov  ecx, eax
        00CA1E2E  C1 F9 10              sar  ecx, 0x10          ; ecx = remembered scrollTop
        00CA1E31  25 FF FF 00 00        and  eax, 0xFFFF        ; eax = remembered cursorRow
        00CA1E36  89 8B 08 01 00 00     mov  [ebx+0x108], ecx
        00CA1E3C  89 83 00 01 00 00     mov  [ebx+0x100], eax
        00CA1E42  85 C9                 test ecx, ecx
        00CA1E44  7E 29                 jle  0x00CA1E6F
        00CA1E46  8B BB F4 00 00 00     mov  edi, [ebx+0xF4]    ; edi = visible rows
        00CA1E4C  8D 04 39              lea  eax, [ecx+edi]
        00CA1E4F  3B C6                 cmp  eax, esi           ; esi = item count N
        00CA1E51  7C 1C                 jl   0x00CA1E6F         ; skips only if scrollTop+rows < N
        00CA1E53  2B C6                 sub  eax, esi
        00CA1E55  2B C8                 sub  ecx, eax           ; N - rows
        00CA1E57  BA 00 00 00 00        mov  edx, 0
        00CA1E5C  0F 98 C2              sets dl
        00CA1E5F  4A                    dec  edx
        00CA1E60  23 D1                 and  edx, ecx           ; max(N - rows, 0)
        00CA1E62  89 93 08 01 00 00     mov  [ebx+0x108], edx
        00CA1E68  4F                    dec  edi
        00CA1E69  89 BB 00 01 00 00     mov  [ebx+0x100], edi   ; cursorRow = rows - 1  (!)

    The window "touches the end of the list" (scrollTop + rows >= N) for EVERY position on
    the last page, so any remembered row there is replaced by the bottom row. Items that are
    dropped and picked back up are re-added at the end of the list, which is why this shows up
    once a long weapon list has been arranged by hand.

    ---- The fix -----------------------------------------------------------------------
    Replace 0x00CA1E42..0x00CA1E68 (39 bytes; eax=cursorRow ecx=scrollTop esi=N ebx=this) with

        maxScroll = max(N - rows, 0)
        if (scrollTop > maxScroll) { cursorRow += scrollTop - maxScroll; scrollTop = maxScroll; }
        cursorRow = min(cursorRow, min(rows, N) - 1)

    A remembered position that is still valid is left exactly as stored. If the list got
    shorter since, the same absolute item stays highlighted where possible. The instruction at
    0x00CA1E69 is kept untouched: the "equipped item found" path jumps to it too.

    Checked outside the game by executing the original and the replacement bytes natively
    over ~95k (scrollTop, cursorRow, rows, N) combinations against C models of both, and
    confirmed in game (bottom-page weapon swap between the two left-hand slots).

    ---- Why AoB, not the absolute RVA ------------------------------------------------
    Per mctde-Link house rules the site is located by a signature that is unique in the image
    (verified: exactly one match), so the patch survives relocation and minor build drift. The
    expected RVA is logged as a sanity cross-check only.
*/
#include <windows.h>
#include <string>
#include <vector>
#include <cstdio>

#include "EquipCursorFix.h"
#include "PatchEngine.h"

// mctde-Link's shared logger (writes to the overlay log when [Settings] EnableLogging=1).
extern "C" void McTDE_NetOverlay_Log(const char* text);

namespace {

// 22 invariant bytes immediately before the clamp (0x00CA1E2C..0x00CA1E41). They are staged
// together with the replacement so PatchEngine::Verify() has real opcode bytes to confirm.
const uint8_t PREFIX[] = {
    0x8B,0xC8,                           // mov ecx,eax
    0xC1,0xF9,0x10,                      // sar ecx,0x10
    0x25,0xFF,0xFF,0x00,0x00,            // and eax,0xFFFF
    0x89,0x8B,0x08,0x01,0x00,0x00,       // mov [ebx+0x108],ecx
    0x89,0x83,0x00,0x01,0x00,0x00,       // mov [ebx+0x100],eax
};

// The original 39-byte clamp at 0x00CA1E42.
const uint8_t ORIGINAL[] = {
    0x85,0xC9,                           // test ecx,ecx
    0x7E,0x29,                           // jle  0x00CA1E6F
    0x8B,0xBB,0xF4,0x00,0x00,0x00,       // mov  edi,[ebx+0xF4]
    0x8D,0x04,0x39,                      // lea  eax,[ecx+edi]
    0x3B,0xC6,                           // cmp  eax,esi
    0x7C,0x1C,                           // jl   0x00CA1E6F
    0x2B,0xC6,                           // sub  eax,esi
    0x2B,0xC8,                           // sub  ecx,eax
    0xBA,0x00,0x00,0x00,0x00,            // mov  edx,0
    0x0F,0x98,0xC2,                      // sets dl
    0x4A,                                // dec  edx
    0x23,0xD1,                           // and  edx,ecx
    0x89,0x93,0x08,0x01,0x00,0x00,       // mov  [ebx+0x108],edx
    0x4F,                                // dec  edi
};

// The replacement 39 bytes.
const uint8_t PATCHED[] = {
    0x8B,0xBB,0xF4,0x00,0x00,0x00,       // mov  edi,[ebx+0xF4]   ; rows
    0x8B,0xD6,                           // mov  edx,esi          ; N
    0x2B,0xD7,                           // sub  edx,edi          ; N - rows
    0x79,0x04,                           // jns  +4
    0x03,0xFA,                           // add  edi,edx          ; list shorter than a page: rows = N
    0x33,0xD2,                           // xor  edx,edx          ; maxScroll = 0
    0x2B,0xCA,                           // sub  ecx,edx          ; shift = scrollTop - maxScroll
    0x7E,0x08,                           // jle  +8               ; window still fits: keep scrollTop
    0x03,0xC1,                           // add  eax,ecx          ; cursorRow += shift
    0x89,0x93,0x08,0x01,0x00,0x00,       // mov  [ebx+0x108],edx  ; scrollTop = maxScroll
    0x4F,                                // dec  edi              ; last valid row
    0x3B,0xC7,                           // cmp  eax,edi
    0x7D,0x06,                           // jge  +6               ; past the end: use last valid row
    0x8B,0xF8,                           // mov  edi,eax          ; else keep cursorRow
    0x90,0x90,0x90,0x90,                 // nop padding up to 0x00CA1E69
};

// 6 bytes right after the clamp (0x00CA1E69): unchanged, signature context only.
const uint8_t TAIL[] = { 0x89,0xBB,0x00,0x01,0x00,0x00 };   // mov [ebx+0x100],edi

static_assert(sizeof(ORIGINAL) == 39 && sizeof(PATCHED) == 39, "the clamp is exactly 39 bytes");

const uint32_t EXPECTED_RVA = 0x8A1E2Cu; // start of PREFIX in the analyzed build (cross-check only)

bool            g_applied = false;
mp::PatchEngine g_engine;

// ---- paths / logging (own file; mirrors HideSoulCounter's pattern) ----------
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
std::string LogPath() { return ModuleDir() + "EquipCursorFix.log"; }

void LogSink(const std::string& msg) {
    const std::string line = "[EquipCursorFix] " + msg;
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
// work. PhantomUnleashed and HideSoulCounter run to completion before us, so taking the sink
// here is safe.
void EnsureLogSink() {
    static bool once = false;
    if (!once) { DeleteFileA(LogPath().c_str()); once = true; }
    mp::SetLogSink(&LogSink);
}

// ---- bounded AoB scan over the main module's .text -------------------------
// Returns the number of matches for `sig`; writes the first match address to *out.
int ScanText(const std::vector<uint8_t>& sig, uintptr_t* out) {
    *out = 0;
    const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    if (!base) { mp::Log("scan: GetModuleHandle(NULL) returned null."); return -1; }

    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) { mp::Log("scan: bad DOS header."); return -1; }
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) { mp::Log("scan: bad NT header."); return -1; }

    uintptr_t scanBegin = 0, scanEnd = 0;
    auto sec = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (memcmp(sec->Name, ".text", 5) == 0) {
            scanBegin = base + sec->VirtualAddress;
            scanEnd   = scanBegin + sec->Misc.VirtualSize;
            break;
        }
    }
    if (!scanBegin) { mp::Log("scan: .text not found."); return -1; }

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

bool g_enabled = true, g_verifyOnly = false, g_started = false;

} // namespace

void EquipCursorFix_Start() {
    if (g_started) return;       // idempotent
    g_started = true;
    EnsureLogSink();

    const std::string ini = IniPath();
    g_enabled    = GetPrivateProfileIntA("EquipCursorFix", "Enabled",    1, ini.c_str()) != 0;
    g_verifyOnly = GetPrivateProfileIntA("EquipCursorFix", "VerifyOnly", 0, ini.c_str()) != 0;

    mp::Log("----------------------------------------");
    mp::Log("Start: Enabled=" + std::to_string(g_enabled ? 1 : 0)
            + " VerifyOnly=" + std::to_string(g_verifyOnly ? 1 : 0));

    if (!g_enabled) { mp::Log("Disabled this run; leaving the equipment menu untouched."); return; }

    uintptr_t site = 0;
    const int matches = ScanText(Join(ORIGINAL, true), &site);
    if (matches == 0) {
        uintptr_t fixedSite = 0;
        if (ScanText(Join(PATCHED, true), &fixedSite) == 1) {
            char b[96];
            sprintf_s(b, sizeof(b), "site @ 0x%08X already carries the fix (patched exe or another DLL);"
                                    " nothing to do.", (unsigned)fixedSite);
            mp::Log(b);
        } else {
            mp::Log("signature not found; nothing to do (wrong/packed exe or unsupported build?).");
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
    sprintf_s(b, sizeof(b), "list-open clamp: site @ 0x%08X (rva 0x%X, expected 0x%X)%s",
              (unsigned)site, rva, EXPECTED_RVA,
              (rva == EXPECTED_RVA) ? "" : "  [rva differs -- AoB authoritative]");
    mp::Log(b);

    // Stage PREFIX + PATCHED at the start of PREFIX. The 22 PREFIX bytes are rewritten with
    // themselves; they exist so Verify() confirms real, invariant opcode bytes at the site.
    g_engine.Stage(site, Join(PATCHED, false), sizeof(PREFIX),
                   "equip list: keep the remembered row instead of forcing the bottom row");

    const int mism = g_engine.Verify();

    if (g_verifyOnly) {
        mp::Log("VerifyOnly mode: not writing. Set [EquipCursorFix] VerifyOnly=0 to apply.");
        return;
    }
    if (mism != 0) {
        mp::Log("Refusing to apply: " + std::to_string(mism) + " mismatch(es).");
        return;
    }
    if (g_engine.Commit()) {
        g_applied = true;
        mp::Log("Applied: an empty slot's item list now reopens on the remembered row.");
    } else {
        mp::Log("Apply failed; engine rolled back.");
    }
}

void EquipCursorFix_Restore() {
    if (!g_applied) return;       // idempotent: nothing committed
    EnsureLogSink();
    g_engine.RestoreAll();
    g_applied = false;
}
