#include "pch.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <d3d9.h>
#include <xinput.h>
#include "D3DOverlay.h"
#include "PhantomUnleashed.h"
#include "HideSoulCounter.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>
#include <ctype.h>
#include "DSFont.h"

#pragma comment(lib, "ws2_32.lib")

// MCTDE NetOverlay v80 narrow centered gutter
// Strategy:
//   1. WORLD actor rows are authoritative. If a player body/slot is not live in WorldChrBase, it is not displayed.
//   2. Steam P2P packets are used only to learn SteamID -> playerNo from the live packet stream.
//   3. Steam node/connection tables are used only to attach name + ping to that SteamID.
// This intentionally keeps WORLD rows authoritative, shows cached connection-table ping with name fallback plus short-lived ping cache, polls HP at 60 Hz from Ashley/PTDE ChrIns offsets, and lingers the 1HP marker, maps the local Steam node to the local player number, reads names from playerParam, distinguishes red summons from invaders when the world row exposes the marker, and uses Ashley PlayerParam InvadeType as the primary entry-route classifier, using Vow_Type only as a bounded fallback for Warrior of Sunlight white summons and blue-route disambiguation, and commits a name/role text style as soon as a confident entry-route style is observed, treats InvadeType=NormalWhite as the authoritative white-summon route even when the phantom visible bucket looks blue, then keeps that style by playerNo/SteamID/displayed-name only while that phantom row remains visible; committed phantom styles are cleared immediately when the phantom drops/loading starts; true-ping rows no longer show a (T) suffix, cached fallback rows can show (C), the local row shows \[T]/ instead of ---MS, and the ping/local marker is centered in a narrower HP/name gutter while the name starts at a stable, separated x-position.

static const char* LOG_FILE_NAME = "MCTDE_NetOverlay";
static const char* INI_FILE_NAME = "mctde-link.ini";

static const COLORREF OVERLAY_TRANSPARENT_KEY = RGB(255, 0, 255);

static char g_logPath[MAX_PATH];
static char g_iniPath[MAX_PATH];
static bool g_loggingEnabled = false;

// ---- DSFont (the game's exact DS bitmap UI font). Off unless [Overlay] UseDsFont=1. ----
// When on, the D3D overlay rasterizes its text with DSFont (Unicode Steam names, game-authentic
// glyphs) instead of GDI/Tahoma. The GDI path stays intact as the fallback.
static const int DS_UI_REF_H = 768;   // DS1 UI virtual height; overlay DS font = render/this scale
static int  g_dsFontPercent = 100;    // [Overlay] DsFontPercent -- fine-tune DS font size vs in-game
static int  g_hpBarScalePct = 100;    // [Overlay] HpBarScale -- fine-tune HP gauge size vs in-game (100 = 1:1)
static int  g_dsFontSmooth = 1;       // [Overlay] DsFontSmooth -- 1 = bilinear (game-like), 0 = point
static bool g_useDsFont = false;      // config toggle
static bool g_dsFontTried = false;    // one-shot load attempt
static int  g_dsCurPx = 16;           // pixel height of the current draw/measure context
static uint32_t* g_rtBits = nullptr;  // BGRA (0xAARRGGBB) render target during D3D rasterize
static int g_rtW = 0, g_rtH = 0, g_rtStride = 0;
static bool g_rtActive = false;       // true only while the DS D3D bitmap is the live target
static inline bool DsDraw() { return g_useDsFont && g_rtActive && DSFont_Ready(); }
// Width measurement: DS font when enabled, else GDI. px = target pixel height.
static void MeasA(HDC hdc, const char* s, int len, int px, SIZE* out) {
    if (g_useDsFont && DSFont_Ready()) { out->cx = DSFont_MeasureUTF8(s, len, px); out->cy = px; }
    else { ZeroMemory(out, sizeof(*out)); GetTextExtentPoint32A(hdc, s, len, out); }
}
// DS text is deferred during the row loop and replayed after the color-key pass, so GDI graphics
// (HP bars, boxes) still get keyed to opaque and glyphs composite over the finished buffer.
struct DsTextCmd { int x, y, px, rad; COLORREF fill, outline; std::string text; };
static std::vector<DsTextCmd> g_dsCmds;
// In DS ("Classic Font") mode only the steam name keeps its outline; all other text draws
// borderless. Set true only around the name draw.
static bool g_dsNameCtx = false;

// --- Covenant/role icons (Classic Font mode): mctde_dsicons.bin, blitted left of phantom names. ---
static std::vector<uint8_t> g_iconBlob;
static int g_iconSz = 0, g_iconCount = 0;
static std::vector<size_t> g_iconOff;     // byte offset of each icon's RGBA (R,G,B,A) in the blob
static bool g_iconsReady = false;
struct DsIconCmd { int idx, x, y, size, w = 0; };   // w = 0: square (size x size), else w x size
static std::vector<DsIconCmd> g_dsIconCmds;   // deferred like text, composited after the color-key pass
// Icon indices past the 8 covenant icons (0-7): host role + own-row marker.
static const int ICON_HOST_HUMAN   = 8;   // Twin Humanities / Split Humanity -> human host
static const int ICON_HOST_HOLLOW  = 9;   // Humanity                         -> hollow host
static const int ICON_LOCAL_MARKER = 10;  // white circlet ring               -> own row marker
// The game's own Xbox 360 shoulder/trigger labels (menu Menu11 "LB<" ">RB" "LT<" ">RT" tab hints,
// arrows cropped off), baked at native size (non-square). Present in caches from launcher 0.6.0+;
// older caches stop at index 10, so callers check g_iconCount and fall back to text.
static const int ICON_BTN_LB = 11, ICON_BTN_RB = 12, ICON_BTN_LT = 13, ICON_BTN_RT = 14;
static std::vector<int> g_iconW, g_iconH;   // per-icon pixel size (square covenant icons, wider button labels)

static void LoadIcons(const std::wstring& path){
    if(g_iconsReady) return;
    HANDLE h=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(h==INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER sz; if(!GetFileSizeEx(h,&sz)||sz.QuadPart<20||sz.QuadPart>16*1024*1024){CloseHandle(h);return;}
    g_iconBlob.resize((size_t)sz.QuadPart); DWORD rd=0; size_t done=0; bool ok=true;
    while(done<g_iconBlob.size()){ if(!ReadFile(h,g_iconBlob.data()+done,(DWORD)(g_iconBlob.size()-done),&rd,nullptr)||rd==0){ok=false;break;} done+=rd; }
    CloseHandle(h);
    if(!ok || memcmp(g_iconBlob.data(),"MCTDEICO",8)!=0){ g_iconBlob.clear(); return; }
    g_iconSz    = g_iconBlob[16] | (g_iconBlob[17]<<8);
    g_iconCount = g_iconBlob[18] | (g_iconBlob[19]<<8);
    size_t p=20; g_iconOff.clear(); g_iconW.clear(); g_iconH.clear();
    for(int i=0;i<g_iconCount;++i){
        if(p+4>g_iconBlob.size()){ g_iconOff.clear(); return; }
        int w=g_iconBlob[p]|(g_iconBlob[p+1]<<8), hh=g_iconBlob[p+2]|(g_iconBlob[p+3]<<8);
        g_iconOff.push_back(p+4); g_iconW.push_back(w); g_iconH.push_back(hh); p += 4 + (size_t)w*hh*4;
        if(p>g_iconBlob.size()){ g_iconOff.clear(); return; }
    }
    g_iconsReady = (g_iconCount>0 && g_iconSz>0);
}

// Width an icon gets when drawn at height h, keeping its aspect (square icons -> h).
static int IconWidthAt(int idx, int h){
    if(!g_iconsReady || idx<0 || idx>=g_iconCount || idx>=(int)g_iconW.size() || g_iconH[idx]<=0) return h;
    return (g_iconW[idx]*h + g_iconH[idx]/2) / g_iconH[idx];
}
// Blit icon idx scaled to dw x dh at (x,y) into the BGRA render target (straight-alpha src-over).
static void BlitIconRT(int idx, int x, int y, int dw, int dh){
    if(!g_iconsReady || idx<0 || idx>=g_iconCount || dw<=0 || dh<=0 || !g_rtBits) return;
    const uint8_t* ic = &g_iconBlob[g_iconOff[idx]];
    const int SW = (idx<(int)g_iconW.size()) ? g_iconW[idx] : g_iconSz;
    const int SH = (idx<(int)g_iconH.size()) ? g_iconH[idx] : g_iconSz;
    for(int dy=0;dy<dh;++dy) for(int dx=0;dx<dw;++dx){
        float sx=(dx+0.5f)*SW/dw-0.5f, sy=(dy+0.5f)*SH/dh-0.5f;
        int x0=(sx>=0)?(int)sx:(int)sx-1, y0=(sy>=0)?(int)sy:(int)sy-1;
        float fx=sx-x0, fy=sy-y0;
        auto smp=[&](int xx,int yy,int c)->float{ if(xx<0)xx=0; if(yy<0)yy=0; if(xx>=SW)xx=SW-1; if(yy>=SH)yy=SH-1; return (float)ic[(yy*SW+xx)*4+c]; };
        float rr[4]; for(int c=0;c<4;++c){ float t=smp(x0,y0,c)*(1-fx)+smp(x0+1,y0,c)*fx, b=smp(x0,y0+1,c)*(1-fx)+smp(x0+1,y0+1,c)*fx; rr[c]=t*(1-fy)+b*fy; }
        float al=rr[3]/255.0f; if(al<=0.003f) continue;
        int X=x+dx, Y=y+dy; if(X<0||Y<0||X>=g_rtW||Y>=g_rtH) continue;
        uint32_t* dpx=&g_rtBits[(size_t)Y*g_rtStride+X];
        int dr=(*dpx>>16)&255,dg=(*dpx>>8)&255,db=*dpx&255,da=(*dpx>>24)&255;
        float dA=da/255.0f, oA=al+dA*(1-al); int nr,ng,nb,na;
        if(oA<=0.001f){nr=ng=nb=na=0;} else {
            nr=(int)((rr[0]*al+dr*dA*(1-al))/oA+0.5f); ng=(int)((rr[1]*al+dg*dA*(1-al))/oA+0.5f);
            nb=(int)((rr[2]*al+db*dA*(1-al))/oA+0.5f); na=(int)(oA*255+0.5f); }
        *dpx=((uint32_t)na<<24)|((uint32_t)nr<<16)|((uint32_t)ng<<8)|(uint32_t)nb;
    }
}
// --- HP gauge frame (mctde_dsgauge.bin): the game's own segmented ruler, blitted over the red fill
// so the overlay HP bar matches the in-game gauge. A 52x18 middle tile (divider + 4 ticks + top/bottom
// bars) tiles horizontally at native scale (no smear); an 8x18 slice caps the right end. Both carry
// real per-pixel alpha, so -- like text and icons -- they are deferred and composited AFTER the
// color-key pass rather than GDI-drawn into the keyed buffer. ---
static std::vector<uint8_t> g_gaugeBlob;
static int g_gaugeTileW=0, g_gaugeTileH=0, g_gaugeCapW=0, g_gaugeCapH=0;
static const uint8_t *g_gaugeTile=nullptr, *g_gaugeCap=nullptr;   // into g_gaugeBlob (stable after load)
static bool g_gaugeReady=false;
// UI scale for the gauge: the DS HUD is authored for a 768px-tall virtual screen and scaled by the
// render resolution, so the gauge blits at g_gaugeTile* dims x this factor to sit 1:1 with the in-game
// HP bar. Set per-frame in the D3D path; 1.0 for the GDI-window fallback. g_gaugeScalePct is an ini
// override (100 = exact HUD match).
static float g_gaugeScale = 1.0f;
struct DsGaugeCmd { const uint8_t* src; int sw, sh, dx, dy, dw, dh; };
static std::vector<DsGaugeCmd> g_dsGaugeCmds;   // deferred; flushed before icons/text in the post-key pass

static void LoadGauge(const std::wstring& path){
    if(g_gaugeReady) return;
    HANDLE h=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(h==INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER sz; if(!GetFileSizeEx(h,&sz)||sz.QuadPart<24||sz.QuadPart>4*1024*1024){CloseHandle(h);return;}
    g_gaugeBlob.resize((size_t)sz.QuadPart); DWORD rd=0; size_t done=0; bool ok=true;
    while(done<g_gaugeBlob.size()){ if(!ReadFile(h,g_gaugeBlob.data()+done,(DWORD)(g_gaugeBlob.size()-done),&rd,nullptr)||rd==0){ok=false;break;} done+=rd; }
    CloseHandle(h);
    if(!ok || memcmp(g_gaugeBlob.data(),"MCTDEGAU",8)!=0){ g_gaugeBlob.clear(); return; }
    g_gaugeTileW=g_gaugeBlob[16]|(g_gaugeBlob[17]<<8); g_gaugeTileH=g_gaugeBlob[18]|(g_gaugeBlob[19]<<8);
    g_gaugeCapW =g_gaugeBlob[20]|(g_gaugeBlob[21]<<8); g_gaugeCapH =g_gaugeBlob[22]|(g_gaugeBlob[23]<<8);
    size_t tileBytes=(size_t)g_gaugeTileW*g_gaugeTileH*4, capBytes=(size_t)g_gaugeCapW*g_gaugeCapH*4;
    if(g_gaugeTileW<=0||g_gaugeTileH<=0||g_gaugeCapW<=0||g_gaugeCapH<=0
       || 24+tileBytes+capBytes>g_gaugeBlob.size()){ g_gaugeBlob.clear(); return; }
    g_gaugeTile=&g_gaugeBlob[24]; g_gaugeCap=&g_gaugeBlob[24+tileBytes];
    g_gaugeReady=true;
}

// Straight-alpha src-over of an RGBA slice into the BGRA target, 2D bilinear-scaled from the source
// (sw x sh) into the destination rect (dw x dh). The gauge is scaled to match the in-game HUD size,
// so both axes scale here (upscaling from the small atlas tile stays soft/clean).
static void BlitGaugeRT(const uint8_t* src, int sw, int sh, int dx, int dy, int dw, int dh){
    if(!src || !g_rtBits || sw<=0 || sh<=0 || dw<=0 || dh<=0) return;
    for(int j=0;j<dh;++j){
        float sy=(dh>1)?((j+0.5f)*sh/dh-0.5f):0.0f;
        int y0=(sy>=0)?(int)sy:(int)sy-1; float fy=sy-y0; int y1=y0+1;
        if(y0<0)y0=0; if(y0>=sh)y0=sh-1; if(y1<0)y1=0; if(y1>=sh)y1=sh-1;
        int Y=dy+j; if(Y<0||Y>=g_rtH) continue;
        for(int i=0;i<dw;++i){
            float sx=(dw>1)?((i+0.5f)*sw/dw-0.5f):0.0f;
            int x0=(sx>=0)?(int)sx:(int)sx-1; float fx=sx-x0; int x1=x0+1;
            if(x0<0)x0=0; if(x0>=sw)x0=sw-1; if(x1<0)x1=0; if(x1>=sw)x1=sw-1;
            const uint8_t* p00=&src[((size_t)y0*sw+x0)*4]; const uint8_t* p10=&src[((size_t)y0*sw+x1)*4];
            const uint8_t* p01=&src[((size_t)y1*sw+x0)*4]; const uint8_t* p11=&src[((size_t)y1*sw+x1)*4];
            float rr[4]; for(int c=0;c<4;++c){ float t=p00[c]*(1-fx)+p10[c]*fx, b=p01[c]*(1-fx)+p11[c]*fx; rr[c]=t*(1-fy)+b*fy; }
            float al=rr[3]/255.0f; if(al<=0.003f) continue;
            int X=dx+i; if(X<0||X>=g_rtW) continue;
            uint32_t* dpx=&g_rtBits[(size_t)Y*g_rtStride+X];
            int dr=(*dpx>>16)&255,dg=(*dpx>>8)&255,db=*dpx&255,da=(*dpx>>24)&255;
            float dA=da/255.0f, oA=al+dA*(1-al); int nr,ng,nb,na;
            if(oA<=0.001f){nr=ng=nb=na=0;} else {
                nr=(int)((rr[0]*al+dr*dA*(1-al))/oA+0.5f); ng=(int)((rr[1]*al+dg*dA*(1-al))/oA+0.5f);
                nb=(int)((rr[2]*al+db*dA*(1-al))/oA+0.5f); na=(int)(oA*255+0.5f); }
            *dpx=((uint32_t)na<<24)|((uint32_t)nr<<16)|((uint32_t)ng<<8)|(uint32_t)nb;
        }
    }
}
// Gauge dimensions at the current UI scale (g_gaugeScale). The bar is a fixed TWO-segment gauge:
// two tiles + a right divider cap, so these define the reserved HP-field width.
static int GaugeSegWpx() { return (int)(g_gaugeTileW * g_gaugeScale + 0.5f); }
static int GaugeCapWpx() { return (int)(g_gaugeCapW * g_gaugeScale + 0.5f); }
static int GaugeHpx()    { return (int)(g_gaugeTileH * g_gaugeScale + 0.5f); }
static int GaugeBarWpx() { return g_gaugeReady ? (2 * GaugeSegWpx() + GaugeCapWpx()) : 0; }

static void DsPush(int x, int y, const char* text, int len, COLORREF fill, COLORREF outline, int rad) {
    DsTextCmd c; c.x = x; c.y = y; c.px = g_dsCurPx; c.rad = rad; c.fill = fill; c.outline = outline;
    c.text.assign(text, (size_t)(len > 0 ? len : 0));
    g_dsCmds.push_back(std::move(c));
}

static void SafeLstrcpynA(char* dst, const char* src, int count)
{
    LPSTR ret = lstrcpynA(dst, src ? src : "", count);
    UNREFERENCED_PARAMETER(ret);
}

// RVAs from DARKSOULS.exe base.
static const uintptr_t OFF_STEAM_NODE_LIST = 0xF62DCC;
static const uintptr_t OFF_STEAM_NODE_COUNT = 0xF62DD0;
static const uintptr_t OFF_SESSION_MANAGER = 0xF62CC0;

static const uintptr_t OFF_SESSION_P2P_SYSTEM = 0x64;
static const uintptr_t OFF_P2P_CONNECTION_LIST = 0x54;
static const uintptr_t OFF_LISTNODE_CONNECTION = 0x08;

static const uintptr_t OFF_CONNECTION_STATUS = 0x08;
static const uintptr_t OFF_CONNECTION_CID = 0x10;
static const uintptr_t OFF_CONNECTION_STEAMID64 = 0x170;
static const uintptr_t OFF_CONNECTION_PING = 0x178;

// Ashley CT WorldChrBase AOB. The first dword at the match is the static address CE registers as WorldChrBase.
static uintptr_t g_worldChrBaseAddress = 0;
static bool g_triedWorldChrBaseScan = false;

static const uintptr_t OFF_WORLDCHR_SELF = 0x3C;
static const uintptr_t OFF_CHR_MP_ROOT = 0x0C;
// Remote phantom character pointers are a contiguous array off the MP root: slot k
// lives at mpRoot + 0x20*k (stock PTDE exposes slots 1..3). PhantomUnleashed resizes this
// array, so the overlay reads as many slots as are currently live.
static const uintptr_t OFF_MPCHR_FIRST   = 0x20; // slot 1
static const uintptr_t OFF_MPCHR_STRIDE  = 0x20; // bytes per slot
static const uintptr_t OFF_CHR_PLAYER_PARAM = 0x414;
static const uintptr_t OFF_CHR_PHANTOM_DATA = 0x658;
// DS-Gadget exposes these as CharData1 ChrType/TeamType. Ashley table paths read
// the same live actor fields at chr + 0x70 / chr + 0x74. Use them as a live
// visual override so cheat/tool changes show up immediately in the overlay.
static const uintptr_t OFF_CHR_CHR_TYPE = 0x70;
static const uintptr_t OFF_CHR_TEAM_TYPE = 0x74;
static const uintptr_t OFF_PLAYERPARAM_PLAYERNO = 0x08;
// Ashley table: PlayerParam -> VowData -> Vow_Type is playerParam + 0x10B.
// Ashley table: PlayerParam -> InvadeType is playerParam + 0x110.
static const uintptr_t OFF_PLAYERPARAM_CHR_TYPE = 0x9C;
static const uintptr_t OFF_PLAYERPARAM_VOW_TYPE = 0x10B;
static const uintptr_t OFF_PLAYERPARAM_INVADE_TYPE = 0x110;
static const uintptr_t OFF_PLAYERPARAM_NAME_WIDE = 0xA0;
static const uintptr_t OFF_PHANTOM_IS_PHANTOM = 0x90;
static const uintptr_t OFF_PHANTOM_TYPE = 0x91;
// Observed in v19/v20 logs: for red phantoms, byte +0x96 is 3 for red-sign summons and 0 for true invaders.
// If this byte is anything else, keep the label conservative as Red.
static const uintptr_t OFF_PHANTOM_RED_KIND = 0x96;

// Live HP offsets from the PTDE/Ashley-style table path, read directly from the live WorldChr actor.
// Confirmed in the PTDE CE script / Ashley table family:
//   chr + 0x2D4 = current HP
//   chr + 0x2D8 = max HP
// Defaults can be overridden in the INI with DECIMAL values:
//   [HP]
//   Enabled=1
//   PollMs=16
//   CurrentOffset=724  ; 0x2D4
//   MaxOffset=728      ; 0x2D8
//   AutoScan=0
static const int DEFAULT_HP_CURRENT_OFFSET = 0x2D4;
static const int DEFAULT_HP_MAX_OFFSET = 0x2D8;

static const uintptr_t OFF_NODE_STEAM_PLAYER_DATA = 0x0C;
static const uintptr_t OFF_STEAM_PLAYER_ONLINE_ID_DATA = 0x0C;
static const uintptr_t OFF_STEAM_PLAYER_NAME = 0x30;
static const uintptr_t OFF_STEAM_ONLINE_ID_STRING = 0x30;

// Ghidra VA 0072BB40 = SteamSessionLight receive handler.
// Hook point is success path after SteamNetworking()->ReadP2PPacket filled bytesRead and remote SteamID.
// VA 0072BBBA bytes observed: 8B 7C 24 14 83 FF 02
static const uintptr_t OFF_STEAM_P2P_READ_SUCCESS = 0x32BBBA;

// Ghidra VA 00E688E0 = ChrIns/current HP setter. The specific writes below are inside that function.
// These are used only as detectors; the original write still executes through the trampoline.
static const uintptr_t OFF_HP_WRITE_EAX_00E6891D = 0x00A6891D; // mov [ebp+2D4], eax
static const uintptr_t OFF_HP_WRITE_EBX_00E68960 = 0x00A68960; // mov [ebp+2D4], ebx
static const uintptr_t OFF_HP_WRITE_EBX_00E68981 = 0x00A68981; // mov [ebp+2D4], ebx
static const uintptr_t OFF_HP_WRITE_EBX_00E68991 = 0x00A68991; // mov [ebp+2D4], ebx

// Suppress the blocking "<?leaveName?> has returned home" / "sent home" request popups.
// Absolute Ghidra addresses:
//   FUN_00ea1bf0 -> RVA 0x00AA1BF0 = regular leave/returned-home caller
//   FUN_00ea2510 -> RVA 0x00AA2510 = session add/join caller; calls FUN_00d74950 at 00EA26F4
//   FUN_00d74950 -> RVA 0x00974950 = ActionEventInfo/RecallMenuEvent display helper
//   FUN_00d4c190 -> RVA 0x0094C190 = request/gen-dialog popup opener
//
// The "Phantom <?leaveName?> has returned home" path at 00EA2DD0 does NOT call 00D74950.
// It does:
//   MOV EAX, 13Fh            ; leaveName tag
//   CALL 00D10CD0            ; fill <?leaveName?>
//   PUSH 1Eh
//   MOV ECX, 01312EA9h       ; message id 20000425
//   CALL 00D4C190            ; blocking popup
//   ADD ESP, 4
//
// 00D4C190 is not stdcall. It takes msgId in ECX and mode/type on the stack, then returns with plain RET; callers clean the stack.
static const uintptr_t OFF_RETURNED_HOME_POPUP_CALLER_00EA1BF0 = 0x00AA1BF0;
static const uintptr_t OFF_RETURNED_HOME_POPUP_CALLER_00EA2510 = 0x00AA2510;
static const uintptr_t OFF_RECALL_MENU_EVENT_00D74950 = 0x00974950;
static const uintptr_t OFF_REQUEST_POPUP_00D4C190 = 0x0094C190;
static const int RETURNED_HOME_CALLER_SCAN_LEN_00EA1BF0 = 0x100;
static const int RETURNED_HOME_CALLER_SCAN_LEN_00EA2510 = 0x240;

struct PingInfo
{
    int status = 0;
    int cid = 0;
    int ping = -1;
    uintptr_t connection = 0;
};

struct CachedPingInfo
{
    PingInfo ping = {};
    ULONGLONG tick = 0;
};

struct TruePingPeerInfo
{
    bool handshaken = false;
    int rttMs = -1;
    int pingMs = -1;          // displayed ping value after display filtering
    int rawPingMs = -1;       // latest direct RTT/2 sample
    int displayPingMs = -1;   // smoothing accumulator
    int sampleCount = 0;
    int sampleRing[16] = {};  // recent raw ping samples used by floor/best display mode
    int sampleRingIndex = 0;
    int sampleRingCount = 0;
    ULONGLONG lastSeenTick = 0;
    ULONGLONG lastHelloTick = 0;
    ULONGLONG lastPingTick = 0;
    uint32_t lastNonce = 0;
    uint64_t lastPingQpc = 0;
};

#pragma pack(push, 1)
struct MctdePingPacket
{
    uint32_t magic;
    uint16_t version;
    uint16_t kind;
    uint32_t nonce;
    uint64_t senderSteamId;
    uint64_t qpc;
};
#pragma pack(pop)

struct SteamNodeInfo
{
    std::string name;
    std::string steamIdText;
    uint64_t steamId = 0;
    bool isLocal = false;
    bool hasPing = false;
    PingInfo ping = {};
};

struct WorldActorRow
{
    const char* slotName = "";
    int slotIndex = -1;
    bool valid = false;
    uintptr_t chr = 0;
    uintptr_t playerParam = 0;
    uintptr_t phantomData = 0;
    int playerNo = -1;
    int isPhantom = 0;
    int phantomType = -1;
    int redKind = -1;
    int invadeType = -1;
    int vowType = -1;
    int chrType = -1;
    int teamType = -1;
    int playerParamChrType = -1;
    bool hasHp = false;
    int hp = -1;
    int hpMax = -1;
    int hpCurrentOffset = -1;
    int hpMaxOffset = -1;
    std::string inGameName;
};

struct PlayerIdentity
{
    int playerNo = -1;
    uint64_t steamId = 0;
    ULONGLONG lastSeenTick = 0;
    LONG learnCount = 0;
};

struct OverlayRow
{
    const char* slotName = "";
    int slotIndex = -1;
    uintptr_t chr = 0;
    int playerNo = -1;
    bool isLocal = false;
    int isPhantom = 0;
    int phantomType = -1;
    int redKind = -1;
    int invadeType = -1;
    int vowType = -1;
    int chrType = -1;
    int teamType = -1;
    int playerParamChrType = -1;
    uint64_t steamId = 0;
    std::string name;
    std::string worldName;
    bool hasName = false;
    bool hasPing = false;
    int status = 0;
    int cid = 0;
    int ping = -1;
    bool hasTruePing = false;
    int truePing = -1;
    int trueRtt = -1;
    bool hasHp = false;
    int hp = -1;
    int hpMax = -1;
    int hpCurrentOffset = -1;
    int hpMaxOffset = -1;
    ULONGLONG hpOneUntilTick = 0;
    int oneHpRank = 0;                // 1HP race highlight: 0 none, 1 first (dark red), 2 second (bright green)
    int hpGhost = -1;                 // pre-damage HP level for the lingering yellow chip
    ULONGLONG hpGhostUntilTick = 0;   // when the yellow chip stops showing
    uintptr_t connection = 0;
    ULONGLONG learnedAgeMs = 0;
    int stickyRoute = 0;
    ULONGLONG stickyRouteAgeMs = 0;
    bool disconnected = false; // synthetic placeholder: player left the session without dying
};

static HINSTANCE g_hInstance = NULL;
static HWND g_overlayWnd = NULL;
static HWND g_gameWnd = NULL;
static HWND g_overlayOwnerWnd = NULL;
static volatile bool g_running = true;
// Anti-zombie watchdog: when the game window is destroyed (game closing), force a clean
// process exit so the overlay's background threads can't keep DARKSOULS.exe alive.
// [Settings] ExitWithGame=0 disables it.
static bool g_exitWithGame = true;

static CRITICAL_SECTION g_rowsLock;
static bool g_rowsLockReady = false;
static std::vector<OverlayRow> g_rows;
static std::vector<WorldActorRow> g_worldRows;
static std::unordered_map<uintptr_t, ULONGLONG> g_oneHpUntilByChr;
// "Close game" 1HP race highlight. The first actor to reach 1HP opens a 1.5s window and is tagged
// rank 1 (dark red). Any DIFFERENT actor that reaches 1HP while that window is still open is tagged
// rank 2 (bright green). Lets you eyeball who bottomed out first in a near-simultaneous finish. A
// rank persists as long as that actor's 1HP marker is live; the window is judged from the first hit.
struct OneHpRank { int rank; ULONGLONG untilTick; };
static std::unordered_map<uintptr_t, OneHpRank> g_oneHpRankByChr;
static const DWORD ONE_HP_RACE_WINDOW_MS = 1500;
static ULONGLONG g_oneHpWindowStartTick = 0;
static uintptr_t g_oneHpWindowFirstChr = 0;

// Caller must hold g_rowsLock. Start a 1HP flash for this actor, LATCHED: the first hit assigns the
// colour (rank 1 = red for first to the floor in a fresh window, rank 2 = green for a second actor
// within 1.5s) and a fixed 1.5s lifetime. While that flash is live, further hits are a no-op -- the
// colour and end tick never change until it expires. Returns the flash's end tick. This is the single
// place the 1HP marker is created; every trigger (HP-write hook, roster rebuild, HP poll) routes here
// so the flash stays a solid 1.5s from the first hit and can never be re-extended or recoloured.
static ULONGLONG StartOneHpFlash(uintptr_t chr, ULONGLONG now)
{
    std::unordered_map<uintptr_t, OneHpRank>::iterator it = g_oneHpRankByChr.find(chr);
    if (it != g_oneHpRankByChr.end() && it->second.untilTick > now)
        return it->second.untilTick;   // active flash -> latched, leave colour and end tick untouched

    int rank;
    if (g_oneHpWindowStartTick == 0 || g_oneHpWindowFirstChr == 0 ||
        now - g_oneHpWindowStartTick > ONE_HP_RACE_WINDOW_MS)
    {
        g_oneHpWindowStartTick = now;      // fresh window -> this actor is first to the floor
        g_oneHpWindowFirstChr = chr;
        rank = 1;
    }
    else if (chr == g_oneHpWindowFirstChr)
        rank = 1;                          // same actor re-entering inside its own window stays first
    else
        rank = 2;                          // a different actor within 1.5s -> second

    ULONGLONG endTick = now + ONE_HP_RACE_WINDOW_MS;   // solid, fixed 1.5s flash
    OneHpRank r; r.rank = rank; r.untilTick = endTick;
    g_oneHpRankByChr[chr] = r;
    g_oneHpUntilByChr[chr] = endTick;
    return endTick;
}

// Caller must hold g_rowsLock. Current live race rank for an actor, or 0 if none/expired.
static int OneHpRaceRank(uintptr_t chr, ULONGLONG now)
{
    std::unordered_map<uintptr_t, OneHpRank>::iterator it = g_oneHpRankByChr.find(chr);
    if (it != g_oneHpRankByChr.end() && it->second.untilTick > now)
        return it->second.rank;
    return 0;
}

struct DmgGhost { int ghostHp; ULONGLONG untilTick; };
static std::unordered_map<uintptr_t, DmgGhost> g_dmgGhostByChr;  // per-actor lingering damage chip
static std::unordered_map<uint64_t, std::string> g_nameCacheBySteamId;
static uint64_t g_localSteamId = 0;
static std::unordered_map<uint64_t, CachedPingInfo> g_pingCacheBySteamId;
static std::unordered_map<std::string, CachedPingInfo> g_pingCacheByName;
static const DWORD PING_CACHE_TTL_MS = 0; // 0 = keep last known ping forever until replaced by a new sample.
static std::unordered_map<uint64_t, ULONGLONG> g_recentP2PRemoteSteamIds;
static const DWORD RECENT_P2P_REMOTE_TTL_MS = 60000;

static CRITICAL_SECTION g_truePingLock;
static bool g_truePingLockReady = false;
static std::unordered_map<uint64_t, TruePingPeerInfo> g_truePingBySteamId;
static std::unordered_map<uint64_t, std::string> g_truePingKnownRemoteNames;
static ULONGLONG g_truePingKnownRemoteTick = 0;
static volatile LONG g_truePingSeq = 0;
static volatile LONG g_truePingNonce = 0;
static bool g_truePingEnabled = true;
static bool g_truePingDebug = false;
static bool g_truePingVerbose = false;
static bool g_truePingPreferOverlay = true;
static bool g_truePingShowSourceMarker = true;
static int g_truePingChannel = 63;
static bool g_truePingAllowGameChannel = false;
static bool g_truePingSendEnabled = true;
static bool g_truePingReceiveEnabled = true;
static int g_truePingSendMs = 1000;
static int g_truePingHelloMs = 2000;
static int g_truePingStaleMs = 4000;
static int g_truePingSendType = 2; // MPChan used 2 with channel 1. Keep staged/opt-in.
static bool g_truePingSmoothDisplay = true;
static int g_truePingSmoothWeight = 4;
// DisplayMode: 0 = latest raw RTT/2, 1 = EWMA smoothing, 2 = recent floor/best sample.
// Floor mode is default because same-PC/LAN tests often bounce between one and two
// Windows scheduler slices (7/15, 8/16). The lower recent sample is usually the
// real network floor; the higher sample is polling/scheduling delay.
static int g_truePingDisplayMode = 2;
static int g_truePingBestWindow = 8;
static int g_truePingPollSleepMs = 1;
static bool g_truePingUseHighResTimer = true;
// Opt-in diagnostics, both off by default. See TickRelayStateLog / FlushPacketRateLog.
static bool g_truePingLogRelayState = false; // [TruePing] LogRelayState
static bool g_logPacketRates = false;        // [Debug] LogPacketRates
static bool g_truePingTimerPeriodSet = false;
typedef UINT(WINAPI* TimePeriodFn)(UINT);
static TimePeriodFn g_timeBeginPeriodFn = NULL;
static TimePeriodFn g_timeEndPeriodFn = NULL;

static CRITICAL_SECTION g_identityLock;
static bool g_identityLockReady = false;
static const int MAX_TRACKED_PLAYER_NO = 32;
static PlayerIdentity g_identityByPlayerNo[MAX_TRACKED_PLAYER_NO];

static int g_refreshMs = 1000;
// Render backend: 0 = legacy GDI layered window, 1 = in-frame Direct3D9 overlay.
static int g_renderBackend = 0;
static int g_d3dSubmitMs = 66; // how often the D3D backend rasterizes + submits a new bitmap
static int g_repaintMs = 66;   // GDI-window repaint interval (lower = smoother but more DWM cost)

// Cached GDI window resources/state so we stop recreating them every paint.
static HFONT g_winSmallFont = NULL;
static HFONT g_winHpFont = NULL;
static int   g_winFontHeightCached = -1;
static int   g_winHpFontHeightCached = -1;
static char  g_winFontFaceCached[64] = "";
static FILETIME g_iniLastWrite = { 0, 0 };
static bool  g_iniLastWriteValid = false;
static bool  g_overlayStyleApplied = false;
static RECT  g_lastOverlayRect = { -1, -1, -1, -1 };
static int g_paddingX = 18;
static int g_paddingY = 18;
static int g_fontHeight = 16;
static int g_hpFontHeight = 32;
static int g_lineHeight = 36;
static int g_markerGutterExtra = 24; // extra pixels around the MS/local marker between HP and name.
static char g_fontFace[LF_FACESIZE] = "Tahoma";
static bool g_hideLocal = false;
static bool g_showHeader = true;
static bool g_forceTopmost = false;
static bool g_dumpOverlayData = false;
static bool g_debugP2PBridge = true;
static bool g_showUnknownWorldRows = true;
static bool g_showPing = true;
static bool g_showHp = true;
// Display-only element toggles ([Overlay] section). These hide elements in the overlay
// without touching the underlying subsystems: [HP] Enabled still gates HP polling, so
// ShowHp=0 only removes the HP column from the drawn overlay.
static bool g_showHpField = true;     // [Overlay] ShowHp
static bool g_hpBars = false;         // [Overlay] HpBars -- draw HP as a filled bar, not a number
// [Overlay] HpBarStyle -- sub-style used when HpBars=1:
//   0 minimal  : plain bar (the original behaviour).
//   1 damage   : the amount just lost is printed inside the bar (left, or right once HP < half).
//   2 detailed : current HP is printed inside the bar (left, or right once HP < half), and the
//                amount just lost is printed in bar-yellow beside the player's name.
enum { HPBAR_MINIMAL = 0, HPBAR_DAMAGE = 1, HPBAR_DETAILED = 2 };
static int g_hpBarStyle = HPBAR_MINIMAL;
static bool g_showName = true;        // [Overlay] ShowName
static bool g_showLocalMarker = true; // [Overlay] ShowLocalMarker
static bool g_showDisconnected = true;// [Overlay] ShowDisconnected: keep a "Disconnected" row
                                      // for a player who leaves without dying, until replaced.
// Spacewar controller-setup instruction panel. Shown by default ([Overlay]
// ShowControllerSetup=1) until the user holds L1+R1+L2+R2 on a controller or presses
// Shift+F2 on the keyboard, which flips ShowControllerSetup to 0 in the INI so it stays
// hidden across launches.
static bool g_showControllerSetup = true;
// Which input the player used last, so the panel's "hide" line names the right bind: controller
// (hold LB+RB+LT+RT) or keyboard/mouse (Shift+F2). Set by the hotkey thread while the game is focused.
static volatile bool g_setupInputPad = false;
// Keyboard bind that hides the panel: [Overlay] ControllerSetupHideKey / ControllerSetupHideModifier
// (defaults F2 / Shift, as documented since 0.4.6). g_setupHideKbmLine is the panel text naming it.
static int  g_setupHideKey = VK_F2;
static int  g_setupHideModifier = VK_SHIFT;
static char g_setupHideKbmLine[80] = "Press SHIFT + F2 to hide this menu";
static void SetupKeyName(int vk, char* out, int cap)
{
    if (vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT) { lstrcpynA(out, "SHIFT", cap); return; }
    if (vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL) { lstrcpynA(out, "CTRL", cap); return; }
    if (vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU) { lstrcpynA(out, "ALT", cap); return; }
    if (vk >= VK_F1 && vk <= VK_F24) { wsprintfA(out, "F%d", vk - VK_F1 + 1); return; }
    if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z')) { wsprintfA(out, "%c", (char)vk); return; }
    // Anything else: ask Windows for the key's name, else show the code.
    UINT sc = MapVirtualKeyA((UINT)vk, MAPVK_VK_TO_VSC);
    char n[32] = {0};
    if (sc && GetKeyNameTextA((LONG)(sc << 16), n, sizeof(n)) > 0) { CharUpperA(n); lstrcpynA(out, n, cap); return; }
    wsprintfA(out, "KEY 0x%02X", vk);
}
static void BuildSetupHideKbmLine()
{
    char k[40], m[16];
    SetupKeyName(g_setupHideKey, k, sizeof(k));
    if (g_setupHideModifier) { SetupKeyName(g_setupHideModifier, m, sizeof(m)); wsprintfA(g_setupHideKbmLine, "Press %s + %s to hide this menu", m, k); }
    else wsprintfA(g_setupHideKbmLine, "Press %s to hide this menu", k);
}
// Master overlay visibility, toggled live by the hotkey. Not persisted to the INI.
static volatile bool g_overlayVisible = true;
// Virtual-key code for the master toggle. [Overlay] ToggleKey (default VK_F3 = 0x72).
static int g_toggleKey = VK_F3;
// Optional modifier that must be held with the toggle key (0 = none). [Overlay] ToggleModifier.
// Defaults to Shift so the bind is Shift+F3, which avoids DSFix's hotkeys.
static int g_toggleModifier = VK_SHIFT;

// Live settings quick-panel. Opened with the settings bind (default Shift+F4); while open,
// the modifier + Up/Down move the highlighted row and modifier + Enter/Left/Right toggle it,
// writing the change to the INI and applying it in-frame. Only display options that take
// effect purely by flipping a global live here -- launch-time config stays in the launcher.
static volatile bool g_settingsOpen = false;   // panel mode active
static volatile int  g_settingsCursor = 0;     // highlighted row
static int g_settingsKey = VK_F4;              // [Overlay] SettingsKey (default 0x73)
static int g_settingsModifier = VK_SHIFT;      // [Overlay] SettingsModifier (default 0x10)
static bool g_hpAutoScan = false;
static int g_hpPollMs = 1;
static bool g_hpDetectInstantRefill = true;
static int g_hpInstantRefillMinGain = 100;
static int g_hpCurrentOffset = DEFAULT_HP_CURRENT_OFFSET;
static int g_hpMaxOffset = DEFAULT_HP_MAX_OFFSET;
static DWORD g_hpOneLingerMs = 500;
static DWORD g_hpDmgLingerMs = 1500;  // [HP] DamageLingerMs -- how long the yellow damage chip lingers
static DWORD g_identityTtlMs = 120000;

// ------------------------------------------------------------
// Local OBS browser-source WebSocket server.
//
// INI:
//   [WebSocket]
//   Enabled=1
//   Port=39876
//   SendMs=33
//
// OBS Browser Source URL:
//   http://127.0.0.1:39876/overlay.html
//
// If Port is changed in mctde-link.ini, use:
//   http://127.0.0.1:<Port>/overlay.html
//
// This is a local WebSocket/browser-source server for OBS. It is not an
// outbound webhook and does not send data to the internet.
// ------------------------------------------------------------
static bool g_webSocketEnabled = true;
static int g_webSocketPort = 39876;
static int g_webSocketSendMs = 33;
static SOCKET g_webSocketListenSocket = INVALID_SOCKET;
static CRITICAL_SECTION g_webSocketClientsLock;
static bool g_webSocketClientsLockReady = false;
static std::vector<SOCKET> g_webSocketClients;
static volatile LONG g_webSocketClientCount = 0;
static volatile LONG g_webSocketSendSeq = 0;

static volatile LONG g_dumpCounter = 0;
static volatile LONG g_configReloadCounter = 0;
static volatile LONG g_p2pRxSeq = 0;
static void* g_steamP2PReadSuccessTrampoline = NULL;
static void* g_hpWriteEax_00E6891D_Trampoline = NULL;
static void* g_hpWriteEbx_00E68960_Trampoline = NULL;
static void* g_hpWriteEbx_00E68981_Trampoline = NULL;
static void* g_hpWriteEbx_00E68991_Trampoline = NULL;
static void* g_recallMenuEvent_00D74950_Trampoline = NULL;
static void* g_requestPopup_00D4C190_Trampoline = NULL;

static bool g_hooksInstalled = false;

typedef void* (__cdecl* SteamNetworkingThunkFn)();
typedef bool(__thiscall* SteamSendP2PPacketFn)(void* self, uint64_t steamIDRemote, const void* pubData, uint32_t cubData, int eP2PSendType, int nChannel);
typedef bool(__thiscall* SteamIsP2PPacketAvailableFn)(void* self, uint32_t* pcubMsgSize, int nChannel);
typedef bool(__thiscall* SteamReadP2PPacketFn)(void* self, void* pubDest, uint32_t cubDest, uint32_t* pcubMsgSize, uint64_t* psteamIDRemote, int nChannel);
typedef bool(__thiscall* SteamGetP2PSessionStateFn)(void* self, uint64_t steamIDRemote, void* pConnectionState);

static void* g_steamNetworkingIface = NULL;
static SteamSendP2PPacketFn g_steamSendP2PPacket = NULL;
static SteamIsP2PPacketAvailableFn g_steamIsP2PPacketAvailable = NULL;
static SteamReadP2PPacketFn g_steamReadP2PPacket = NULL;
static SteamGetP2PSessionStateFn g_steamGetP2PSessionState = NULL; // only resolved when [TruePing] LogRelayState=1
static LARGE_INTEGER g_qpcFrequency;

static const uint32_t MCTP_MAGIC = 0x5054434D; // 'MCTP' little-endian.
static const uint16_t MCTP_VERSION = 1;
static const uint16_t MCTP_HELLO = 1;
static const uint16_t MCTP_HELLO_ACK = 2;
static const uint16_t MCTP_PING = 3;
static const uint16_t MCTP_PONG = 4;

enum OverlayCorner
{
    CORNER_TOP_LEFT,
    CORNER_TOP_RIGHT,
    CORNER_BOTTOM_LEFT,
    CORNER_BOTTOM_RIGHT
};

static OverlayCorner g_corner = CORNER_TOP_LEFT;
static char g_cornerText[64] = "top_left";

static uintptr_t ExeBase()
{
    return (uintptr_t)GetModuleHandleA(NULL);
}

static uintptr_t Rva(uintptr_t rva)
{
    return ExeBase() + rva;
}

static void WriteLogLine(const char* text)
{
    if (!g_loggingEnabled)
        return;

    HANDLE h = CreateFileA(g_logPath, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);

    if (h != INVALID_HANDLE_VALUE)
    {
        DWORD written = 0;
        WriteFile(h, text, (DWORD)lstrlenA(text), &written, NULL);
        WriteFile(h, "\r\n", 2, &written, NULL);
        CloseHandle(h);
    }
}

static void WriteLogf(const char* fmt, ...)
{
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    wvsprintfA(buf, fmt, ap);
    va_end(ap);
    WriteLogLine(buf);
}

static void BuildPaths()
{
    char dllPath[MAX_PATH];
    ZeroMemory(dllPath, sizeof(dllPath));
    GetModuleFileNameA(g_hInstance, dllPath, MAX_PATH);

    char* lastSlash = strrchr(dllPath, '\\');
    if (lastSlash)
        *(lastSlash + 1) = 0;
    else
        lstrcpyA(dllPath, ".\\");

    lstrcpyA(g_logPath, dllPath);
    char pidPart[64];
    wsprintfA(pidPart, "%s_%lu.log", LOG_FILE_NAME, GetCurrentProcessId());
    lstrcatA(g_logPath, pidPart);

    lstrcpyA(g_iniPath, dllPath);
    lstrcatA(g_iniPath, INI_FILE_NAME);
}

static void DeleteOverlayLogsInDllDir()
{
    char dir[MAX_PATH];
    lstrcpyA(dir, g_logPath);

    char* lastSlash = strrchr(dir, '\\');
    if (lastSlash)
        *(lastSlash + 1) = 0;
    else
        lstrcpyA(dir, ".\\");

    char pattern[MAX_PATH];
    lstrcpyA(pattern, dir);
    lstrcatA(pattern, LOG_FILE_NAME);
    lstrcatA(pattern, "_*.log");

    WIN32_FIND_DATAA data;
    HANDLE find = FindFirstFileA(pattern, &data);
    if (find == INVALID_HANDLE_VALUE)
        return;

    do
    {
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
        {
            char path[MAX_PATH];
            lstrcpyA(path, dir);
            lstrcatA(path, data.cFileName);
            DeleteFileA(path);
        }
    } while (FindNextFileA(find, &data));

    FindClose(find);
}

static void LoadLoggingSetting()
{
    g_loggingEnabled = GetPrivateProfileIntA("Settings", "EnableLogging", 0, g_iniPath) != 0;
    if (!g_loggingEnabled)
        DeleteOverlayLogsInDllDir();
}

static void TrimString(char* s)
{
    if (!s)
        return;

    int len = lstrlenA(s);
    while (len > 0)
    {
        char c = s[len - 1];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
        {
            s[len - 1] = 0;
            len--;
        }
        else
            break;
    }

    char* start = s;
    while (*start == ' ' || *start == '\t' || *start == '\r' || *start == '\n')
        start++;

    if (start != s)
        MoveMemory(s, start, lstrlenA(start) + 1);

    char* semi = strchr(s, ';');
    if (semi)
    {
        *semi = 0;
        TrimString(s);
    }

    char* hash = strchr(s, '#');
    if (hash)
    {
        *hash = 0;
        TrimString(s);
    }
}

static const char* CornerToText()
{
    switch (g_corner)
    {
    case CORNER_TOP_LEFT: return "top_left";
    case CORNER_TOP_RIGHT: return "top_right";
    case CORNER_BOTTOM_LEFT: return "bottom_left";
    case CORNER_BOTTOM_RIGHT: return "bottom_right";
    default: return "unknown";
    }
}

template <typename T>
static bool SafeRead(uintptr_t address, T& out)
{
    __try
    {
        out = *(T*)address;
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        ZeroMemory(&out, sizeof(T));
        return false;
    }
}

static bool SafeReadBytes(uintptr_t address, void* out, size_t size)
{
    __try
    {
        memcpy(out, (void*)address, size);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        ZeroMemory(out, size);
        return false;
    }
}

static bool LooksLikePointer(uintptr_t p)
{
    if (p < 0x10000)
        return false;

    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery((void*)p, &mbi, sizeof(mbi)) == 0)
        return false;

    if (mbi.State != MEM_COMMIT)
        return false;

    if (mbi.Protect & PAGE_NOACCESS)
        return false;

    if (mbi.Protect & PAGE_GUARD)
        return false;

    return true;
}

static std::string SafeReadAsciiString(uintptr_t address, int maxLen)
{
    if (!LooksLikePointer(address))
        return std::string();

    char buffer[256];
    ZeroMemory(buffer, sizeof(buffer));

    if (maxLen > 255)
        maxLen = 255;

    if (!SafeReadBytes(address, buffer, maxLen))
        return std::string();

    buffer[maxLen] = 0;

    for (int i = 0; i < maxLen; i++)
    {
        unsigned char c = (unsigned char)buffer[i];
        if (c == 0)
            break;

        if (c < 0x20 || c > 0x7E)
        {
            buffer[i] = 0;
            break;
        }
    }

    return std::string(buffer);
}

static std::string SafeReadWideString(uintptr_t address, int maxChars)
{
    // playerParam + 0xA0 behaves like a 16-bit little-endian name buffer.
    // This overlay still draws with TextOutA, so keep display names ASCII-safe.
    // Printable ASCII is preserved. Non-ASCII is replaced with '?'.
    // If a name contains no printable ASCII at all, return empty so the normal Unknown fallback is used.
    if (!LooksLikePointer(address))
        return std::string();

    wchar_t wbuffer[128];
    ZeroMemory(wbuffer, sizeof(wbuffer));

    if (maxChars > 127)
        maxChars = 127;

    if (!SafeReadBytes(address, wbuffer, maxChars * sizeof(wchar_t)))
        return std::string();

    // DSFont path: keep the full Unicode name as UTF-8 (DSFont renders it directly). The GDI
    // fallback below can't draw non-ASCII, so it stays ASCII-only.
    if (g_useDsFont)
    {
        int wl = 0;
        while (wl < maxChars && wbuffer[wl] != 0 && wbuffer[wl] >= 0x20)
            wl++;
        if (wl == 0)
            return std::string();
        char u8[512];
        int n = WideCharToMultiByte(CP_UTF8, 0, wbuffer, wl, u8, (int)sizeof(u8) - 1, NULL, NULL);
        if (n <= 0)
            return std::string();
        u8[n] = 0;
        return std::string(u8, (size_t)n);
    }

    char out[256];
    ZeroMemory(out, sizeof(out));

    int outPos = 0;
    bool hadPrintableAscii = false;

    for (int i = 0; i < maxChars && outPos < 255; i++)
    {
        wchar_t wc = wbuffer[i];

        if (wc == 0)
            break;

        // Stop on control garbage.
        if (wc < 0x20)
            break;

        // Printable ASCII range. This is safe for the current TextOutA path.
        if (wc >= 0x20 && wc <= 0x7E)
        {
            out[outPos++] = (char)wc;
            hadPrintableAscii = true;
        }
        else
        {
            // Censor/replace non-ASCII instead of mis-decoding it.
            out[outPos++] = '?';
        }
    }

    out[outPos] = 0;

    if (!hadPrintableAscii)
        return std::string();

    return std::string(out);
}

static std::string SafeReadAutoString(uintptr_t address, int maxChars)
{
    if (!LooksLikePointer(address))
        return std::string();

    unsigned char probe[8];
    ZeroMemory(probe, sizeof(probe));

    if (!SafeReadBytes(address, probe, sizeof(probe)))
        return std::string();

    if (probe[0] != 0 && probe[1] == 0)
        return SafeReadWideString(address, maxChars);

    return SafeReadAsciiString(address, maxChars);
}

static uint64_t ParseSteamIdTextHex(const std::string& text)
{
    if (text.empty())
        return 0;

    return _strtoui64(text.c_str(), NULL, 16);
}

static std::string NormalizeNameKey(const std::string& name)
{
    if (name.empty() || name == "Unknown" || name == "(unknown)")
        return std::string();

    std::string out = name;
    for (size_t i = 0; i < out.size(); i++)
    {
        if (out[i] >= 'A' && out[i] <= 'Z')
            out[i] = (char)(out[i] - 'A' + 'a');
    }

    return out;
}

static bool IsFreshCachedPing(const CachedPingInfo& cached)
{
    if (cached.tick == 0)
        return false;

    // v37: do not expire cached pings.
    // If the Steam/session table stops exposing a fresh ping later, keep showing
    // the last known value instead of dropping back to ---MS.
    if (cached.ping.ping < 0)
        return false;

    return true;
}

static void RememberCachedPing(uint64_t steamId, const std::string& name, const PingInfo& ping)
{
    if (ping.ping < 0)
        return;

    CachedPingInfo cached;
    cached.ping = ping;
    cached.tick = GetTickCount64();

    if (steamId != 0)
        g_pingCacheBySteamId[steamId] = cached;

    std::string key = NormalizeNameKey(name);
    if (!key.empty())
        g_pingCacheByName[key] = cached;
}

static bool FindCachedPingBySteamId(uint64_t steamId, PingInfo& out)
{
    if (steamId == 0)
        return false;

    std::unordered_map<uint64_t, CachedPingInfo>::iterator it = g_pingCacheBySteamId.find(steamId);
    if (it == g_pingCacheBySteamId.end())
        return false;

    if (!IsFreshCachedPing(it->second))
        return false;

    out = it->second.ping;
    return true;
}

static bool FindCachedPingByName(const std::string& name, PingInfo& out)
{
    std::string key = NormalizeNameKey(name);
    if (key.empty())
        return false;

    std::unordered_map<std::string, CachedPingInfo>::iterator it = g_pingCacheByName.find(key);
    if (it == g_pingCacheByName.end())
        return false;

    if (!IsFreshCachedPing(it->second))
        return false;

    out = it->second.ping;
    return true;
}

static bool ManualReadOverlayCorner(char* outCorner, int outSize)
{
    if (!outCorner || outSize <= 0)
        return false;

    outCorner[0] = 0;

    HANDLE h = CreateFileA(g_iniPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return false;

    DWORD fileSize = GetFileSize(h, NULL);
    if (fileSize == INVALID_FILE_SIZE || fileSize == 0 || fileSize > 65536)
    {
        CloseHandle(h);
        return false;
    }

    char* buffer = (char*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, fileSize + 1);
    if (!buffer)
    {
        CloseHandle(h);
        return false;
    }

    DWORD read = 0;
    BOOL ok = ReadFile(h, buffer, fileSize, &read, NULL);
    CloseHandle(h);

    if (!ok || read == 0)
    {
        HeapFree(GetProcessHeap(), 0, buffer);
        return false;
    }

    buffer[read] = 0;
    char* text = buffer;

    if (read >= 3 && (unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF)
        text += 3;

    bool inOverlay = false;
    bool found = false;
    char* line = text;

    while (line && *line)
    {
        char* next = strpbrk(line, "\r\n");
        if (next)
        {
            *next = 0;
            next++;
            while (*next == '\r' || *next == '\n')
                next++;
        }

        TrimString(line);

        if (line[0] == '[')
            inOverlay = (lstrcmpiA(line, "[Overlay]") == 0);
        else if (inOverlay && _strnicmp(line, "Corner", 6) == 0)
        {
            char* equals = strchr(line, '=');
            if (equals)
            {
                equals++;
                TrimString(equals);
                SafeLstrcpynA(outCorner, equals, outSize);
                found = true;
            }
        }

        line = next;
    }

    HeapFree(GetProcessHeap(), 0, buffer);
    return found;
}

static void ApplyCornerString(const char* corner)
{
    if (lstrcmpiA(corner, "top_right") == 0 || lstrcmpiA(corner, "topright") == 0 || lstrcmpiA(corner, "top-right") == 0 || lstrcmpiA(corner, "tr") == 0)
        g_corner = CORNER_TOP_RIGHT;
    else if (lstrcmpiA(corner, "bottom_left") == 0 || lstrcmpiA(corner, "bottomleft") == 0 || lstrcmpiA(corner, "bottom-left") == 0 || lstrcmpiA(corner, "bl") == 0)
        g_corner = CORNER_BOTTOM_LEFT;
    else if (lstrcmpiA(corner, "bottom_right") == 0 || lstrcmpiA(corner, "bottomright") == 0 || lstrcmpiA(corner, "bottom-right") == 0 || lstrcmpiA(corner, "br") == 0)
        g_corner = CORNER_BOTTOM_RIGHT;
    else
        g_corner = CORNER_TOP_LEFT;

    SafeLstrcpynA(g_cornerText, CornerToText(), sizeof(g_cornerText));
}

static void LoadConfig(bool logIt)
{
    // SoFresh one-time defaults migration. Anyone UPDATING from an older ini (via the launcher OR the
    // in-game auto-updater) gets the new recommended defaults written ONCE -- Classic Font, Health-Bar
    // (damage) HP display, bottom-right corner, Y padding 97, logging off -- then a marker is stamped so
    // their own later changes are never clobbered. Fresh installs carry these (and the marker) from the
    // launcher's seed, so this only fires on an upgrade. Runs before any key is read below.
    if (GetFileAttributesA(g_iniPath) != INVALID_FILE_ATTRIBUTES &&
        GetPrivateProfileIntA("Migration", "SoFreshDefaults", 0, g_iniPath) == 0)
    {
        WritePrivateProfileStringA("Overlay",  "UseDsFont",      "1",            g_iniPath);
        WritePrivateProfileStringA("Overlay",  "HpBars",         "1",            g_iniPath);
        WritePrivateProfileStringA("Overlay",  "HpBarStyle",     "1",            g_iniPath);
        WritePrivateProfileStringA("Overlay",  "Corner",         "bottom_right", g_iniPath);
        WritePrivateProfileStringA("Overlay",  "PaddingY",       "97",           g_iniPath);
        WritePrivateProfileStringA("Settings", "EnableLogging",  "0",            g_iniPath);
        WritePrivateProfileStringA("Debug",    "MenuDetectLog",  "0",            g_iniPath);
        WritePrivateProfileStringA("Migration","SoFreshDefaults","1",            g_iniPath);
    }

    LoadLoggingSetting();
    logIt = logIt && g_loggingEnabled;

    char corner[64];
    ZeroMemory(corner, sizeof(corner));

    bool manualCornerFound = ManualReadOverlayCorner(corner, sizeof(corner));
    if (!manualCornerFound)
    {
        GetPrivateProfileStringA("Overlay", "Corner", "top_left", corner, sizeof(corner), g_iniPath);
        TrimString(corner);
    }

    ApplyCornerString(corner);

    g_paddingX = GetPrivateProfileIntA("Overlay", "PaddingX", 18, g_iniPath);
    g_paddingY = GetPrivateProfileIntA("Overlay", "PaddingY", 18, g_iniPath);
    g_refreshMs = GetPrivateProfileIntA("Overlay", "RefreshMs", 1000, g_iniPath);
    if (g_refreshMs < 250)
        g_refreshMs = 250;

    // [Render] Backend = gdi (legacy layered window) | d3d (in-frame Direct3D9 overlay)
    {
        char backend[32];
        ZeroMemory(backend, sizeof(backend));
        GetPrivateProfileStringA("Render", "Backend", "gdi", backend, sizeof(backend), g_iniPath);
        TrimString(backend);
        g_renderBackend = (lstrcmpiA(backend, "d3d") == 0) ? 1 : 0;

        g_d3dSubmitMs = GetPrivateProfileIntA("Render", "SubmitMs", 66, g_iniPath);
        if (g_d3dSubmitMs < 16)  g_d3dSubmitMs = 16;
        if (g_d3dSubmitMs > 500) g_d3dSubmitMs = 500;

        // GDI-window repaint interval. 66ms (~15Hz) is plenty for ping/HP text and
        // cuts DWM recomposition ~4x vs the old 16ms (60Hz) timer.
        g_repaintMs = GetPrivateProfileIntA("Render", "RepaintMs", 66, g_iniPath);
        if (g_repaintMs < 16)   g_repaintMs = 16;
        if (g_repaintMs > 1000) g_repaintMs = 1000;

        // DrawAt = present (after DSFix post; robust) | endscene (fallback)
        char drawAt[32];
        ZeroMemory(drawAt, sizeof(drawAt));
        GetPrivateProfileStringA("Render", "DrawAt", "present", drawAt, sizeof(drawAt), g_iniPath);
        TrimString(drawAt);
        D3DOverlay_SetDrawAtPresent(lstrcmpiA(drawAt, "endscene") != 0);

        D3DOverlay_SetEnabled(g_renderBackend == 1);
    }

    g_exitWithGame = GetPrivateProfileIntA("Settings", "ExitWithGame", 1, g_iniPath) != 0;

    GetPrivateProfileStringA("Overlay", "FontFace", "Tahoma", g_fontFace, sizeof(g_fontFace), g_iniPath);
    TrimString(g_fontFace);
    if (g_fontFace[0] == 0)
        lstrcpyA(g_fontFace, "Tahoma");

    g_fontHeight = GetPrivateProfileIntA("Overlay", "FontHeight", 16, g_iniPath);
    if (g_fontHeight < 10)
        g_fontHeight = 10;
    if (g_fontHeight > 40)
        g_fontHeight = 40;

    // HP can be drawn larger than the rest of the row. Default is exactly 2x the normal row font.
    g_hpFontHeight = GetPrivateProfileIntA("Overlay", "HpFontHeight", g_fontHeight * 2, g_iniPath);
    if (g_hpFontHeight < g_fontHeight)
        g_hpFontHeight = g_fontHeight;
    if (g_hpFontHeight > 80)
        g_hpFontHeight = 80;

    g_lineHeight = GetPrivateProfileIntA("Overlay", "LineHeight", g_hpFontHeight + 4, g_iniPath);
    if (g_lineHeight < g_hpFontHeight + 2)
        g_lineHeight = g_hpFontHeight + 2;
    if (g_lineHeight > 96)
        g_lineHeight = 96;

    // Exact DS bitmap font for the overlay (Unicode Steam-name coverage). Off by default; the
    // launcher bakes mctde_dsfont.bin next to this DLL (or in the chainload folder) on first run.
    g_useDsFont = GetPrivateProfileIntA("Overlay", "UseDsFont", 0, g_iniPath) != 0;
    g_dsFontPercent = GetPrivateProfileIntA("Overlay", "DsFontPercent", 100, g_iniPath);
    if (g_dsFontPercent < 40)  g_dsFontPercent = 40;
    if (g_dsFontPercent > 300) g_dsFontPercent = 300;

    g_hpBarScalePct = GetPrivateProfileIntA("Overlay", "HpBarScale", 135, g_iniPath);
    if (g_hpBarScalePct < 40)  g_hpBarScalePct = 40;
    if (g_hpBarScalePct > 400) g_hpBarScalePct = 400;
    g_dsFontSmooth = GetPrivateProfileIntA("Overlay", "DsFontSmooth", 1, g_iniPath);
    if (g_useDsFont && !DSFont_Ready() && !g_dsFontTried)
    {
        g_dsFontTried = true;
        wchar_t dir[MAX_PATH] = { 0 };
        GetModuleFileNameW(g_hInstance, dir, MAX_PATH);
        wchar_t* sl = wcsrchr(dir, L'\\');
        std::wstring base = sl ? std::wstring(dir, sl - dir + 1) : std::wstring();
        if (!DSFont_Load((base + L"mctde_dsfont.bin").c_str()))
            DSFont_Load((base + L"mctde-Link_Chainload\\mctde_dsfont.bin").c_str());
        LoadIcons(base + L"mctde_dsicons.bin");
        if (!g_iconsReady)
            LoadIcons(base + L"mctde-Link_Chainload\\mctde_dsicons.bin");
        LoadGauge(base + L"mctde_dsgauge.bin");
        if (!g_gaugeReady)
            LoadGauge(base + L"mctde-Link_Chainload\\mctde_dsgauge.bin");
    }
    // (DS-font size in Classic mode is set per-frame from the render resolution in the D3D
    // rasterizer, so it matches the in-game menu font -- see RenderOverlayToDIBAndSubmit.)

    // Tighten/loosen the horizontal space between HP, ping marker, and name.
    // Lower = more compact. v79 used 44, which made both sides of the gutter too wide.
    g_markerGutterExtra = GetPrivateProfileIntA("Overlay", "MarkerGutterExtra", 24, g_iniPath);
    if (g_markerGutterExtra < 8)
        g_markerGutterExtra = 8;
    if (g_markerGutterExtra > 80)
        g_markerGutterExtra = 80;

    g_hideLocal = GetPrivateProfileIntA("Overlay", "HideLocal", 0, g_iniPath) != 0;
    g_showHeader = GetPrivateProfileIntA("Overlay", "ShowHeader", 1, g_iniPath) != 0;
    g_forceTopmost = GetPrivateProfileIntA("Overlay", "ForceTopmost", 0, g_iniPath) != 0;
    g_showUnknownWorldRows = GetPrivateProfileIntA("Overlay", "ShowUnknownWorldRows", 1, g_iniPath) != 0;

    // Per-element display toggles. These only control what the overlay draws; the
    // underlying ping/HP subsystems keep running so toggling is instant and reversible.
    g_showPing = GetPrivateProfileIntA("Overlay", "ShowPing", 1, g_iniPath) != 0;
    g_showName = GetPrivateProfileIntA("Overlay", "ShowName", 1, g_iniPath) != 0;
    g_showHpField = GetPrivateProfileIntA("Overlay", "ShowHp", 1, g_iniPath) != 0;
    g_hpBars = GetPrivateProfileIntA("Overlay", "HpBars", 0, g_iniPath) != 0;
    g_hpBarStyle = GetPrivateProfileIntA("Overlay", "HpBarStyle", HPBAR_MINIMAL, g_iniPath);
    if (g_hpBarStyle < HPBAR_MINIMAL || g_hpBarStyle > HPBAR_DETAILED)
        g_hpBarStyle = HPBAR_MINIMAL;
    g_showLocalMarker = GetPrivateProfileIntA("Overlay", "ShowLocalMarker", 1, g_iniPath) != 0;
    g_showDisconnected = GetPrivateProfileIntA("Overlay", "ShowDisconnected", 1, g_iniPath) != 0;

    // Spacewar controller-setup instructions. ShowControllerSetup defaults to 1; the
    // controller hide combo (L1+R1+L2+R2) writes a 0 here so the panel never returns once dismissed.
    g_showControllerSetup = GetPrivateProfileIntA("Overlay", "ShowControllerSetup", 1, g_iniPath) != 0;
    {
        char buf[32];
        ZeroMemory(buf, sizeof(buf));
        GetPrivateProfileStringA("Overlay", "ControllerSetupHideKey", "0x71", buf, sizeof(buf), g_iniPath);
        TrimString(buf);
        int vk = (int)strtol(buf, NULL, 0);
        g_setupHideKey = (vk > 0 && vk <= 255) ? vk : VK_F2;
        ZeroMemory(buf, sizeof(buf));
        GetPrivateProfileStringA("Overlay", "ControllerSetupHideModifier", "0x10", buf, sizeof(buf), g_iniPath);
        TrimString(buf);
        int mod = (int)strtol(buf, NULL, 0);
        g_setupHideModifier = (mod >= 0 && mod <= 255) ? mod : 0;
        BuildSetupHideKbmLine();
    }

    // Master overlay toggle hotkey. Accepts decimal or hex (e.g. 119 or 0x77) virtual-key codes.
    {
        char toggleKey[32];
        ZeroMemory(toggleKey, sizeof(toggleKey));
        GetPrivateProfileStringA("Overlay", "ToggleKey", "0x72", toggleKey, sizeof(toggleKey), g_iniPath);
        TrimString(toggleKey);
        int vk = (int)strtol(toggleKey, NULL, 0);
        if (vk <= 0 || vk > 255)
            vk = VK_F3;
        g_toggleKey = vk;

        // Optional modifier (Shift/Ctrl/Alt) that must be held with the key. 0 = none.
        char toggleMod[32];
        ZeroMemory(toggleMod, sizeof(toggleMod));
        GetPrivateProfileStringA("Overlay", "ToggleModifier", "0x10", toggleMod, sizeof(toggleMod), g_iniPath);
        TrimString(toggleMod);
        int mod = (int)strtol(toggleMod, NULL, 0);
        if (mod < 0 || mod > 255)
            mod = 0;
        g_toggleModifier = mod;
    }

    // Live settings quick-panel hotkey. Same format as ToggleKey (decimal or hex vk).
    {
        char settingsKey[32];
        ZeroMemory(settingsKey, sizeof(settingsKey));
        GetPrivateProfileStringA("Overlay", "SettingsKey", "0x73", settingsKey, sizeof(settingsKey), g_iniPath);
        TrimString(settingsKey);
        int vk = (int)strtol(settingsKey, NULL, 0);
        if (vk <= 0 || vk > 255)
            vk = VK_F4;
        g_settingsKey = vk;

        char settingsMod[32];
        ZeroMemory(settingsMod, sizeof(settingsMod));
        GetPrivateProfileStringA("Overlay", "SettingsModifier", "0x10", settingsMod, sizeof(settingsMod), g_iniPath);
        TrimString(settingsMod);
        int mod = (int)strtol(settingsMod, NULL, 0);
        if (mod < 0 || mod > 255)
            mod = 0;
        g_settingsModifier = mod;
    }

    // HP is read from the live WORLD actor rows and updated by a separate 60 Hz thread.
    // Defaults are 0x3E8/0x3EC. Override these in decimal if testing shows a different offset.
    g_showHp = GetPrivateProfileIntA("HP", "Enabled", 1, g_iniPath) != 0;
    g_hpPollMs = GetPrivateProfileIntA("HP", "PollMs", 1, g_iniPath);
    if (g_hpPollMs < 1)
        g_hpPollMs = 1;
    if (g_hpPollMs > 100)
        g_hpPollMs = 100;
    g_hpCurrentOffset = GetPrivateProfileIntA("HP", "CurrentOffset", DEFAULT_HP_CURRENT_OFFSET, g_iniPath);
    g_hpMaxOffset = GetPrivateProfileIntA("HP", "MaxOffset", DEFAULT_HP_MAX_OFFSET, g_iniPath);
    g_hpAutoScan = GetPrivateProfileIntA("HP", "AutoScan", 0, g_iniPath) != 0;
    g_hpOneLingerMs = (DWORD)GetPrivateProfileIntA("HP", "OneHpLingerMs", 500, g_iniPath);
    // ini self-migration: the shipped DamageLingerMs default rose from 1000 -> 1500. An ini written
    // by an older build carries an explicit "DamageLingerMs=1000", which would otherwise pin the old
    // feel forever. Rewrite ONLY that exact old-default value (a customized number is left alone, and
    // an absent key already reads the 1500 code default below, so we never seed a missing key/file).
    if (GetFileAttributesA(g_iniPath) != INVALID_FILE_ATTRIBUTES)
    {
        char dmgLinger[32];
        ZeroMemory(dmgLinger, sizeof(dmgLinger));
        GetPrivateProfileStringA("HP", "DamageLingerMs", "", dmgLinger, sizeof(dmgLinger), g_iniPath);
        TrimString(dmgLinger);
        if (strcmp(dmgLinger, "1000") == 0)
            WritePrivateProfileStringA("HP", "DamageLingerMs", "1500", g_iniPath);
    }
    g_hpDmgLingerMs = (DWORD)GetPrivateProfileIntA("HP", "DamageLingerMs", 1500, g_iniPath);
    if (g_hpOneLingerMs > 5000)
        g_hpOneLingerMs = 5000;

    // If your arena script instantly refills at 1 HP, a memory poll can miss the literal 1-frame value.
    // This catches the rebound pattern: old sampled HP was lower, new sampled HP jumps upward by a lot.
    g_hpDetectInstantRefill = GetPrivateProfileIntA("HP", "DetectInstantRefill", 1, g_iniPath) != 0;
    g_hpInstantRefillMinGain = GetPrivateProfileIntA("HP", "InstantRefillMinGain", 100, g_iniPath);
    if (g_hpInstantRefillMinGain < 1)
        g_hpInstantRefillMinGain = 1;
    if (g_hpInstantRefillMinGain > 5000)
        g_hpInstantRefillMinGain = 5000;

    g_dumpOverlayData = GetPrivateProfileIntA("Debug", "DumpOverlayData", 0, g_iniPath) != 0;
    g_debugP2PBridge = GetPrivateProfileIntA("Debug", "DebugP2PBridge", 0, g_iniPath) != 0;
    g_logPacketRates = GetPrivateProfileIntA("Debug", "LogPacketRates", 0, g_iniPath) != 0;
    g_identityTtlMs = (DWORD)GetPrivateProfileIntA("Debug", "IdentityTtlMs", 120000, g_iniPath);
    if (g_identityTtlMs < 5000)
        g_identityTtlMs = 5000;

    g_truePingEnabled = GetPrivateProfileIntA("TruePing", "Enabled", 1, g_iniPath) != 0;
    g_truePingDebug = GetPrivateProfileIntA("TruePing", "Debug", 0, g_iniPath) != 0;
    g_truePingVerbose = GetPrivateProfileIntA("TruePing", "Verbose", 0, g_iniPath) != 0;
    g_truePingPreferOverlay = GetPrivateProfileIntA("TruePing", "PreferOverlay", 1, g_iniPath) != 0;
    g_truePingShowSourceMarker = GetPrivateProfileIntA("TruePing", "ShowSourceMarker", 1, g_iniPath) != 0;
    g_truePingSendEnabled = GetPrivateProfileIntA("TruePing", "SendEnabled", 1, g_iniPath) != 0;
    g_truePingReceiveEnabled = GetPrivateProfileIntA("TruePing", "ReceiveEnabled", 1, g_iniPath) != 0;
    g_truePingChannel = GetPrivateProfileIntA("TruePing", "Channel", 63, g_iniPath);
    if (g_truePingChannel < 0) g_truePingChannel = 0;
    if (g_truePingChannel > 255) g_truePingChannel = 255;
    g_truePingAllowGameChannel = GetPrivateProfileIntA("TruePing", "AllowGameChannel", 0, g_iniPath) != 0;
    // v60 join-safety: channel 0/1 are likely used by the game/PTDE or Steam session layer.
    // Reading them from our worker thread can steal packets before Dark Souls sees them, which breaks hosting/joining.
    if (g_truePingChannel < 16 && !g_truePingAllowGameChannel)
    {
        int requestedChannel = g_truePingChannel;
        g_truePingChannel = 63;
        if (logIt)
            WriteLogf("TRUEPING channel guard: requested channel %d is reserved/game-facing; using side-channel %d. Set AllowGameChannel=1 only for diagnostics.", requestedChannel, g_truePingChannel);
    }
    g_truePingSendMs = GetPrivateProfileIntA("TruePing", "SendMs", 1000, g_iniPath);
    if (g_truePingSendMs < 100) g_truePingSendMs = 100;
    if (g_truePingSendMs > 10000) g_truePingSendMs = 10000;
    g_truePingHelloMs = GetPrivateProfileIntA("TruePing", "HelloMs", 2000, g_iniPath);
    if (g_truePingHelloMs < 500) g_truePingHelloMs = 500;
    if (g_truePingHelloMs > 30000) g_truePingHelloMs = 30000;
    g_truePingStaleMs = GetPrivateProfileIntA("TruePing", "StaleMs", 4000, g_iniPath);
    if (g_truePingStaleMs < 1000) g_truePingStaleMs = 1000;
    if (g_truePingStaleMs > 60000) g_truePingStaleMs = 60000;
    g_truePingSendType = GetPrivateProfileIntA("TruePing", "SendType", 2, g_iniPath);
    if (g_truePingSendType < 0) g_truePingSendType = 0;
    if (g_truePingSendType > 3) g_truePingSendType = 3;
    g_truePingSmoothDisplay = GetPrivateProfileIntA("TruePing", "SmoothDisplay", 1, g_iniPath) != 0;
    g_truePingSmoothWeight = GetPrivateProfileIntA("TruePing", "SmoothWeight", 4, g_iniPath);
    if (g_truePingSmoothWeight < 1) g_truePingSmoothWeight = 1;
    if (g_truePingSmoothWeight > 16) g_truePingSmoothWeight = 16;
    g_truePingDisplayMode = GetPrivateProfileIntA("TruePing", "DisplayMode", 2, g_iniPath);
    // Back-compat: SmoothDisplay=0 means raw/latest unless DisplayMode was explicitly set.
    if (!g_truePingSmoothDisplay && GetPrivateProfileIntA("TruePing", "DisplayMode", -1, g_iniPath) < 0)
        g_truePingDisplayMode = 0;
    if (g_truePingDisplayMode < 0) g_truePingDisplayMode = 0;
    if (g_truePingDisplayMode > 2) g_truePingDisplayMode = 2;
    g_truePingBestWindow = GetPrivateProfileIntA("TruePing", "BestWindow", 8, g_iniPath);
    if (g_truePingBestWindow < 1) g_truePingBestWindow = 1;
    if (g_truePingBestWindow > 16) g_truePingBestWindow = 16;
    g_truePingPollSleepMs = GetPrivateProfileIntA("TruePing", "PollSleepMs", 1, g_iniPath);
    if (g_truePingPollSleepMs < 0) g_truePingPollSleepMs = 0;
    if (g_truePingPollSleepMs > 50) g_truePingPollSleepMs = 50;
    g_truePingUseHighResTimer = GetPrivateProfileIntA("TruePing", "UseHighResTimer", 1, g_iniPath) != 0;
    g_truePingLogRelayState = GetPrivateProfileIntA("TruePing", "LogRelayState", 0, g_iniPath) != 0;

    g_webSocketEnabled = GetPrivateProfileIntA("WebSocket", "Enabled", 1, g_iniPath) != 0;
    g_webSocketPort = GetPrivateProfileIntA("WebSocket", "Port", 39876, g_iniPath);
    if (g_webSocketPort < 1024 || g_webSocketPort > 65535)
        g_webSocketPort = 39876;

    g_webSocketSendMs = GetPrivateProfileIntA("WebSocket", "SendMs", 33, g_iniPath);
    if (g_webSocketSendMs < 16)
        g_webSocketSendMs = 16;
    if (g_webSocketSendMs > 1000)
        g_webSocketSendMs = 1000;

    if (logIt)
    {
        WriteLogf(
            "Config: corner='%s' parsed=%s padding=(%d,%d) refresh=%d font='%s' fontHeight=%d hpFontHeight=%d lineHeight=%d hideLocal=%d showHeader=%d topmost=%d showUnknown=%d showPing=%d showHp=%d showName=%d showHpField=%d showLocalMarker=%d toggleKey=0x%02X toggleMod=0x%02X hpPollMs=%d hpOff=%d/%d hpAuto=%d oneHpLinger=%lu instantRefill=%d instantGain=%d oldPing=forever dump=%d p2p=%d ttl=%lu truePing=%d sendEnabled=%d recvEnabled=%d ch=%d allowGameCh=%d sendMs=%d helloMs=%d staleMs=%d sendType=%d verbose=%d sourceMarker=%d smooth=%d smoothWeight=%d displayMode=%d bestWindow=%d pollSleepMs=%d highResTimer=%d",
            corner,
            g_cornerText,
            g_paddingX,
            g_paddingY,
            g_refreshMs,
            g_fontFace,
            g_fontHeight,
            g_hpFontHeight,
            g_lineHeight,
            g_hideLocal ? 1 : 0,
            g_showHeader ? 1 : 0,
            g_forceTopmost ? 1 : 0,
            g_showUnknownWorldRows ? 1 : 0,
            g_showPing ? 1 : 0,
            g_showHp ? 1 : 0,
            g_showName ? 1 : 0,
            g_showHpField ? 1 : 0,
            g_showLocalMarker ? 1 : 0,
            g_toggleKey,
            g_toggleModifier,
            g_hpPollMs,
            g_hpCurrentOffset,
            g_hpMaxOffset,
            g_hpAutoScan ? 1 : 0,
            g_hpOneLingerMs,
            g_hpDetectInstantRefill ? 1 : 0,
            g_hpInstantRefillMinGain,
            g_dumpOverlayData ? 1 : 0,
            g_debugP2PBridge ? 1 : 0,
            g_identityTtlMs,
            g_truePingEnabled ? 1 : 0,
            g_truePingSendEnabled ? 1 : 0,
            g_truePingReceiveEnabled ? 1 : 0,
            g_truePingChannel,
            g_truePingAllowGameChannel ? 1 : 0,
            g_truePingSendMs,
            g_truePingHelloMs,
            g_truePingStaleMs,
            g_truePingSendType,
            g_truePingVerbose ? 1 : 0,
            g_truePingShowSourceMarker ? 1 : 0,
            g_truePingSmoothDisplay ? 1 : 0,
            g_truePingSmoothWeight,
            g_truePingDisplayMode,
            g_truePingBestWindow,
            g_truePingPollSleepMs,
            g_truePingUseHighResTimer ? 1 : 0
        );
        if (g_truePingLogRelayState || g_logPacketRates)
            WriteLogf("Config diagnostics: logRelayState=%d logPacketRates=%d", g_truePingLogRelayState ? 1 : 0, g_logPacketRates ? 1 : 0);
    }
}

static HWND FindGameWindow()
{
    DWORD currentPid = GetCurrentProcessId();

    struct EnumData
    {
        DWORD pid;
        HWND best;
        int bestArea;
    };

    EnumData data;
    data.pid = currentPid;
    data.best = NULL;
    data.bestArea = 0;

    EnumWindows(
        [](HWND hwnd, LPARAM lParam) -> BOOL
        {
            EnumData* data = (EnumData*)lParam;
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);

            if (pid != data->pid)
                return TRUE;

            if (!IsWindowVisible(hwnd))
                return TRUE;

            LONG style = GetWindowLongA(hwnd, GWL_STYLE);
            LONG exStyle = GetWindowLongA(hwnd, GWL_EXSTYLE);

            if ((style & WS_CHILD) != 0)
                return TRUE;

            if ((exStyle & WS_EX_TOOLWINDOW) != 0)
                return TRUE;

            RECT rc;
            if (!GetWindowRect(hwnd, &rc))
                return TRUE;

            int w = rc.right - rc.left;
            int h = rc.bottom - rc.top;
            if (w < 300 || h < 200)
                return TRUE;

            int area = w * h;
            if (area > data->bestArea)
            {
                data->best = hwnd;
                data->bestArea = area;
            }

            return TRUE;
        },
        (LPARAM)&data
    );

    return data.best;
}

static uintptr_t FindPatternInExe(const unsigned char* pattern, const char* mask, size_t patternLen)
{
    uintptr_t base = ExeBase();
    if (base == 0)
        return 0;

    IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return 0;

    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return 0;

    DWORD size = nt->OptionalHeader.SizeOfImage;
    if (size == 0 || size > 0x04000000)
        return 0;

    for (DWORD i = 0; i + patternLen <= size; i++)
    {
        bool matched = true;
        for (size_t j = 0; j < patternLen; j++)
        {
            if (mask[j] == 'x' && *(unsigned char*)(base + i + j) != pattern[j])
            {
                matched = false;
                break;
            }
        }

        if (matched)
            return base + i;
    }

    return 0;
}

static uintptr_t FindWorldChrBaseAddress()
{
    if (g_worldChrBaseAddress != 0)
        return g_worldChrBaseAddress;

    if (g_triedWorldChrBaseScan)
        return 0;

    g_triedWorldChrBaseScan = true;

    static const unsigned char pattern[] =
    {
        0x00, 0x00, 0x00, 0x00, 0x8B, 0x00, 0x00, 0x8B,
        0x00, 0x00, 0x00, 0x66, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x66, 0x00, 0x00, 0x00, 0x00, 0x00, 0xF3,
        0x00, 0x00, 0x00, 0xF3, 0x00, 0x00, 0x00, 0x00,
        0x8D, 0x00, 0x00, 0x00, 0x8B
    };

    static const char* mask = "????x??x???x?????x?????x???x????x???x";

    uintptr_t match = FindPatternInExe(pattern, mask, sizeof(pattern));
    if (match == 0)
    {
        WriteLogLine("WorldChrBase AOB scan failed.");
        return 0;
    }

    uintptr_t worldChrBaseAddress = 0;
    if (!SafeRead(match, worldChrBaseAddress))
    {
        WriteLogf("WorldChrBase AOB read failed at %08X", (DWORD)match);
        return 0;
    }

    g_worldChrBaseAddress = worldChrBaseAddress;
    WriteLogf("WorldChrBase AOB match=%08X WorldChrBaseAddress=%08X", (DWORD)match, (DWORD)g_worldChrBaseAddress);
    return g_worldChrBaseAddress;
}

static bool IsReadableHpPair(int hp, int hpMax)
{
    // Do not guess PvP ranges here. The table gives the fields.
    // Only reject impossible read garbage, not legit low-level/low-HP states.
    if (hp < 0 || hpMax < 0)
        return false;

    // HP can be 0 during death/transition. Current HP should not exceed max HP in normal display.
    if (hp > hpMax)
        return false;

    return true;
}

static bool TryReadHpPair(uintptr_t chr, int currentOffset, int maxOffset, int& outHp, int& outHpMax)
{
    if (!LooksLikePointer(chr))
        return false;

    if (currentOffset < 0 || maxOffset < 0)
        return false;

    int hp = -1;
    int hpMax = -1;

    if (!SafeRead(chr + (uintptr_t)currentOffset, hp))
        return false;

    if (!SafeRead(chr + (uintptr_t)maxOffset, hpMax))
        return false;

    if (!IsReadableHpPair(hp, hpMax))
        return false;

    outHp = hp;
    outHpMax = hpMax;
    return true;
}

static bool ReadHpFromChr(uintptr_t chr, int& outHp, int& outHpMax, int& outCurrentOffset, int& outMaxOffset)
{
    outHp = -1;
    outHpMax = -1;
    outCurrentOffset = -1;
    outMaxOffset = -1;

    if (!g_showHp || !LooksLikePointer(chr))
        return false;

    // Table-derived/default pair first. Defaults are 0x2D4 / 0x2D8 for PTDE ChrIns HP.
    if (TryReadHpPair(chr, g_hpCurrentOffset, g_hpMaxOffset, outHp, outHpMax))
    {
        outCurrentOffset = g_hpCurrentOffset;
        outMaxOffset = g_hpMaxOffset;
        return true;
    }

    // Fallback only if explicitly enabled. This is diagnostic, not the normal path.
    if (!g_hpAutoScan)
        return false;

    static const int candidates[][2] =
    {
        { 0x2D4, 0x2D8 },
        { 0x3E8, 0x3EC }
    };

    for (int i = 0; i < (int)(sizeof(candidates) / sizeof(candidates[0])); i++)
    {
        if (TryReadHpPair(chr, candidates[i][0], candidates[i][1], outHp, outHpMax))
        {
            outCurrentOffset = candidates[i][0];
            outMaxOffset = candidates[i][1];
            return true;
        }
    }

    return false;
}

static void AddWorldActorRow(std::vector<WorldActorRow>& rows, const char* name, int slot, uintptr_t chr)
{
    WorldActorRow row;

    row.slotName = name;
    row.slotIndex = slot;
    row.valid = false;
    row.chr = chr;
    row.playerParam = 0;
    row.phantomData = 0;
    row.playerNo = -1;
    row.isPhantom = -1;
    row.phantomType = -1;
    row.redKind = -1;
    row.invadeType = -999;
    row.vowType = -1;
    row.chrType = -1;
    row.teamType = -1;
    row.playerParamChrType = -1;
    row.hasHp = false;
    row.hp = -1;
    row.hpMax = -1;
    row.hpCurrentOffset = -1;
    row.hpMaxOffset = -1;
    row.inGameName.clear();

    row.valid = LooksLikePointer(chr);

    if (row.valid)
    {
        SafeRead(chr + OFF_CHR_CHR_TYPE, row.chrType);
        SafeRead(chr + OFF_CHR_TEAM_TYPE, row.teamType);
        SafeRead(chr + OFF_CHR_PLAYER_PARAM, row.playerParam);
        SafeRead(chr + OFF_CHR_PHANTOM_DATA, row.phantomData);

        if (LooksLikePointer(row.playerParam))
        {
            SafeRead(row.playerParam + OFF_PLAYERPARAM_PLAYERNO, row.playerNo);
            SafeRead(row.playerParam + OFF_PLAYERPARAM_CHR_TYPE, row.playerParamChrType);
            SafeRead(row.playerParam + OFF_PLAYERPARAM_INVADE_TYPE, row.invadeType);
            unsigned char vowType = 0xFF;
            if (SafeRead(row.playerParam + OFF_PLAYERPARAM_VOW_TYPE, vowType))
                row.vowType = (int)vowType;
            row.inGameName = SafeReadWideString(row.playerParam + OFF_PLAYERPARAM_NAME_WIDE, 32);
        }

        if (LooksLikePointer(row.phantomData))
        {
            unsigned char isPhantom = 0;
            unsigned char phantomType = 0;
            unsigned char redKind = 0xFF;
            SafeRead(row.phantomData + OFF_PHANTOM_IS_PHANTOM, isPhantom);
            SafeRead(row.phantomData + OFF_PHANTOM_TYPE, phantomType);
            SafeRead(row.phantomData + OFF_PHANTOM_RED_KIND, redKind);
            row.isPhantom = (int)isPhantom;
            row.phantomType = (int)phantomType;
            row.redKind = (int)redKind;
        }

        int hp = -1;
        int hpMax = -1;
        int hpCurrentOffset = -1;
        int hpMaxOffset = -1;
        if (ReadHpFromChr(row.chr, hp, hpMax, hpCurrentOffset, hpMaxOffset))
        {
            row.hasHp = true;
            row.hp = hp;
            row.hpMax = hpMax;
            row.hpCurrentOffset = hpCurrentOffset;
            row.hpMaxOffset = hpMaxOffset;
        }
    }

    rows.push_back(row);
}

// Persistent diagnostic labels ("R1".."R31") for remote slots. Function-local static
// init is thread-safe under MSVC, and the strings live for the program's lifetime so
// the const char* stored in WorldActorRow stays valid.
static const char* RemoteSlotLabel(int k)
{
    static const std::vector<std::string> labels = []{
        std::vector<std::string> v;
        for (int i = 0; i < MAX_TRACKED_PLAYER_NO; ++i)
            v.push_back("R" + std::to_string(i));
        return v;
    }();
    if (k < 0 || k >= (int)labels.size())
        return "R?";
    return labels[(size_t)k].c_str();
}

static std::vector<WorldActorRow> ReadWorldActors()
{
    std::vector<WorldActorRow> rows;

    uintptr_t worldChrBaseAddress = FindWorldChrBaseAddress();
    if (!LooksLikePointer(worldChrBaseAddress))
        return rows;

    uintptr_t worldChrBase = 0;
    uintptr_t selfChr = 0;
    uintptr_t mpRoot = 0;

    SafeRead(worldChrBaseAddress, worldChrBase);
    if (!LooksLikePointer(worldChrBase))
        return rows;

    SafeRead(worldChrBase + OFF_WORLDCHR_SELF, selfChr);
    AddWorldActorRow(rows, "SELF", 0, selfChr);

    if (LooksLikePointer(selfChr))
        SafeRead(selfChr + OFF_CHR_MP_ROOT, mpRoot);

    // Read one row per remote phantom slot. Stock PTDE has 3 (self + 3 = 4); when
    // PhantomUnleashed is active the slot array is larger, so iterate up to the live count.
    // Slots whose pointer is null/garbage become invalid rows and are filtered downstream,
    // so an over-read can never crash (SafeRead is fault-guarded, LooksLikePointer screens).
    int total = PhantomUnleashed_ActivePhantomCount(); // self + (total - 1) remotes
    if (total < 4) total = 4;
    if (total > MAX_TRACKED_PLAYER_NO) total = MAX_TRACKED_PLAYER_NO;

    const bool mpValid = LooksLikePointer(mpRoot);
    for (int k = 1; k < total; ++k)
    {
        uintptr_t mpChr = 0;
        if (mpValid)
            SafeRead(mpRoot + OFF_MPCHR_FIRST + OFF_MPCHR_STRIDE * (uintptr_t)(k - 1), mpChr);
        AddWorldActorRow(rows, RemoteSlotLabel(k), k, mpChr);
    }
    return rows;
}

static bool IsValidPlayerNo(int playerNo)
{
    // PTDE can reuse/advance player numbers after a phantom leaves/rejoins.
    // The log showed a live rejoin row with pno=5, so 1..4 is too strict.
    return playerNo >= 0 && playerNo < MAX_TRACKED_PLAYER_NO;
}

static bool WorldHasLivePlayerNo(const std::vector<WorldActorRow>& worldRows, int playerNo)
{
    for (size_t i = 0; i < worldRows.size(); i++)
    {
        if (worldRows[i].valid && worldRows[i].playerNo == playerNo)
            return true;
    }

    return false;
}

static bool AddPingFromConnection(uintptr_t connection, std::unordered_map<uint64_t, PingInfo>& out)
{
    if (!LooksLikePointer(connection))
        return false;

    int status = 0;
    int cid = -1;
    uint64_t steamId = 0;
    int ping = -1;

    SafeRead(connection + OFF_CONNECTION_STATUS, status);
    SafeRead(connection + OFF_CONNECTION_CID, cid);
    SafeRead(connection + OFF_CONNECTION_STEAMID64, steamId);
    SafeRead(connection + OFF_CONNECTION_PING, ping);

    if (status <= 2)
        return false;

    if (steamId == 0)
        return false;

    PingInfo info;
    info.status = status;
    info.cid = cid;
    info.ping = ping;
    info.connection = connection;
    out[steamId] = info;
    return true;
}

static int ReadDSCMP2PConnectionList(uintptr_t connectionList, std::unordered_map<uint64_t, PingInfo>& out)
{
    if (!LooksLikePointer(connectionList))
        return 0;

    uintptr_t entry = 0;
    if (!SafeRead(connectionList, entry))
        return 0;

    if (!LooksLikePointer(entry))
        return 0;

    int added = 0;
    int count = 0;

    while (entry != 0 && entry != connectionList && count < 128)
    {
        uintptr_t connection = 0;
        SafeRead(entry + OFF_LISTNODE_CONNECTION, connection);

        if (AddPingFromConnection(connection, out))
            added++;

        uintptr_t next = 0;
        if (!SafeRead(entry, next))
            break;

        if (next == entry)
            break;

        entry = next;
        count++;
    }

    return added;
}

static std::unordered_map<uint64_t, PingInfo> ReadPingsBySteamId()
{
    std::unordered_map<uint64_t, PingInfo> result;

    uintptr_t sessionManagerAddress = Rva(OFF_SESSION_MANAGER);
    uintptr_t p2pSystem = 0;
    SafeRead(sessionManagerAddress + OFF_SESSION_P2P_SYSTEM, p2pSystem);

    if (LooksLikePointer(p2pSystem))
    {
        uintptr_t connectionList = 0;
        SafeRead(p2pSystem + OFF_P2P_CONNECTION_LIST, connectionList);
        if (LooksLikePointer(connectionList))
            ReadDSCMP2PConnectionList(connectionList, result);
    }

    if (result.empty())
    {
        uintptr_t sessionManagerPtr = 0;
        SafeRead(Rva(OFF_SESSION_MANAGER), sessionManagerPtr);

        if (LooksLikePointer(sessionManagerPtr))
        {
            uintptr_t fallbackP2PSystem = 0;
            SafeRead(sessionManagerPtr + OFF_SESSION_P2P_SYSTEM, fallbackP2PSystem);

            if (LooksLikePointer(fallbackP2PSystem))
            {
                uintptr_t fallbackConnectionList = 0;
                SafeRead(fallbackP2PSystem + OFF_P2P_CONNECTION_LIST, fallbackConnectionList);
                if (LooksLikePointer(fallbackConnectionList))
                    ReadDSCMP2PConnectionList(fallbackConnectionList, result);
            }
        }
    }

    return result;
}

static std::unordered_map<uint64_t, SteamNodeInfo> ReadSteamNodesById()
{
    std::unordered_map<uint64_t, SteamNodeInfo> result;
    std::unordered_map<uint64_t, PingInfo> pingMap = ReadPingsBySteamId();

    uintptr_t nodeList = 0;
    int nodeCount = 0;

    SafeRead(Rva(OFF_STEAM_NODE_LIST), nodeList);
    SafeRead(Rva(OFF_STEAM_NODE_COUNT), nodeCount);

    if (!LooksLikePointer(nodeList))
        return result;

    if (nodeCount < 0)
        nodeCount = 0;

    if (nodeCount > 32)
        nodeCount = 32;

    for (int i = 0; i < nodeCount; i++)
    {
        uintptr_t node = 0;
        if (!SafeRead(nodeList + i * 4, node))
            continue;

        if (!LooksLikePointer(node))
            continue;

        uintptr_t steamPlayerData = 0;
        uintptr_t onlineIdData = 0;

        SafeRead(node + OFF_NODE_STEAM_PLAYER_DATA, steamPlayerData);
        if (!LooksLikePointer(steamPlayerData))
            continue;

        SafeRead(steamPlayerData + OFF_STEAM_PLAYER_ONLINE_ID_DATA, onlineIdData);

        std::string name = SafeReadAutoString(steamPlayerData + OFF_STEAM_PLAYER_NAME, 32);
        std::string steamIdText;
        if (LooksLikePointer(onlineIdData))
            steamIdText = SafeReadAutoString(onlineIdData + OFF_STEAM_ONLINE_ID_STRING, 32);

        uint64_t parsedSteamId = ParseSteamIdTextHex(steamIdText);
        if (parsedSteamId == 0)
            continue;

        SteamNodeInfo info;
        ZeroMemory(&info.ping, sizeof(info.ping));
        info.name = name.empty() ? "(unknown)" : name;
        info.steamIdText = steamIdText;
        info.steamId = parsedSteamId;
        info.isLocal = (i == 0);
        if (info.isLocal && parsedSteamId != 0)
            g_localSteamId = parsedSteamId;
        info.hasPing = false;

        std::unordered_map<uint64_t, PingInfo>::iterator it = pingMap.find(parsedSteamId);
        if (it != pingMap.end())
        {
            info.hasPing = true;
            info.ping = it->second;
            RememberCachedPing(parsedSteamId, info.name, info.ping);
        }
        else
        {
            PingInfo cachedPing;
            ZeroMemory(&cachedPing, sizeof(cachedPing));
            if (FindCachedPingBySteamId(parsedSteamId, cachedPing) || FindCachedPingByName(info.name, cachedPing))
            {
                info.hasPing = true;
                info.ping = cachedPing;
            }
        }

        if (parsedSteamId != 0 && !info.name.empty() && info.name != "(unknown)")
            g_nameCacheBySteamId[parsedSteamId] = info.name;

        result[parsedSteamId] = info;
    }

    return result;
}

static bool SnapshotIdentityForPlayerNo(int playerNo, PlayerIdentity& out)
{
    ZeroMemory(&out, sizeof(out));

    if (!IsValidPlayerNo(playerNo))
        return false;

    if (!g_identityLockReady)
        return false;

    EnterCriticalSection(&g_identityLock);
    out = g_identityByPlayerNo[playerNo];
    LeaveCriticalSection(&g_identityLock);

    if (out.steamId == 0)
        return false;

    ULONGLONG now = GetTickCount64();
    if (out.lastSeenTick != 0 && now - out.lastSeenTick > g_identityTtlMs)
        return false;

    return true;
}

static void PruneIdentitiesForWorldRows(const std::vector<WorldActorRow>& worldRows)
{
    if (!g_identityLockReady)
        return;

    ULONGLONG now = GetTickCount64();

    EnterCriticalSection(&g_identityLock);

    for (std::unordered_map<uint64_t, ULONGLONG>::iterator it = g_recentP2PRemoteSteamIds.begin(); it != g_recentP2PRemoteSteamIds.end(); )
    {
        uint64_t steamId = it->first;
        ULONGLONG seenTick = it->second;
        bool isLocal = (g_localSteamId != 0 && steamId == g_localSteamId);
        bool expired = (seenTick != 0 && now - seenTick > RECENT_P2P_REMOTE_TTL_MS);

        if (steamId == 0 || isLocal || expired)
            it = g_recentP2PRemoteSteamIds.erase(it);
        else
            ++it;
    }

    for (int pno = 0; pno < MAX_TRACKED_PLAYER_NO; pno++)
    {
        PlayerIdentity& id = g_identityByPlayerNo[pno];
        if (id.steamId == 0)
            continue;

        bool alive = WorldHasLivePlayerNo(worldRows, pno);
        ULONGLONG age = (id.lastSeenTick == 0) ? 0 : (now - id.lastSeenTick);
        bool expired = (id.lastSeenTick != 0 && age > g_identityTtlMs);
        bool absentTooLong = (!alive && id.lastSeenTick != 0 && age > 15000);

        // Do not use cached IDs to display rows; BuildOverlayRows only renders live WORLD rows.
        // But keep a short grace window because the packet can arrive before the body/slot appears.
        if (expired || absentTooLong)
        {
            WriteLogf(
                "P2P_ID_PRUNE pno=%d steam=%08X%08X alive=%d expired=%d absentTooLong=%d age=%lu",
                pno,
                (DWORD)(id.steamId >> 32),
                (DWORD)(id.steamId & 0xFFFFFFFF),
                alive ? 1 : 0,
                expired ? 1 : 0,
                absentTooLong ? 1 : 0,
                (DWORD)age
            );
            ZeroMemory(&id, sizeof(id));
        }
    }

    LeaveCriticalSection(&g_identityLock);
}

// InvadeType is read from Ashley PlayerParam +0x110. These values appear to match
// the global_event.lua INVADE_TYPE registration order:
//   0  = None / host
//   1  = NormalWhite        -> white summon
//   2  = NormalBlack        -> red-sign / red summon route
//   3  = ForceJoinBlack     -> red-eye / hostile red invader route
//   4  = DetectBlack        -> red-eye / hostile red invader route
//   7  = Nito               -> Gravelord Servant / Spirit of Vengeance route
//   8  = ThievesGuild       -> Forest Hunter / Cat Ring route
//   9  = OtoutoUmbasa       -> Darkmoon / blue-eye Spirit of Vengeance route
//   10 = Dragonewt          -> Path of the Dragon summon route
//
// Important: these color roles are entry-route roles, not covenant colors.
// Vow_Type is only used to split Warrior of Sunlight from normal white summons.
static bool IsInvadeTypeValue(int invadeType, int value)
{
    return invadeType == value || invadeType == -value;
}

static bool IsGravelordBlueInvadeType(int invadeType)
{
    return IsInvadeTypeValue(invadeType, 7);
}

static bool IsDarkmoonBlueInvadeType(int invadeType)
{
    return IsInvadeTypeValue(invadeType, 9);
}

static bool IsDragonSummonInvadeType(int invadeType)
{
    return IsInvadeTypeValue(invadeType, 10);
}

static bool IsNormalWhiteSummonInvadeType(int invadeType)
{
    return IsInvadeTypeValue(invadeType, 1);
}

static bool IsNormalBlackSummonInvadeType(int invadeType)
{
    return IsInvadeTypeValue(invadeType, 2);
}

static bool IsForestHunterInvadeType(int invadeType)
{
    return IsInvadeTypeValue(invadeType, 8);
}

static bool IsRedHostileInvadeType(int invadeType)
{
    // NormalBlack (2) is the red-sign / red summon route. Hostile red-eye style
    // invasions are ForceJoinBlack / DetectBlack. Do not color red signs as
    // black-text red-border invaders.
    return IsInvadeTypeValue(invadeType, 3) ||
        IsInvadeTypeValue(invadeType, 4);
}

// Ashley Vow_Type value used only for the white-summon sunlight split:
//   3 = Warrior of Sunlight
static bool IsSunlightVowType(int vowType)
{
    return vowType == 3;
}

static int PhantomTypeBase(int phantomType)
{
    if (phantomType < 0)
        return phantomType;

    // The Ashley/phantom byte can carry high-bit/state flags. Example from the
    // uploaded log: phType=18 (0x12), which is still the blue bucket (low nibble 2).
    // Treat the low nibble as the visible phantom color bucket so flagged blue/red
    // rows don't fall through to gray "Phantom" styling.
    int low = phantomType & 0x0F;
    if (low >= 0 && low <= 3)
        return low;

    return phantomType;
}

static bool IsSunlightSummonRoute(int isPhantom, int phantomType, int invadeType, int vowType)
{
    UNREFERENCED_PARAMETER(invadeType);

    // Sunlight is the one covenant-based split the overlay is supposed to make,
    // but only inside the white-summon route. v70 showed that normal white signs
    // can expose phType=2, so InvadeType=NormalWhite must be accepted here.
    return isPhantom != 0 &&
        IsSunlightVowType(vowType) &&
        (IsNormalWhiteSummonInvadeType(invadeType) || PhantomTypeBase(phantomType) == 1);
}

static bool IsNormalWhiteSummonRoute(int isPhantom, int invadeType)
{
    // Uploaded v70 log proves a normal white-sign summon can expose phType=2
    // while PlayerParam InvadeType is correctly 1. Treat InvadeType=NormalWhite
    // as the authoritative route, otherwise white signs get miscolored as blue.
    return isPhantom != 0 && IsNormalWhiteSummonInvadeType(invadeType);
}

static bool IsBlueAppearanceRoute(int isPhantom, int phantomType, int invadeType)
{
    // phType=2 is not enough. Normal white signs can also show phType=2, so
    // never classify the blue appearance bucket as blue-route when InvadeType
    // already says NormalWhite.
    return isPhantom != 0 &&
        !IsNormalWhiteSummonInvadeType(invadeType) &&
        PhantomTypeBase(phantomType) == 2;
}

static bool IsGravelordRoute(int isPhantom, int invadeType);
static bool IsDarkmoonRoute(int isPhantom, int invadeType);

static bool IsGravelordRouteFull(int isPhantom, int phantomType, int invadeType, int vowType)
{
    // Primary: entry route. Fallback: blue phantom appearance + Gravelord vow.
    // The fallback is bounded by the blue appearance bucket, so this is not a
    // generic covenant recolor. It only disambiguates blue-route phantoms when
    // InvadeType is missing/stale.
    return IsGravelordRoute(isPhantom, invadeType) ||
        (IsBlueAppearanceRoute(isPhantom, phantomType, invadeType) && vowType == 6);
}

static bool IsDarkmoonRouteFull(int isPhantom, int phantomType, int invadeType, int vowType)
{
    // Primary: entry route. Fallback: blue phantom appearance + Darkmoon vow.
    // If neither signal is present, the generic blue appearance fallback below
    // still uses black text with a blue border rather than blue text/black border.
    return IsDarkmoonRoute(isPhantom, invadeType) ||
        (IsBlueAppearanceRoute(isPhantom, phantomType, invadeType) && vowType == 8);
}

static bool IsDragonSummonRoute(int isPhantom, int invadeType)
{
    return isPhantom != 0 && IsDragonSummonInvadeType(invadeType);
}

static bool IsForestHunterRoute(int isPhantom, int invadeType)
{
    return isPhantom != 0 && IsForestHunterInvadeType(invadeType);
}

static bool IsGravelordRoute(int isPhantom, int invadeType)
{
    return isPhantom != 0 && IsGravelordBlueInvadeType(invadeType);
}

static bool IsDarkmoonRoute(int isPhantom, int invadeType)
{
    return isPhantom != 0 && IsDarkmoonBlueInvadeType(invadeType);
}

static bool IsRedSummonRoute(int isPhantom, int phantomType, int redKind, int invadeType)
{
    if (isPhantom == 0)
        return false;

    // NormalBlack is the normal red-sign / red summon route. This must win over
    // the generic red phantom bucket, otherwise red summons render as invaders.
    if (IsNormalBlackSummonInvadeType(invadeType))
        return true;

    // Older diagnostic builds saw phantomData+0x96 == 3 for red-sign summons.
    return PhantomTypeBase(phantomType) == 3 && redKind == 3;
}

static bool IsRedInvaderRoute(int isPhantom, int phantomType, int redKind, int invadeType)
{
    if (isPhantom == 0)
        return false;

    // Do not let special entry routes collapse back into the generic red invader bucket.
    if (IsDragonSummonInvadeType(invadeType) ||
        IsForestHunterInvadeType(invadeType) ||
        IsGravelordBlueInvadeType(invadeType) ||
        IsDarkmoonBlueInvadeType(invadeType))
        return false;

    if (IsRedSummonRoute(isPhantom, phantomType, redKind, invadeType))
        return false;

    // ForceJoinBlack / DetectBlack hostile red routes get the black-text red-border style even if the
    // redKind byte is absent or ambiguous.
    if (IsRedHostileInvadeType(invadeType))
        return true;

    // Fallback from older builds: red bucket with redKind 0 is a true invasion.
    return PhantomTypeBase(phantomType) == 3 && redKind == 0;
}


static const int STICKY_ROUTE_NONE = 0;
static const int STICKY_ROUTE_SUNLIGHT = 1;
static const int STICKY_ROUTE_DRAGON = 2;
static const int STICKY_ROUTE_FOREST = 3;
static const int STICKY_ROUTE_GRAVELORD = 4;
static const int STICKY_ROUTE_DARKMOON = 5;
static const int STICKY_ROUTE_RED_SUMMON = 6;
static const int STICKY_ROUTE_RED_INVADER = 7;
static const int STICKY_ROUTE_WHITE_SUMMON = 8;
static const int STICKY_ROUTE_BLUE_GENERIC = 9;
static const int STICKY_ROUTE_HOST_LIVE_TYPE = 10;

struct StickyRouteInfo
{
    int kind = STICKY_ROUTE_NONE;
    uint64_t steamId = 0;
    std::string name;
    ULONGLONG lockTick = 0;
    ULONGLONG lastSeenTick = 0;
};

static StickyRouteInfo g_stickyRouteByPlayerNo[MAX_TRACKED_PLAYER_NO];

static std::unordered_map<std::string, StickyRouteInfo> g_stickyRouteByIdentityKey;
static const DWORD COMMITTED_STYLE_DROP_GRACE_MS = 0;

static const char* CommittedStyleKeyPrefixSteam()
{
    return "steam:";
}

static std::string FormatSteamIdKey(uint64_t steamId)
{
    if (steamId == 0)
        return std::string();

    char key[64];
    wsprintfA(key, "%s%I64u", CommittedStyleKeyPrefixSteam(), steamId);
    return std::string(key);
}

static std::string FormatPlayerNoKey(int playerNo)
{
    if (!IsValidPlayerNo(playerNo))
        return std::string();

    char key[32];
    wsprintfA(key, "pno:%d", playerNo);
    return std::string(key);
}

static void AddUniqueStyleKey(std::vector<std::string>& keys, const std::string& key)
{
    if (key.empty())
        return;

    for (size_t i = 0; i < keys.size(); ++i)
    {
        if (keys[i] == key)
            return;
    }

    keys.push_back(key);
}

static void CollectCommittedStyleKeys(const OverlayRow& row, std::vector<std::string>& keys)
{
    keys.clear();

    AddUniqueStyleKey(keys, FormatSteamIdKey(row.steamId));

    std::string nameKey = NormalizeNameKey(row.name);
    if (!nameKey.empty())
        AddUniqueStyleKey(keys, std::string("name:") + nameKey);

    std::string worldNameKey = NormalizeNameKey(row.worldName);
    if (!worldNameKey.empty())
        AddUniqueStyleKey(keys, std::string("name:") + worldNameKey);

    // PlayerNo is intentionally the lowest-quality key. It preserves the style
    // through brief Steam/name bridge churn, but identity/name keys prevent the
    // color from being tied only to one unstable WORLD row field.
    AddUniqueStyleKey(keys, FormatPlayerNoKey(row.playerNo));
}

static int CommittedStyleRank(int kind)
{
    switch (kind)
    {
    case STICKY_ROUTE_SUNLIGHT:
    case STICKY_ROUTE_DRAGON:
    case STICKY_ROUTE_FOREST:
    case STICKY_ROUTE_GRAVELORD:
    case STICKY_ROUTE_DARKMOON:
    case STICKY_ROUTE_RED_SUMMON:
    case STICKY_ROUTE_RED_INVADER:
        return 3;
    case STICKY_ROUTE_WHITE_SUMMON:
    case STICKY_ROUTE_BLUE_GENERIC:
        return 2;
    default:
        return 0;
    }
}

static bool PickBetterCommittedStyle(const StickyRouteInfo& candidate, StickyRouteInfo& best)
{
    if (candidate.kind == STICKY_ROUTE_NONE)
        return false;

    if (best.kind == STICKY_ROUTE_NONE ||
        CommittedStyleRank(candidate.kind) > CommittedStyleRank(best.kind) ||
        (CommittedStyleRank(candidate.kind) == CommittedStyleRank(best.kind) && candidate.lockTick < best.lockTick))
    {
        best = candidate;
        return true;
    }

    return false;
}

static StickyRouteInfo FindCommittedStyleForRow(const OverlayRow& row)
{
    StickyRouteInfo best;

    if (IsValidPlayerNo(row.playerNo))
        PickBetterCommittedStyle(g_stickyRouteByPlayerNo[row.playerNo], best);

    std::vector<std::string> keys;
    CollectCommittedStyleKeys(row, keys);

    for (size_t i = 0; i < keys.size(); ++i)
    {
        std::unordered_map<std::string, StickyRouteInfo>::const_iterator it = g_stickyRouteByIdentityKey.find(keys[i]);
        if (it != g_stickyRouteByIdentityKey.end())
            PickBetterCommittedStyle(it->second, best);
    }

    return best;
}

static void StoreCommittedStyleForRow(const OverlayRow& row, const StickyRouteInfo& info)
{
    if (info.kind == STICKY_ROUTE_NONE)
        return;

    if (IsValidPlayerNo(row.playerNo))
        g_stickyRouteByPlayerNo[row.playerNo] = info;

    std::vector<std::string> keys;
    CollectCommittedStyleKeys(row, keys);

    for (size_t i = 0; i < keys.size(); ++i)
        g_stickyRouteByIdentityKey[keys[i]] = info;
}

static bool RowKeepsCommittedStyleAlive(const OverlayRow& row)
{
    // Committed styles are phantom-entry styles. They should not survive through
    // load screens, returns home, or a player becoming a normal host/local row.
    // Host/local non-phantom rows get their own color directly and must not keep
    // a previous phantom style alive by matching the same name/playerNo.
    return row.isPhantom != 0;
}

static void ClearCommittedStyleCache(const char* reason)
{
    bool hadAny = !g_stickyRouteByIdentityKey.empty();

    for (int i = 0; i < MAX_TRACKED_PLAYER_NO; ++i)
    {
        if (g_stickyRouteByPlayerNo[i].kind != STICKY_ROUTE_NONE)
            hadAny = true;
        g_stickyRouteByPlayerNo[i] = StickyRouteInfo();
    }

    g_stickyRouteByIdentityKey.clear();

    if (hadAny)
    {
        char buf[256];
        wsprintfA(buf, "COMMITTED_STYLE_CLEAR reason=%s", reason ? reason : "unknown");
        WriteLogLine(buf);
    }
}

static int DetectCommittedStyleKindRaw(int isPhantom, int phantomType, int redKind, int invadeType, int vowType)
{
    if (isPhantom == 0)
        return STICKY_ROUTE_NONE;

    // Specific/signed routes first. These are entry-route roles, not generic covenant colors.
    if (IsSunlightSummonRoute(isPhantom, phantomType, invadeType, vowType))
        return STICKY_ROUTE_SUNLIGHT;
    if (IsDragonSummonRoute(isPhantom, invadeType))
        return STICKY_ROUTE_DRAGON;
    if (IsForestHunterRoute(isPhantom, invadeType))
        return STICKY_ROUTE_FOREST;
    if (IsGravelordRouteFull(isPhantom, phantomType, invadeType, vowType))
        return STICKY_ROUTE_GRAVELORD;
    if (IsDarkmoonRouteFull(isPhantom, phantomType, invadeType, vowType))
        return STICKY_ROUTE_DARKMOON;
    if (IsRedSummonRoute(isPhantom, phantomType, redKind, invadeType))
        return STICKY_ROUTE_RED_SUMMON;
    if (IsRedInvaderRoute(isPhantom, phantomType, redKind, invadeType))
        return STICKY_ROUTE_RED_INVADER;

    if (IsNormalWhiteSummonRoute(isPhantom, invadeType))
        return STICKY_ROUTE_WHITE_SUMMON;

    // Generic visible buckets are also worth committing so a temporarily stale
    // WORLD/PlayerParam poll cannot flash a live row gray. They remain upgradeable
    // if a more specific subtype is observed later, e.g. White -> Sunlight or
    // GenericBlue -> Gravelord/Darkmoon.
    switch (PhantomTypeBase(phantomType))
    {
    case 1:
        return STICKY_ROUTE_WHITE_SUMMON;
    case 2:
        return STICKY_ROUTE_BLUE_GENERIC;
    default:
        return STICKY_ROUTE_NONE;
    }
}

static bool IsMeaningfulOverlayName(const std::string& name)
{
    return !name.empty() && _stricmp(name.c_str(), "Unknown") != 0 && _stricmp(name.c_str(), "(unknown)") != 0;
}

static void UpdateCommittedStyleIdentity(StickyRouteInfo& info, const OverlayRow& row)
{
    if (info.steamId == 0 && row.steamId != 0)
        info.steamId = row.steamId;

    if (IsMeaningfulOverlayName(row.name))
        info.name = row.name;
}

static bool CommittedStyleHardMismatch(const StickyRouteInfo& info, const OverlayRow& row)
{
    // SteamID is the only hard identity key we trust enough to reset a committed
    // style while the same playerNo is still visible. Names can legitimately change
    // from playerParam character name to Steam persona once the bridge catches up.
    return info.steamId != 0 && row.steamId != 0 && info.steamId != row.steamId;
}

static bool ShouldUpgradeCommittedStyle(int oldKind, int newKind)
{
    if (newKind == STICKY_ROUTE_NONE)
        return false;

    if (oldKind == STICKY_ROUTE_NONE)
        return true;

    // Allow only generic -> more-specific upgrades. Never downgrade a committed
    // specific color because one later poll returned stale/blank route bytes.
    if (oldKind == STICKY_ROUTE_WHITE_SUMMON && newKind == STICKY_ROUTE_SUNLIGHT)
        return true;

    if (oldKind == STICKY_ROUTE_BLUE_GENERIC &&
        (newKind == STICKY_ROUTE_DARKMOON || newKind == STICKY_ROUTE_GRAVELORD))
        return true;

    // v70 bugfix: NormalWhite InvadeType is authoritative. A normal white sign
    // can temporarily look like the blue appearance bucket (phType=2), which used
    // to commit blue/darkmoon styling before the white route was considered.
    if ((oldKind == STICKY_ROUTE_BLUE_GENERIC || oldKind == STICKY_ROUTE_DARKMOON || oldKind == STICKY_ROUTE_GRAVELORD) &&
        (newKind == STICKY_ROUTE_WHITE_SUMMON || newKind == STICKY_ROUTE_SUNLIGHT))
        return true;

    return false;
}

static void ApplyStickyRouteClassification(OverlayRow& row)
{
    row.stickyRoute = STICKY_ROUTE_NONE;
    row.stickyRouteAgeMs = 0;

    // Do not apply phantom-entry committed styles to non-phantom rows.
    // This was the source of colors leaking through loading screens/returns: the
    // same playerNo/name could keep a previous phantom color alive after the
    // phantom had gone home or the local client returned to its own world.
    if (!RowKeepsCommittedStyleAlive(row))
        return;

    ULONGLONG now = GetTickCount64();

    StickyRouteInfo info = FindCommittedStyleForRow(row);

    if (CommittedStyleHardMismatch(info, row))
        info = StickyRouteInfo();

    int current = DetectCommittedStyleKindRaw(row.isPhantom, row.phantomType, row.redKind, row.invadeType, row.vowType);
    if (ShouldUpgradeCommittedStyle(info.kind, current))
    {
        info.kind = current;
        info.lockTick = now;
    }

    if (info.kind == STICKY_ROUTE_NONE)
        return;

    info.lastSeenTick = now;
    UpdateCommittedStyleIdentity(info, row);
    StoreCommittedStyleForRow(row, info);

    row.stickyRoute = info.kind;
    row.stickyRouteAgeMs = (info.lockTick != 0) ? (now - info.lockTick) : 0;

    // Keep old callers/debug JSON sane. This does not claim to discover covenant
    // globally; it only preserves a style we already observed on this live row.
    if (info.kind == STICKY_ROUTE_SUNLIGHT && row.vowType != 3)
        row.vowType = 3;
}

static void PruneCommittedStyleCacheForVisibleRows(const std::vector<OverlayRow>& rows)
{
    bool liveByPlayerNo[MAX_TRACKED_PLAYER_NO] = {};
    std::unordered_set<std::string> liveKeys;
    bool anyLivePhantomStyleRow = false;

    for (size_t i = 0; i < rows.size(); ++i)
    {
        if (!RowKeepsCommittedStyleAlive(rows[i]))
            continue;

        anyLivePhantomStyleRow = true;

        if (IsValidPlayerNo(rows[i].playerNo))
            liveByPlayerNo[rows[i].playerNo] = true;

        std::vector<std::string> keys;
        CollectCommittedStyleKeys(rows[i], keys);
        for (size_t k = 0; k < keys.size(); ++k)
            liveKeys.insert(keys[k]);
    }

    if (!anyLivePhantomStyleRow)
    {
        ClearCommittedStyleCache("no_live_phantom_rows");
        return;
    }

    // No grace period here. The color lock is supposed to last exactly as long
    // as the phantom/name stays on the roster. A grace period was useful for
    // one-frame hiccups, but it also carried phantom colors across loading
    // screens and returns home. If the row drops, the commitment drops.
    for (int playerNo = 0; playerNo < MAX_TRACKED_PLAYER_NO; ++playerNo)
    {
        if (!liveByPlayerNo[playerNo] && g_stickyRouteByPlayerNo[playerNo].kind != STICKY_ROUTE_NONE)
            g_stickyRouteByPlayerNo[playerNo] = StickyRouteInfo();
    }

    for (std::unordered_map<std::string, StickyRouteInfo>::iterator it = g_stickyRouteByIdentityKey.begin(); it != g_stickyRouteByIdentityKey.end(); )
    {
        if (liveKeys.find(it->first) == liveKeys.end())
        {
            std::unordered_map<std::string, StickyRouteInfo>::iterator dead = it;
            ++it;
            g_stickyRouteByIdentityKey.erase(dead);
        }
        else
            ++it;
    }
}


static bool IsRecognizedLiveChrTeam(int chrType, int teamType)
{
    if (chrType < 0 || teamType < 0)
        return false;

    if ((chrType == 0 && teamType == 1) || (chrType == 8 && teamType == 4))
        return true; // human / hollow host appearance
    if (chrType == 1 && teamType == 2)
        return true; // white / sunlight phantom appearance
    if (chrType == 2 && (teamType == 16 || teamType == 3))
        return true; // black/red phantom appearance. TeamType 16 is DS-Gadget's PTDE value; 3 is table fallback.
    if (chrType == 2 && teamType == 17)
        return true; // blue-route appearance bucket: Forest/Darkmoon share this in DS-Gadget.
    if (chrType == 2 && teamType == 18)
        return true; // Path of the Dragon appearance bucket

    return false;
}

static int StyleKindFromLiveChrTeam(int chrType, int teamType, int invadeType, int vowType)
{
    if (!IsRecognizedLiveChrTeam(chrType, teamType))
        return STICKY_ROUTE_NONE;

    if ((chrType == 0 && teamType == 1) || (chrType == 8 && teamType == 4))
        return STICKY_ROUTE_HOST_LIVE_TYPE;

    if (chrType == 1 && teamType == 2)
        return IsSunlightVowType(vowType) ? STICKY_ROUTE_SUNLIGHT : STICKY_ROUTE_WHITE_SUMMON;

    if (chrType == 2 && (teamType == 16 || teamType == 3))
    {
        // A normal red sign/red summon naturally uses the black phantom Chr/Team bucket.
        // Do not let the live Chr/Team bucket collapse red signs into red-eye invaders.
        if (IsNormalBlackSummonInvadeType(invadeType))
            return STICKY_ROUTE_RED_SUMMON;
        return STICKY_ROUTE_RED_INVADER;
    }

    if (chrType == 2 && teamType == 17)
    {
        // DS-Gadget notes Forest Hunter and Darkmoon share this Chr/Team pair, so use
        // InvadeType when it is available. Otherwise fall back to generic blue styling
        // rather than inventing a covenant/route identity.
        if (IsForestHunterInvadeType(invadeType))
            return STICKY_ROUTE_FOREST;
        if (IsGravelordBlueInvadeType(invadeType))
            return STICKY_ROUTE_GRAVELORD;
        if (IsDarkmoonBlueInvadeType(invadeType))
            return STICKY_ROUTE_DARKMOON;
        return STICKY_ROUTE_BLUE_GENERIC;
    }

    if (chrType == 2 && teamType == 18)
        return STICKY_ROUTE_DRAGON;

    return STICKY_ROUTE_NONE;
}

static int LiveChrTeamStyleKindForRow(const OverlayRow& row)
{
    return StyleKindFromLiveChrTeam(row.chrType, row.teamType, row.invadeType, row.vowType);
}

static int LiveChrTeamStyleKindForWorldRow(const WorldActorRow& row)
{
    return StyleKindFromLiveChrTeam(row.chrType, row.teamType, row.invadeType, row.vowType);
}

static bool LiveChrTeamStyleIs(const OverlayRow& row, int kind)
{
    int liveKind = LiveChrTeamStyleKindForRow(row);
    return liveKind != STICKY_ROUTE_NONE && liveKind == kind;
}

static bool HasLiveChrTeamStyleOverride(const OverlayRow& row)
{
    return LiveChrTeamStyleKindForRow(row) != STICKY_ROUTE_NONE;
}

static const char* RoleTextFromWorldRow(const WorldActorRow& w)
{
    int liveKind = LiveChrTeamStyleKindForWorldRow(w);
    if (liveKind == STICKY_ROUTE_HOST_LIVE_TYPE)
        return "Host";
    if (liveKind == STICKY_ROUTE_SUNLIGHT)
        return "SunlightSummon";
    if (liveKind == STICKY_ROUTE_WHITE_SUMMON)
        return "WhiteSummon";
    if (liveKind == STICKY_ROUTE_DRAGON)
        return "DragonSummon";
    if (liveKind == STICKY_ROUTE_FOREST)
        return "ForestHunter";
    if (liveKind == STICKY_ROUTE_GRAVELORD)
        return "GravelordServant";
    if (liveKind == STICKY_ROUTE_DARKMOON)
        return "DarkmoonInvader";
    if (liveKind == STICKY_ROUTE_BLUE_GENERIC)
        return "BlueRoute";
    if (liveKind == STICKY_ROUTE_RED_SUMMON)
        return "RedSummon";
    if (liveKind == STICKY_ROUTE_RED_INVADER)
        return "RedInvader";

    if (w.isPhantom == 0)
        return "Host";

    // Entry-route roles first. Do not classify by covenant membership alone.
    if (IsSunlightSummonRoute(w.isPhantom, w.phantomType, w.invadeType, w.vowType))
        return "SunlightSummon";
    if (IsNormalWhiteSummonRoute(w.isPhantom, w.invadeType))
        return "WhiteSummon";
    if (IsDragonSummonRoute(w.isPhantom, w.invadeType))
        return "DragonSummon";
    if (IsForestHunterRoute(w.isPhantom, w.invadeType))
        return "ForestHunter";
    if (IsGravelordRouteFull(w.isPhantom, w.phantomType, w.invadeType, w.vowType))
        return "GravelordServant";
    if (IsDarkmoonRouteFull(w.isPhantom, w.phantomType, w.invadeType, w.vowType))
        return "DarkmoonInvader";
    if (IsRedSummonRoute(w.isPhantom, w.phantomType, w.redKind, w.invadeType))
        return "RedSummon";
    if (IsRedInvaderRoute(w.isPhantom, w.phantomType, w.redKind, w.invadeType))
        return "RedInvader";

    switch (PhantomTypeBase(w.phantomType))
    {
    case 1:
        return "WhiteSummon";
    case 2:
        return "BlueRoute";
    case 3:
        return "Red";
    default:
        return "Phantom";
    }
}

static bool IsInvaderWorldRow(const OverlayRow& row)
{
    int liveKind = LiveChrTeamStyleKindForRow(row);
    if (liveKind != STICKY_ROUTE_NONE)
        return liveKind == STICKY_ROUTE_RED_INVADER;

    if (row.stickyRoute == STICKY_ROUTE_RED_SUMMON ||
        IsRedSummonRoute(row.isPhantom, row.phantomType, row.redKind, row.invadeType))
        return false;

    return row.stickyRoute == STICKY_ROUTE_RED_INVADER ||
        IsRedInvaderRoute(row.isPhantom, row.phantomType, row.redKind, row.invadeType);
}

static bool IsRedSummonWorldRow(const OverlayRow& row)
{
    int liveKind = LiveChrTeamStyleKindForRow(row);
    if (liveKind != STICKY_ROUTE_NONE)
        return liveKind == STICKY_ROUTE_RED_SUMMON;

    return row.stickyRoute == STICKY_ROUTE_RED_SUMMON ||
        IsRedSummonRoute(row.isPhantom, row.phantomType, row.redKind, row.invadeType);
}

static bool IsDragonSummonWorldRow(const OverlayRow& row)
{
    int liveKind = LiveChrTeamStyleKindForRow(row);
    if (liveKind != STICKY_ROUTE_NONE)
        return liveKind == STICKY_ROUTE_DRAGON;

    return row.stickyRoute == STICKY_ROUTE_DRAGON ||
        IsDragonSummonRoute(row.isPhantom, row.invadeType);
}

static bool IsGravelordBlueWorldRow(const OverlayRow& row)
{
    int liveKind = LiveChrTeamStyleKindForRow(row);
    if (liveKind != STICKY_ROUTE_NONE)
        return liveKind == STICKY_ROUTE_GRAVELORD;

    return row.stickyRoute == STICKY_ROUTE_GRAVELORD ||
        IsGravelordRouteFull(row.isPhantom, row.phantomType, row.invadeType, row.vowType);
}

static bool IsDarkmoonBlueWorldRow(const OverlayRow& row)
{
    int liveKind = LiveChrTeamStyleKindForRow(row);
    if (liveKind != STICKY_ROUTE_NONE)
        return liveKind == STICKY_ROUTE_DARKMOON;

    return row.stickyRoute == STICKY_ROUTE_DARKMOON ||
        IsDarkmoonRouteFull(row.isPhantom, row.phantomType, row.invadeType, row.vowType);
}

static bool IsGenericBlueAppearanceWorldRow(const OverlayRow& row)
{
    int liveKind = LiveChrTeamStyleKindForRow(row);
    if (liveKind != STICKY_ROUTE_NONE)
        return liveKind == STICKY_ROUTE_BLUE_GENERIC;

    return row.stickyRoute == STICKY_ROUTE_BLUE_GENERIC ||
        (IsBlueAppearanceRoute(row.isPhantom, row.phantomType, row.invadeType) &&
            !IsGravelordBlueWorldRow(row) &&
            !IsDarkmoonBlueWorldRow(row));
}

static bool IsSunlightSummonWorldRow(const OverlayRow& row)
{
    int liveKind = LiveChrTeamStyleKindForRow(row);
    if (liveKind != STICKY_ROUTE_NONE)
        return liveKind == STICKY_ROUTE_SUNLIGHT;

    return row.stickyRoute == STICKY_ROUTE_SUNLIGHT ||
        IsSunlightSummonRoute(row.isPhantom, row.phantomType, row.invadeType, row.vowType);
}

static bool IsWhiteSummonWorldRow(const OverlayRow& row)
{
    int liveKind = LiveChrTeamStyleKindForRow(row);
    if (liveKind != STICKY_ROUTE_NONE)
        return liveKind == STICKY_ROUTE_WHITE_SUMMON;

    return row.stickyRoute == STICKY_ROUTE_WHITE_SUMMON ||
        (IsNormalWhiteSummonRoute(row.isPhantom, row.invadeType) && !IsSunlightSummonWorldRow(row)) ||
        (PhantomTypeBase(row.phantomType) == 1 && !IsSunlightSummonWorldRow(row));
}

static bool IsForestHunterWorldRow(const OverlayRow& row)
{
    int liveKind = LiveChrTeamStyleKindForRow(row);
    if (liveKind != STICKY_ROUTE_NONE)
        return liveKind == STICKY_ROUTE_FOREST;

    return row.stickyRoute == STICKY_ROUTE_FOREST ||
        IsForestHunterRoute(row.isPhantom, row.invadeType);
}

static COLORREF ColorForWorldRow(const OverlayRow& row)
{
    int liveKind = LiveChrTeamStyleKindForRow(row);
    if (liveKind == STICKY_ROUTE_HOST_LIVE_TYPE)
        return RGB(255, 165, 60);      // host/human/hollow live type: orange text, black border

    if (IsSunlightSummonWorldRow(row))
        return RGB(255, 220, 40);      // Way of Sunlight white summon: yellow text, black border
    if (IsDragonSummonWorldRow(row))
        return RGB(210, 180, 120);     // Path of the Dragon summon: tan text, black border
    if (IsForestHunterWorldRow(row))
        return RGB(0, 0, 0);           // Cat Ring / Forest Hunter: black text, cyan border
    if (IsGravelordBlueWorldRow(row))
        return RGB(0, 0, 0);           // Gravelord Servant: black text, purple border
    if (IsDarkmoonBlueWorldRow(row))
        return RGB(0, 0, 0);           // Darkmoon: black text, blue border
    if (IsRedSummonWorldRow(row))
        return RGB(255, 70, 70);       // red summon: red text, black border
    if (IsInvaderWorldRow(row))
        return RGB(0, 0, 0);           // red invader: black text, red border
    if (IsWhiteSummonWorldRow(row))
        return RGB(245, 245, 245);     // normal white summon: white text, black border

    if (row.isPhantom == 0)
        return RGB(255, 165, 60);      // host: orange text, black border

    switch (PhantomTypeBase(row.phantomType))
    {
    case 1:
        return RGB(245, 245, 245);     // normal white summon: white text, black border
    case 2:
        return RGB(0, 0, 0);           // unknown blue route: black text, blue border fallback
    case 3:
        return RGB(255, 70, 70);       // uncertain red route: red text, black border
    default:
        return RGB(180, 180, 180);     // unknown phantom role
    }
}
static void LearnIdentityFromP2P(int playerNo, uint64_t steamId);

static bool GetLocalSteamNode(const std::unordered_map<uint64_t, SteamNodeInfo>& nodesById, SteamNodeInfo& out)
{
    for (std::unordered_map<uint64_t, SteamNodeInfo>::const_iterator it = nodesById.begin(); it != nodesById.end(); ++it)
    {
        if (it->second.isLocal && it->second.steamId != 0)
        {
            out = it->second;
            return true;
        }
    }

    return false;
}


static bool AttachPingInfoToRow(OverlayRow& row, const PingInfo& ping)
{
    if (ping.ping < 0)
        return false;

    row.hasPing = true;
    row.status = ping.status;
    row.cid = ping.cid;
    row.ping = ping.ping;
    row.connection = ping.connection;
    return true;
}

static bool AttachPingFromSteamNode(OverlayRow& row, const SteamNodeInfo& node)
{
    if (node.hasPing)
        return AttachPingInfoToRow(row, node.ping);

    PingInfo cachedPing;
    ZeroMemory(&cachedPing, sizeof(cachedPing));

    if (FindCachedPingBySteamId(node.steamId, cachedPing))
        return AttachPingInfoToRow(row, cachedPing);

    if (FindCachedPingByName(node.name, cachedPing))
        return AttachPingInfoToRow(row, cachedPing);

    return false;
}

static bool NamesEqualNoCase(const std::string& a, const std::string& b)
{
    if (a.empty() || b.empty())
        return false;

    if (a == "Unknown" || b == "Unknown" || a == "(unknown)" || b == "(unknown)")
        return false;

    return lstrcmpiA(a.c_str(), b.c_str()) == 0;
}

static bool BindRemoteRowSteamIdByDisplayedName(OverlayRow& row, const std::unordered_map<uint64_t, SteamNodeInfo>& nodesById)
{
    // Client-side host rows can miss the normal playerNo->SteamID bridge.
    // When that happens v60 could still show cached ping by name, but true-ping
    // could not attach because row.steamId stayed 0 (or worse, a transient local ID).
    // If this is a remote row, bind the row to a non-local Steam node whose persona
    // name matches the visible WORLD/playerParam name.
    if (row.isLocal)
        return false;

    bool needsBinding = (row.steamId == 0);
    if (g_localSteamId != 0 && row.steamId == g_localSteamId)
        needsBinding = true;

    if (!needsBinding)
        return false;

    for (std::unordered_map<uint64_t, SteamNodeInfo>::const_iterator it = nodesById.begin(); it != nodesById.end(); ++it)
    {
        const SteamNodeInfo& node = it->second;
        if (node.steamId == 0 || node.isLocal)
            continue;
        if (g_localSteamId != 0 && node.steamId == g_localSteamId)
            continue;

        if (NamesEqualNoCase(row.name, node.name) || NamesEqualNoCase(row.worldName, node.name))
        {
            uint64_t oldSteamId = row.steamId;
            row.steamId = node.steamId;
            if (!node.name.empty() && node.name != "(unknown)")
            {
                row.name = node.name;
                row.hasName = true;
                g_nameCacheBySteamId[node.steamId] = node.name;
            }
            if (g_truePingDebug)
            {
                WriteLogf(
                    "ROW_ID_NAME_BIND slot=%s pno=%d old=%08X%08X new=%08X%08X name=%s world=%s",
                    row.slotName ? row.slotName : "?",
                    row.playerNo,
                    (DWORD)(oldSteamId >> 32),
                    (DWORD)(oldSteamId & 0xFFFFFFFF),
                    (DWORD)(row.steamId >> 32),
                    (DWORD)(row.steamId & 0xFFFFFFFF),
                    row.name.c_str(),
                    row.worldName.c_str()
                );
            }
            return true;
        }
    }

    return false;
}

static bool AttachPingByDisplayedName(OverlayRow& row, const std::unordered_map<uint64_t, SteamNodeInfo>& nodesById)
{
    // Even when cached ping is already present, still try to bind missing/incorrect
    // remote SteamID by name so true-ping can attach on the next ApplyTruePing pass.
    BindRemoteRowSteamIdByDisplayedName(row, nodesById);

    if (row.hasPing)
        return true;

    for (std::unordered_map<uint64_t, SteamNodeInfo>::const_iterator it = nodesById.begin(); it != nodesById.end(); ++it)
    {
        const SteamNodeInfo& node = it->second;

        if (NamesEqualNoCase(row.name, node.name) || NamesEqualNoCase(row.worldName, node.name))
        {
            if (!row.isLocal && node.steamId != 0 && !node.isLocal && (g_localSteamId == 0 || node.steamId != g_localSteamId))
            {
                row.steamId = node.steamId;
                g_nameCacheBySteamId[node.steamId] = node.name;
            }
            return AttachPingFromSteamNode(row, node);
        }
    }

    PingInfo cachedPing;
    ZeroMemory(&cachedPing, sizeof(cachedPing));

    if (FindCachedPingByName(row.name, cachedPing) || FindCachedPingByName(row.worldName, cachedPing))
        return AttachPingInfoToRow(row, cachedPing);

    return false;
}

static void LearnLocalSelfIdentity(const std::vector<WorldActorRow>& worldRows, const std::unordered_map<uint64_t, SteamNodeInfo>& nodesById)
{
    SteamNodeInfo local;
    ZeroMemory(&local.ping, sizeof(local.ping));

    if (!GetLocalSteamNode(nodesById, local))
        return;

    for (size_t i = 0; i < worldRows.size(); i++)
    {
        const WorldActorRow& w = worldRows[i];
        if (!w.valid || w.slotIndex != 0 || !IsValidPlayerNo(w.playerNo))
            continue;

        LearnIdentityFromP2P(w.playerNo, local.steamId);
        if (!local.name.empty() && local.name != "(unknown)")
            g_nameCacheBySteamId[local.steamId] = local.name;
        return;
    }
}

static std::vector<OverlayRow> BuildOverlayRows(
    const std::vector<WorldActorRow>& worldRows,
    const std::unordered_map<uint64_t, SteamNodeInfo>& nodesById
)
{
    std::vector<OverlayRow> rows;
    ULONGLONG now = GetTickCount64();

    for (size_t i = 0; i < worldRows.size(); i++)
    {
        const WorldActorRow& w = worldRows[i];

        if (!w.valid)
            continue;

        if (!IsValidPlayerNo(w.playerNo))
            continue;

        bool isLocal = (w.slotIndex == 0);
        if (g_hideLocal && isLocal)
            continue;

        PlayerIdentity id;
        bool hasIdentity = SnapshotIdentityForPlayerNo(w.playerNo, id);

        if (!hasIdentity && !g_showUnknownWorldRows)
            continue;

        OverlayRow row;

        row.slotName = w.slotName;
        row.slotIndex = w.slotIndex;
        row.chr = w.chr;
        row.playerNo = w.playerNo;
        row.isLocal = isLocal;
        row.isPhantom = w.isPhantom;
        row.phantomType = w.phantomType;
        row.redKind = w.redKind;
        row.invadeType = w.invadeType;
        row.vowType = w.vowType;
        row.chrType = w.chrType;
        row.teamType = w.teamType;
        row.playerParamChrType = w.playerParamChrType;
        row.steamId = hasIdentity ? id.steamId : 0;
        row.status = -1;
        row.cid = -1;
        row.ping = -1;
        row.hasTruePing = false;
        row.truePing = -1;
        row.trueRtt = -1;
        row.hasHp = w.hasHp;
        row.hp = w.hp;
        row.hpMax = w.hpMax;
        row.hpCurrentOffset = w.hpCurrentOffset;
        row.hpMaxOffset = w.hpMaxOffset;
        row.hpOneUntilTick = 0;   // set below from the latched 1HP-flash map (g_oneHpUntilByChr), never re-derived here
        row.connection = 0;
        row.learnedAgeMs = hasIdentity ? (now - id.lastSeenTick) : 0;
        row.stickyRoute = STICKY_ROUTE_NONE;
        row.stickyRouteAgeMs = 0;
        row.worldName = w.inGameName;
        row.name = w.inGameName;
        row.hasName = !row.name.empty();
        row.hasPing = false;

        // For the local/self row, prefer the local Steam node persona name.
        // The WORLD playerParam name is the character name, which is useful as worldName/debug,
        // but Dasmins' OBS bridge should display the same Steam-name style used for phantoms.
        if (isLocal)
        {
            SteamNodeInfo localNode;
            ZeroMemory(&localNode.ping, sizeof(localNode.ping));
            if (GetLocalSteamNode(nodesById, localNode))
            {
                if (!localNode.name.empty() && localNode.name != "(unknown)")
                {
                    row.name = localNode.name;
                    row.hasName = true;
                }
                if (localNode.steamId != 0)
                {
                    row.steamId = localNode.steamId;
                    g_nameCacheBySteamId[localNode.steamId] = localNode.name;
                }
                AttachPingFromSteamNode(row, localNode);
            }
        }

        if (hasIdentity)
        {
            std::unordered_map<uint64_t, SteamNodeInfo>::const_iterator nodeIt = nodesById.find(id.steamId);
            if (nodeIt != nodesById.end())
            {
                const SteamNodeInfo& node = nodeIt->second;
                // Prefer the Steam persona name over playerParam/worldName for every mapped row.
                // playerParam +0xA0 is often the character name, which is wrong for host display.
                if (!node.name.empty() && node.name != "(unknown)")
                {
                    row.name = node.name;
                    row.hasName = true;
                }

                AttachPingFromSteamNode(row, node);
            }
            else
            {
                std::unordered_map<uint64_t, std::string>::const_iterator cachedName = g_nameCacheBySteamId.find(id.steamId);
                if (cachedName != g_nameCacheBySteamId.end())
                {
                    // Cached Steam persona also beats playerParam/worldName.
                    if (!cachedName->second.empty() && cachedName->second != "(unknown)")
                    {
                        row.name = cachedName->second;
                        row.hasName = true;
                    }
                }
            }
        }

        // P2P identity can be missing on clients. Since playerParam +0xA0 now gives
        // the displayed name, use Steam-node name matching as a fallback for cached ping.
        AttachPingByDisplayedName(row, nodesById);

        if (row.name.empty())
        {
            char fallback[128];
            lstrcpyA(fallback, "Unknown");
            row.name = fallback;
        }

        ApplyStickyRouteClassification(row);

        rows.push_back(row);
    }

    // Committed name style is roster-lifetime based: once a visible phantom proves
    // its color, keep it only until that phantom row/name drops. Do not carry it
    // across loading screens, returns home, or host/local rows with the same name.
    PruneCommittedStyleCacheForVisibleRows(rows);

    std::sort(rows.begin(), rows.end(), [](const OverlayRow& a, const OverlayRow& b) {
        if (a.isLocal != b.isLocal)
            return a.isLocal > b.isLocal;
        if (a.playerNo != b.playerNo)
            return a.playerNo < b.playerNo;
        return a.slotIndex < b.slotIndex;
        });

    return rows;
}

static void HexBytesForDump(uintptr_t address, int byteCount, char* out, int outSize)
{
    if (!out || outSize <= 0)
        return;

    out[0] = 0;
    if (!LooksLikePointer(address) || byteCount <= 0)
        return;

    BYTE bytes[128];
    if (byteCount > (int)sizeof(bytes))
        byteCount = (int)sizeof(bytes);

    if (!SafeReadBytes(address, bytes, byteCount))
        return;

    static const char* hex = "0123456789ABCDEF";
    int pos = 0;
    for (int i = 0; i < byteCount && pos + 4 < outSize; i++)
    {
        BYTE b = bytes[i];
        out[pos++] = hex[(b >> 4) & 0xF];
        out[pos++] = hex[b & 0xF];
        if (i + 1 < byteCount)
            out[pos++] = ' ';
    }
    out[pos] = 0;
}


static void HexBytesLimited(const BYTE* data, uint32_t size, char* out, int outSize);

static const char* MctpKindText(uint16_t kind)
{
    switch (kind)
    {
    case MCTP_HELLO: return "HELLO";
    case MCTP_HELLO_ACK: return "HELLO_ACK";
    case MCTP_PING: return "PING";
    case MCTP_PONG: return "PONG";
    default: return "UNKNOWN";
    }
}

static uint64_t QpcNow()
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (uint64_t)now.QuadPart;
}

static int QpcDeltaMs(uint64_t newer, uint64_t older)
{
    if (g_qpcFrequency.QuadPart <= 0 || newer < older)
        return -1;
    uint64_t delta = newer - older;
    return (int)((delta * 1000ULL) / (uint64_t)g_qpcFrequency.QuadPart);
}

static void EnableTruePingTimerPeriod()
{
    if (!g_truePingUseHighResTimer || g_truePingTimerPeriodSet)
        return;

    HMODULE winmm = LoadLibraryA("winmm.dll");
    if (!winmm)
    {
        if (g_truePingDebug)
            WriteLogLine("TRUEPING timer: winmm.dll unavailable; using normal scheduler timer.");
        return;
    }

    g_timeBeginPeriodFn = (TimePeriodFn)GetProcAddress(winmm, "timeBeginPeriod");
    g_timeEndPeriodFn = (TimePeriodFn)GetProcAddress(winmm, "timeEndPeriod");
    if (!g_timeBeginPeriodFn || !g_timeEndPeriodFn)
    {
        if (g_truePingDebug)
            WriteLogLine("TRUEPING timer: timeBeginPeriod/timeEndPeriod unavailable; using normal scheduler timer.");
        return;
    }

    UINT res = g_timeBeginPeriodFn(1);
    if (res == 0)
    {
        g_truePingTimerPeriodSet = true;
        if (g_truePingDebug)
            WriteLogLine("TRUEPING timer: enabled 1ms scheduler period.");
    }
    else if (g_truePingDebug)
    {
        WriteLogf("TRUEPING timer: timeBeginPeriod(1) failed res=%u", res);
    }
}

static void DisableTruePingTimerPeriod()
{
    if (g_truePingTimerPeriodSet && g_timeEndPeriodFn)
    {
        g_timeEndPeriodFn(1);
        g_truePingTimerPeriodSet = false;
        if (g_truePingDebug)
            WriteLogLine("TRUEPING timer: restored scheduler period.");
    }
}

static int ComputeTruePingDisplayValue(TruePingPeerInfo& info, int rawPingMs)
{
    if (rawPingMs < 0)
        return rawPingMs;

    int window = g_truePingBestWindow;
    if (window < 1) window = 1;
    if (window > 16) window = 16;

    info.sampleRing[info.sampleRingIndex % 16] = rawPingMs;
    info.sampleRingIndex = (info.sampleRingIndex + 1) % 16;
    if (info.sampleRingCount < 16)
        info.sampleRingCount++;

    if (g_truePingDisplayMode == 2 && window > 1)
    {
        int count = info.sampleRingCount < window ? info.sampleRingCount : window;
        int best = rawPingMs;
        for (int i = 0; i < count; i++)
        {
            int idx = (info.sampleRingIndex - 1 - i + 16) % 16;
            int v = info.sampleRing[idx];
            if (v >= 0 && v < best)
                best = v;
        }
        return best;
    }

    if (g_truePingDisplayMode == 1 && g_truePingSmoothWeight > 1 && info.sampleCount > 0)
    {
        int oldDisplay = info.displayPingMs;
        return ((oldDisplay * (g_truePingSmoothWeight - 1)) + rawPingMs + (g_truePingSmoothWeight / 2)) / g_truePingSmoothWeight;
    }

    return rawPingMs;
}

static bool ResolveSteamNetworking(bool logIt)
{
    if (g_steamNetworkingIface && g_steamSendP2PPacket && g_steamReadP2PPacket)
        return true;

    HMODULE steamApi = GetModuleHandleA("steam_api.dll");
    if (!steamApi)
    {
        if (logIt)
            WriteLogLine("TRUEPING resolve failed: steam_api.dll not loaded yet.");
        return false;
    }

    BYTE* thunk = (BYTE*)steamApi + 0x2F70;
    BYTE first = 0;
    __try { first = thunk[0]; }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (logIt) WriteLogLine("TRUEPING resolve failed: could not read steam_api.dll+2F70.");
        return false;
    }

    if (first != 0xA1 && logIt)
        WriteLogf("TRUEPING warning: steam_api.dll+2F70 first byte is %02X, expected A1 from MPChan notes. Trying anyway.", first);

    SteamNetworkingThunkFn thunkFn = (SteamNetworkingThunkFn)thunk;
    void* iface = NULL;
    __try { iface = thunkFn(); }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (logIt) WriteLogLine("TRUEPING resolve failed: SteamNetworking thunk call crashed.");
        return false;
    }

    if (!LooksLikePointer((uintptr_t)iface))
    {
        if (logIt) WriteLogf("TRUEPING resolve failed: SteamNetworking iface pointer invalid: %08X", (DWORD)(uintptr_t)iface);
        return false;
    }

    uintptr_t* vtbl = NULL;
    __try { vtbl = *(uintptr_t**)iface; }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (logIt) WriteLogLine("TRUEPING resolve failed: could not read SteamNetworking vtable.");
        return false;
    }

    if (!LooksLikePointer((uintptr_t)vtbl))
    {
        if (logIt) WriteLogf("TRUEPING resolve failed: SteamNetworking vtable invalid: %08X", (DWORD)(uintptr_t)vtbl);
        return false;
    }

    SteamSendP2PPacketFn sendFn = NULL;
    SteamIsP2PPacketAvailableFn availFn = NULL;
    SteamReadP2PPacketFn readFn = NULL;
    __try
    {
        sendFn = (SteamSendP2PPacketFn)vtbl[0];
        availFn = (SteamIsP2PPacketAvailableFn)vtbl[1];
        readFn = (SteamReadP2PPacketFn)vtbl[2];
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        if (logIt) WriteLogLine("TRUEPING resolve failed: could not read SteamNetworking vtable slots.");
        return false;
    }

    if (!LooksLikePointer((uintptr_t)sendFn) || !LooksLikePointer((uintptr_t)readFn))
    {
        if (logIt) WriteLogf("TRUEPING resolve failed: bad vtable funcs send=%08X avail=%08X read=%08X", (DWORD)(uintptr_t)sendFn, (DWORD)(uintptr_t)availFn, (DWORD)(uintptr_t)readFn);
        return false;
    }

    g_steamNetworkingIface = iface;
    g_steamSendP2PPacket = sendFn;
    g_steamIsP2PPacketAvailable = availFn;
    g_steamReadP2PPacket = readFn;

    if (logIt)
        WriteLogf("TRUEPING resolved steam_api=%08X thunk=%08X iface=%08X vtbl=%08X send=%08X avail=%08X read=%08X channel=%d sendType=%d", (DWORD)(uintptr_t)steamApi, (DWORD)(uintptr_t)thunk, (DWORD)(uintptr_t)iface, (DWORD)(uintptr_t)vtbl, (DWORD)(uintptr_t)sendFn, (DWORD)(uintptr_t)availFn, (DWORD)(uintptr_t)readFn, g_truePingChannel, g_truePingSendType);
    return true;
}

static bool SendMctpPacket(uint64_t targetSteamId, uint16_t kind, uint32_t nonce, uint64_t qpc)
{
    if (!g_truePingEnabled || !g_truePingSendEnabled || targetSteamId == 0 || !ResolveSteamNetworking(false))
        return false;

    MctdePingPacket pkt;
    ZeroMemory(&pkt, sizeof(pkt));
    pkt.magic = MCTP_MAGIC;
    pkt.version = MCTP_VERSION;
    pkt.kind = kind;
    pkt.nonce = nonce;
    pkt.senderSteamId = 0;
    pkt.qpc = qpc;

    if (g_truePingVerbose)
        WriteLogf("TRUEPING_PRE_SEND kind=%s target=%08X%08X nonce=%u ch=%d type=%d iface=%08X send=%08X", MctpKindText(kind), (DWORD)(targetSteamId >> 32), (DWORD)(targetSteamId & 0xFFFFFFFF), nonce, g_truePingChannel, g_truePingSendType, (DWORD)(uintptr_t)g_steamNetworkingIface, (DWORD)(uintptr_t)g_steamSendP2PPacket);

    bool ok = false;
    __try { ok = g_steamSendP2PPacket(g_steamNetworkingIface, targetSteamId, &pkt, (uint32_t)sizeof(pkt), g_truePingSendType, g_truePingChannel) ? true : false; }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        WriteLogf("TRUEPING_SEND exception target=%08X%08X kind=%s", (DWORD)(targetSteamId >> 32), (DWORD)(targetSteamId & 0xFFFFFFFF), MctpKindText(kind));
        return false;
    }

    if (g_truePingVerbose || !ok)
    {
        LONG seq = InterlockedIncrement(&g_truePingSeq);
        if (g_truePingVerbose || !ok)
            WriteLogf("TRUEPING_SEND seq=%ld kind=%s target=%08X%08X nonce=%u ok=%d ch=%d type=%d", seq, MctpKindText(kind), (DWORD)(targetSteamId >> 32), (DWORD)(targetSteamId & 0xFFFFFFFF), nonce, ok ? 1 : 0, g_truePingChannel, g_truePingSendType);
    }
    return ok;
}

static void MarkTruePingHandshake(uint64_t steamId, bool ackSeen)
{
    if (!g_truePingLockReady || steamId == 0)
        return;
    ULONGLONG now = GetTickCount64();
    EnterCriticalSection(&g_truePingLock);
    TruePingPeerInfo& info = g_truePingBySteamId[steamId];
    bool wasHandshaken = info.handshaken;
    info.handshaken = true;
    info.lastSeenTick = now;
    LeaveCriticalSection(&g_truePingLock);
    if (g_truePingDebug && (!wasHandshaken || ackSeen))
        WriteLogf("TRUEPING_HANDSHAKE steam=%08X%08X ack=%d was=%d", (DWORD)(steamId >> 32), (DWORD)(steamId & 0xFFFFFFFF), ackSeen ? 1 : 0, wasHandshaken ? 1 : 0);
}

static void HandleMctpPacket(uint64_t remoteSteamId, const MctdePingPacket& pkt)
{
    if (pkt.magic != MCTP_MAGIC || pkt.version != MCTP_VERSION)
        return;
    ULONGLONG nowTick = GetTickCount64();
    if (g_truePingVerbose)
    {
        LONG seq = InterlockedIncrement(&g_truePingSeq);
        if (g_truePingVerbose)
            WriteLogf("TRUEPING_RECV seq=%ld kind=%s steam=%08X%08X nonce=%u qpc=%I64u bytes=%d", seq, MctpKindText(pkt.kind), (DWORD)(remoteSteamId >> 32), (DWORD)(remoteSteamId & 0xFFFFFFFF), pkt.nonce, pkt.qpc, (int)sizeof(pkt));
    }
    if (pkt.kind == MCTP_HELLO)
    {
        MarkTruePingHandshake(remoteSteamId, false);
        SendMctpPacket(remoteSteamId, MCTP_HELLO_ACK, pkt.nonce, pkt.qpc);
        return;
    }
    if (pkt.kind == MCTP_HELLO_ACK)
    {
        MarkTruePingHandshake(remoteSteamId, true);
        return;
    }
    if (pkt.kind == MCTP_PING)
    {
        MarkTruePingHandshake(remoteSteamId, false);
        SendMctpPacket(remoteSteamId, MCTP_PONG, pkt.nonce, pkt.qpc);
        return;
    }
    if (pkt.kind == MCTP_PONG)
    {
        if (!g_truePingLockReady)
            return;
        uint64_t nowQpc = QpcNow();
        int rttMs = -1;
        int rawPingMs = -1;
        int pingMs = -1;
        bool accepted = false;
        EnterCriticalSection(&g_truePingLock);
        std::unordered_map<uint64_t, TruePingPeerInfo>::iterator it = g_truePingBySteamId.find(remoteSteamId);
        if (it != g_truePingBySteamId.end() && it->second.lastNonce == pkt.nonce && it->second.lastPingQpc != 0)
        {
            rttMs = QpcDeltaMs(nowQpc, it->second.lastPingQpc);
            if (rttMs >= 0 && rttMs < 60000)
            {
                rawPingMs = rttMs / 2;
                pingMs = ComputeTruePingDisplayValue(it->second, rawPingMs);
                it->second.rttMs = rttMs;
                it->second.rawPingMs = rawPingMs;
                it->second.displayPingMs = pingMs;
                it->second.sampleCount++;
                it->second.pingMs = pingMs;
                it->second.lastSeenTick = nowTick;
                it->second.handshaken = true;
                accepted = true;
            }
        }
        LeaveCriticalSection(&g_truePingLock);
        if (g_truePingVerbose || !accepted)
            WriteLogf("TRUEPING_RESULT steam=%08X%08X nonce=%u accepted=%d rtt=%d rawPing=%d displayPing=%d", (DWORD)(remoteSteamId >> 32), (DWORD)(remoteSteamId & 0xFFFFFFFF), pkt.nonce, accepted ? 1 : 0, rttMs, rawPingMs, pingMs);
    }
}

static bool ReadOneMctpPacket()
{
    if (!g_truePingReceiveEnabled || !ResolveSteamNetworking(false))
        return false;
    uint32_t availSize = 0;
    bool available = false;
    __try { available = (g_steamIsP2PPacketAvailable && g_steamIsP2PPacketAvailable(g_steamNetworkingIface, &availSize, g_truePingChannel)) ? true : false; }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        WriteLogLine("TRUEPING_AVAIL exception from IsP2PPacketAvailable; disabling true-ping receive for this run.");
        g_truePingReceiveEnabled = false;
        return false;
    }
    if (!available || availSize == 0)
        return false;

    BYTE buffer[256];
    ZeroMemory(buffer, sizeof(buffer));
    uint32_t bytesRead = 0;
    uint64_t remoteSteamId = 0;
    bool ok = false;
    __try { ok = g_steamReadP2PPacket(g_steamNetworkingIface, buffer, sizeof(buffer), &bytesRead, &remoteSteamId, g_truePingChannel) ? true : false; }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        WriteLogLine("TRUEPING_RECV exception from ReadP2PPacket; disabling true ping for this run.");
        g_truePingReceiveEnabled = false;
        return false;
    }
    if (!ok)
        return false;
    if (bytesRead == sizeof(MctdePingPacket))
    {
        MctdePingPacket pkt;
        memcpy(&pkt, buffer, sizeof(pkt));
        HandleMctpPacket(remoteSteamId, pkt);
    }
    else if (g_truePingVerbose)
    {
        char hexLine[256];
        HexBytesLimited(buffer, bytesRead, hexLine, sizeof(hexLine));
        WriteLogf("TRUEPING_RECV_NON_MCTP steam=%08X%08X bytes=%u ch=%d hex=%s", (DWORD)(remoteSteamId >> 32), (DWORD)(remoteSteamId & 0xFFFFFFFF), bytesRead, g_truePingChannel, hexLine);
    }
    return true;
}


static void AddUniqueSteamTarget(std::vector<uint64_t>& targets, uint64_t steamId)
{
    if (steamId == 0)
        return;
    if (g_localSteamId != 0 && steamId == g_localSteamId)
        return;
    for (size_t i = 0; i < targets.size(); i++)
    {
        if (targets[i] == steamId)
            return;
    }
    targets.push_back(steamId);
}

static void AddRecentP2PRemoteTargets(std::vector<uint64_t>& targets)
{
    if (!g_identityLockReady)
        return;

    ULONGLONG now = GetTickCount64();
    EnterCriticalSection(&g_identityLock);
    for (std::unordered_map<uint64_t, ULONGLONG>::const_iterator it = g_recentP2PRemoteSteamIds.begin(); it != g_recentP2PRemoteSteamIds.end(); ++it)
    {
        uint64_t steamId = it->first;
        ULONGLONG seenTick = it->second;
        if (steamId == 0)
            continue;
        if (g_localSteamId != 0 && steamId == g_localSteamId)
            continue;
        if (seenTick == 0 || now - seenTick > RECENT_P2P_REMOTE_TTL_MS)
            continue;

        AddUniqueSteamTarget(targets, steamId);
    }
    LeaveCriticalSection(&g_identityLock);
}

static void UpdateTruePingKnownRemoteSteamNodes(const std::unordered_map<uint64_t, SteamNodeInfo>& nodesById)
{
    if (!g_truePingEnabled || !g_truePingLockReady)
        return;

    EnterCriticalSection(&g_truePingLock);
    g_truePingKnownRemoteTick = GetTickCount64();
    for (std::unordered_map<uint64_t, SteamNodeInfo>::const_iterator it = nodesById.begin(); it != nodesById.end(); ++it)
    {
        const SteamNodeInfo& node = it->second;
        if (node.steamId == 0 || node.isLocal)
            continue;
        if (g_localSteamId != 0 && node.steamId == g_localSteamId)
            continue;
        if (!node.name.empty() && node.name != "(unknown)")
            g_truePingKnownRemoteNames[node.steamId] = node.name;
        else if (g_truePingKnownRemoteNames.find(node.steamId) == g_truePingKnownRemoteNames.end())
            g_truePingKnownRemoteNames[node.steamId] = "";
    }
    LeaveCriticalSection(&g_truePingLock);
}

static bool GetTruePingForDisplayedName(const std::string& name, const std::string& worldName, uint64_t& outSteamId, int& outPingMs, int& outRttMs)
{
    outSteamId = 0;
    outPingMs = -1;
    outRttMs = -1;

    if (!g_truePingEnabled || !g_truePingPreferOverlay || !g_truePingLockReady)
        return false;

    ULONGLONG now = GetTickCount64();
    bool ok = false;

    EnterCriticalSection(&g_truePingLock);
    for (std::unordered_map<uint64_t, std::string>::const_iterator it = g_truePingKnownRemoteNames.begin(); it != g_truePingKnownRemoteNames.end(); ++it)
    {
        uint64_t steamId = it->first;
        if (steamId == 0)
            continue;
        if (g_localSteamId != 0 && steamId == g_localSteamId)
            continue;

        const std::string& knownName = it->second;
        if (!NamesEqualNoCase(name, knownName) && !NamesEqualNoCase(worldName, knownName))
            continue;

        std::unordered_map<uint64_t, TruePingPeerInfo>::iterator pingIt = g_truePingBySteamId.find(steamId);
        if (pingIt == g_truePingBySteamId.end())
            continue;

        const TruePingPeerInfo& info = pingIt->second;
        if (info.handshaken && info.sampleCount > 0 && info.pingMs >= 0 && info.lastSeenTick != 0 && now - info.lastSeenTick <= (ULONGLONG)g_truePingStaleMs)
        {
            outSteamId = steamId;
            outPingMs = info.pingMs;
            outRttMs = info.rttMs;
            ok = true;
            break;
        }
    }
    LeaveCriticalSection(&g_truePingLock);

    return ok;
}

static void SnapshotTruePingTargets(std::vector<uint64_t>& targets)
{
    targets.clear();

    // Primary source: overlay rows that already have a reliable SteamID.
    if (g_rowsLockReady)
    {
        EnterCriticalSection(&g_rowsLock);
        for (size_t i = 0; i < g_rows.size(); i++)
        {
            const OverlayRow& row = g_rows[i];
            if (row.isLocal || row.steamId == 0)
                continue;
            // Never send custom side-channel packets to our own SteamID, even if a transient
            // playerNo/SteamID learning glitch maps the local node onto a remote row.
            AddUniqueSteamTarget(targets, row.steamId);
        }
        LeaveCriticalSection(&g_rowsLock);
    }

    // v62: secondary source: raw Steam node list. Red phantoms/clients can sometimes
    // fail to bind the host WORLD row to a SteamID early enough, even though the Steam
    // node/cached ping is visible. Ping every known non-local Steam node so the host can
    // handshake even before the row identity bridge is perfect.
    if (g_truePingLockReady)
    {
        EnterCriticalSection(&g_truePingLock);
        for (std::unordered_map<uint64_t, std::string>::const_iterator it = g_truePingKnownRemoteNames.begin(); it != g_truePingKnownRemoteNames.end(); ++it)
            AddUniqueSteamTarget(targets, it->first);
        LeaveCriticalSection(&g_truePingLock);
    }

    AddRecentP2PRemoteTargets(targets);
}

// ---------------------------------------------------------------------------------------------
// Opt-in netcode diagnostics. Both are off by default and only ever log; neither sends anything.
//   [TruePing] LogRelayState=1  -> TRUEPING_RELAY lines (is each peer's Steam P2P session relayed?)
//   [Debug]    LogPacketRates=1 -> PKTRATE lines (arrival rate/interval of the game's own packets)
// ---------------------------------------------------------------------------------------------

// P2PSessionState_t from the Steamworks SDK (isteamnetworking.h, #pragma pack(push, 8) on Windows).
// The layout is identical in ISteamNetworking004 and 005.
#pragma pack(push, 8)
struct SteamP2PSessionState
{
    uint8_t m_bConnectionActive;      // true if we've got an active open connection
    uint8_t m_bConnecting;            // true if we're currently trying to establish a connection
    uint8_t m_eP2PSessionError;       // last error recorded (EP2PSessionError)
    uint8_t m_bUsingRelay;            // true if it's going through a relay server (TURN)
    int32_t m_nBytesQueuedForSend;
    int32_t m_nPacketsQueuedForSend;
    uint32_t m_nRemoteIP;             // potential IP:Port of remote host. Could be TURN server. Host byte order.
    uint16_t m_nRemotePort;
};
#pragma pack(pop)

// Finds "SteamNetworkingNNN" interface version strings in a loaded module and returns a bitmask of
// the NNN values seen (bit 4 = SteamNetworking004, bit 5 = SteamNetworking005, ...).
static unsigned ScanModuleForSteamNetworkingVersions(HMODULE mod)
{
    unsigned mask = 0;
    if (!mod)
        return 0;

    __try
    {
        const BYTE* base = (const BYTE*)mod;
        const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)base;
        if (dos->e_magic == IMAGE_DOS_SIGNATURE)
        {
            const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
            if (nt->Signature == IMAGE_NT_SIGNATURE)
            {
                static const char needle[] = "SteamNetworking0";
                const DWORD needleLen = (DWORD)(sizeof(needle) - 1);
                const DWORD size = nt->OptionalHeader.SizeOfImage;
                for (DWORD i = 0; i + needleLen + 3 <= size; i++)
                {
                    if (base[i] != 'S' || memcmp(base + i, needle, needleLen) != 0)
                        continue;
                    BYTE d1 = base[i + needleLen];
                    BYTE d2 = base[i + needleLen + 1];
                    if (d1 < '0' || d1 > '9' || d2 < '0' || d2 > '9' || base[i + needleLen + 2] != 0)
                        continue;
                    int version = (d1 - '0') * 10 + (d2 - '0');
                    if (version < 32)
                        mask |= (1u << version);
                }
            }
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        // Keep whatever was found before the unreadable page.
    }
    return mask;
}

static bool ReadSteamNetworkingVtableSlot(int index, uintptr_t* outFn)
{
    *outFn = 0;
    __try
    {
        uintptr_t* vtbl = *(uintptr_t**)g_steamNetworkingIface;
        *outFn = vtbl[index];
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        *outFn = 0;
        return false;
    }
    return true;
}

// GetP2PSessionState's vtable slot depends on the ISteamNetworking version behind SteamNetworking():
//   SteamNetworking004: Send 0, IsAvailable 1, Read 2, Accept 3, CloseSession 4, GetP2PSessionState 5
//   SteamNetworking005: Send 0, IsAvailable 1, Read 2, Accept 3, CloseSession 4, CloseChannel 5,
//                       GetP2PSessionState 6, AllowP2PPacketRelay 7
// (checked against the ISteamNetworking004/005 headers). 003 and older have no nChannel argument,
// so they cannot be what the existing Send/Read calls talk to. The version is read from the
// interface string steam_api.dll was built with instead of being assumed; any other answer leaves
// the diagnostic off rather than calling a guessed slot.
static bool ResolveSteamGetP2PSessionState()
{
    static bool tried = false;
    if (g_steamGetP2PSessionState)
        return true;
    if (tried || !g_steamNetworkingIface)
        return false;
    tried = true;

    const char* source = "steam_api.dll";
    unsigned mask = ScanModuleForSteamNetworkingVersions(GetModuleHandleA("steam_api.dll"));
    if (mask == 0)
    {
        source = "game exe";
        mask = ScanModuleForSteamNetworkingVersions(GetModuleHandleA(NULL));
    }

    int index = -1;
    int version = -1;
    if (mask == (1u << 4)) { version = 4; index = 5; }
    else if (mask == (1u << 5)) { version = 5; index = 6; }

    if (index < 0)
    {
        WriteLogf("TRUEPING_RELAY disabled: could not pin the ISteamNetworking version (version mask=%08X from %s; need exactly SteamNetworking004 or SteamNetworking005).", mask, source);
        return false;
    }

    uintptr_t fn = 0;
    if (!ReadSteamNetworkingVtableSlot(index, &fn) || !LooksLikePointer(fn))
    {
        WriteLogf("TRUEPING_RELAY disabled: SteamNetworking%03d vtable slot %d is not callable (%08X).", version, index, (DWORD)fn);
        return false;
    }

    g_steamGetP2PSessionState = (SteamGetP2PSessionStateFn)fn;
    WriteLogf("TRUEPING_RELAY resolved GetP2PSessionState=%08X (SteamNetworking%03d from %s, vtable slot %d).", (DWORD)fn, version, source, index);
    return true;
}

// Returns false only when the call itself faulted. *outHasSession is Steam's own return value.
static bool QuerySteamP2PSessionState(uint64_t steamId, SteamP2PSessionState* outState, bool* outHasSession)
{
    // Oversized scratch so a layout surprise cannot write past the struct.
    union
    {
        SteamP2PSessionState state;
        BYTE raw[64];
    } buf;
    ZeroMemory(&buf, sizeof(buf));
    bool hasSession = false;

    __try { hasSession = g_steamGetP2PSessionState(g_steamNetworkingIface, steamId, &buf.state) ? true : false; }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }

    *outState = buf.state;
    *outHasSession = hasSession;
    return true;
}

struct RelayPeerLogState
{
    uint64_t steamId;
    ULONGLONG lastSeenTick;
    bool logged;
    bool hasSession;
    uint8_t active;
    uint8_t connecting;
    uint8_t sessionError;
    uint8_t usingRelay;
    uint32_t remoteIp;
    uint16_t remotePort;
};

static const int RELAY_LOG_MAX_PEERS = 16;
static RelayPeerLogState g_relayLogPeers[RELAY_LOG_MAX_PEERS];

static void SnapshotTruePingTargets(std::vector<uint64_t>& targets);

// Runs on the true-ping thread, about once a second, over the same SteamIDs true ping targets.
static void TickRelayStateLog()
{
    static ULONGLONG lastTick = 0;
    ULONGLONG now = GetTickCount64();
    if (lastTick != 0 && now - lastTick < 1000)
        return;
    lastTick = now;

    if (!ResolveSteamGetP2PSessionState())
        return;

    std::vector<uint64_t> targets;
    SnapshotTruePingTargets(targets);

    for (size_t i = 0; i < targets.size(); i++)
    {
        uint64_t steamId = targets[i];

        RelayPeerLogState* slot = NULL;
        RelayPeerLogState* oldest = &g_relayLogPeers[0];
        for (int j = 0; j < RELAY_LOG_MAX_PEERS; j++)
        {
            RelayPeerLogState* p = &g_relayLogPeers[j];
            if (p->steamId == steamId)
            {
                slot = p;
                break;
            }
            if (p->lastSeenTick < oldest->lastSeenTick)
                oldest = p;
        }
        if (!slot)
        {
            // Unused slots have lastSeenTick 0, so they are taken before any live peer is evicted.
            slot = oldest;
            ZeroMemory(slot, sizeof(*slot));
            slot->steamId = steamId;
        }
        slot->lastSeenTick = now;

        SteamP2PSessionState state;
        ZeroMemory(&state, sizeof(state));
        bool hasSession = false;
        if (!QuerySteamP2PSessionState(steamId, &state, &hasSession))
        {
            WriteLogLine("TRUEPING_RELAY exception from GetP2PSessionState; disabling relay-state logging for this run.");
            g_steamGetP2PSessionState = NULL;
            return;
        }

        if (!hasSession)
        {
            // Nothing known yet. Only worth a line if a session we already reported went away.
            if (slot->logged && slot->hasSession)
            {
                slot->hasSession = false;
                WriteLogf("TRUEPING_RELAY steam=%08X%08X session=0 (Steam no longer reports a P2P session)", (DWORD)(steamId >> 32), (DWORD)(steamId & 0xFFFFFFFF));
            }
            continue;
        }

        bool changed = !slot->logged || !slot->hasSession ||
            slot->usingRelay != state.m_bUsingRelay ||
            slot->active != state.m_bConnectionActive ||
            slot->connecting != state.m_bConnecting ||
            slot->sessionError != state.m_eP2PSessionError ||
            slot->remoteIp != state.m_nRemoteIP ||
            slot->remotePort != state.m_nRemotePort;
        if (!changed)
            continue;

        bool first = !slot->logged;
        slot->logged = true;
        slot->hasSession = true;
        slot->usingRelay = state.m_bUsingRelay;
        slot->active = state.m_bConnectionActive;
        slot->connecting = state.m_bConnecting;
        slot->sessionError = state.m_eP2PSessionError;
        slot->remoteIp = state.m_nRemoteIP;
        slot->remotePort = state.m_nRemotePort;

        WriteLogf(
            "TRUEPING_RELAY steam=%08X%08X %s usingRelay=%u connectionActive=%u connecting=%u sessionError=%u remote=%u.%u.%u.%u:%u",
            (DWORD)(steamId >> 32),
            (DWORD)(steamId & 0xFFFFFFFF),
            first ? "first" : "changed",
            (unsigned)state.m_bUsingRelay,
            (unsigned)state.m_bConnectionActive,
            (unsigned)state.m_bConnecting,
            (unsigned)state.m_eP2PSessionError,
            (unsigned)((state.m_nRemoteIP >> 24) & 0xFF),
            (unsigned)((state.m_nRemoteIP >> 16) & 0xFF),
            (unsigned)((state.m_nRemoteIP >> 8) & 0xFF),
            (unsigned)(state.m_nRemoteIP & 0xFF),
            (unsigned)state.m_nRemotePort
        );
    }
}

// ---- [Debug] LogPacketRates ----
// The receive hook only bumps counters in these fixed tables; PollThread formats and logs them.
// A bucket is (payload size, first two payload bytes). The Steam channel is not part of the key:
// it is not in any register or stack slot the hook reads at VA 0072BBBA.
static const int PKTRATE_MAX_PEERS = 8;
static const int PKTRATE_MAX_BUCKETS = 64;
static const int PKTRATE_HEAD_BYTES = 10;
static const int PKTRATE_BUCKET_IDLE_WINDOWS = 5;
static const int PKTRATE_PEER_IDLE_WINDOWS = 10;

struct PacketRateBucket
{
    bool used;
    uint8_t idleWindows;
    uint8_t headLen;
    BYTE head[PKTRATE_HEAD_BYTES]; // start of the most recent packet in this bucket
    uint32_t size;
    uint32_t count;                // packets this window
    uint32_t intervalCount;        // intervals this window (includes the one reaching back into the last window)
    uint64_t lastQpc;
    uint64_t sumDtQpc;
    uint64_t minDtQpc;
    uint64_t maxDtQpc;
};

struct PacketRatePeer
{
    uint64_t steamId;
    uint32_t total;                // all packets this window, including overflow
    uint32_t overflow;             // packets that found no free bucket
    uint32_t idleWindows;
    PacketRateBucket buckets[PKTRATE_MAX_BUCKETS];
};

static CRITICAL_SECTION g_packetRateLock;
static bool g_packetRateLockReady = false;
static PacketRatePeer g_packetRatePeers[PKTRATE_MAX_PEERS];
static PacketRatePeer g_packetRateSnapshot[PKTRATE_MAX_PEERS];
static uint32_t g_packetRateUntrackedPeerPackets = 0;

// Called from the game's receive path. No allocation, no logging, one short uncontended lock.
static void PacketRateTally(uint64_t steamId, const BYTE* packetBuf, uint32_t bytesRead)
{
    if (!g_packetRateLockReady || !packetBuf || bytesRead == 0 || steamId == 0)
        return;

    uint64_t now = QpcNow();

    EnterCriticalSection(&g_packetRateLock);

    PacketRatePeer* peer = NULL;
    PacketRatePeer* freePeer = NULL;
    for (int i = 0; i < PKTRATE_MAX_PEERS; i++)
    {
        PacketRatePeer* p = &g_packetRatePeers[i];
        if (p->steamId == steamId)
        {
            peer = p;
            break;
        }
        if (p->steamId == 0 && !freePeer)
            freePeer = p;
    }
    if (!peer && freePeer)
    {
        peer = freePeer;
        peer->steamId = steamId;
    }

    if (!peer)
    {
        g_packetRateUntrackedPeerPackets++;
    }
    else
    {
        peer->total++;

        BYTE b0 = packetBuf[0];
        BYTE b1 = bytesRead > 1 ? packetBuf[1] : 0;

        PacketRateBucket* bucket = NULL;
        PacketRateBucket* freeBucket = NULL;
        for (int i = 0; i < PKTRATE_MAX_BUCKETS; i++)
        {
            PacketRateBucket* b = &peer->buckets[i];
            if (!b->used)
            {
                if (!freeBucket)
                    freeBucket = b;
                continue;
            }
            if (b->size == bytesRead && b->head[0] == b0 && b->head[1] == b1)
            {
                bucket = b;
                break;
            }
        }
        if (!bucket && freeBucket)
        {
            bucket = freeBucket;
            ZeroMemory(bucket, sizeof(*bucket));
            bucket->used = true;
            bucket->size = bytesRead;
        }

        if (!bucket)
        {
            peer->overflow++;
        }
        else
        {
            if (bucket->lastQpc != 0 && now >= bucket->lastQpc)
            {
                uint64_t dt = now - bucket->lastQpc;
                if (bucket->intervalCount == 0 || dt < bucket->minDtQpc)
                    bucket->minDtQpc = dt;
                if (bucket->intervalCount == 0 || dt > bucket->maxDtQpc)
                    bucket->maxDtQpc = dt;
                bucket->sumDtQpc += dt;
                bucket->intervalCount++;
            }
            bucket->lastQpc = now;
            bucket->count++;

            uint32_t headLen = bytesRead < (uint32_t)PKTRATE_HEAD_BYTES ? bytesRead : (uint32_t)PKTRATE_HEAD_BYTES;
            ZeroMemory(bucket->head, sizeof(bucket->head));
            memcpy(bucket->head, packetBuf, headLen);
            bucket->headLen = (uint8_t)headLen;
        }
    }

    LeaveCriticalSection(&g_packetRateLock);
}

// Formats a QPC tick count as milliseconds with two decimals ("33.41ms").
static void FormatQpcAsMs(uint64_t ticks, uint64_t freq, char* out)
{
    uint64_t us = (ticks * 1000000ULL) / freq;
    wsprintfA(out, "%u.%02ums", (unsigned)(us / 1000ULL), (unsigned)((us % 1000ULL) / 10ULL));
}

// Runs on PollThread. Logs at most once a second; takes the lock only to copy and reset the tables.
static void FlushPacketRateLog()
{
    static bool wasEnabled = false;
    static uint64_t lastFlushQpc = 0;

    if (!g_packetRateLockReady)
        return;

    if (!g_logPacketRates)
    {
        wasEnabled = false;
        return;
    }

    LARGE_INTEGER freqLi;
    if (!QueryPerformanceFrequency(&freqLi) || freqLi.QuadPart <= 0)
        return;
    uint64_t freq = (uint64_t)freqLi.QuadPart;
    uint64_t now = QpcNow();

    if (!wasEnabled)
    {
        // Just switched on: start from an empty table so the first window is a clean one.
        EnterCriticalSection(&g_packetRateLock);
        ZeroMemory(g_packetRatePeers, sizeof(g_packetRatePeers));
        g_packetRateUntrackedPeerPackets = 0;
        LeaveCriticalSection(&g_packetRateLock);
        wasEnabled = true;
        lastFlushQpc = now;
        WriteLogLine("PKTRATE enabled: logging the game's received P2P packets per peer, bucketed by (size, first two bytes).");
        return;
    }

    if (now <= lastFlushQpc || now - lastFlushQpc < freq)
        return;

    uint64_t windowUs = ((now - lastFlushQpc) * 1000000ULL) / freq;
    lastFlushQpc = now;
    if (windowUs == 0)
        return;

    uint32_t untracked = 0;
    EnterCriticalSection(&g_packetRateLock);
    memcpy(g_packetRateSnapshot, g_packetRatePeers, sizeof(g_packetRateSnapshot));
    untracked = g_packetRateUntrackedPeerPackets;
    g_packetRateUntrackedPeerPackets = 0;
    for (int i = 0; i < PKTRATE_MAX_PEERS; i++)
    {
        PacketRatePeer* peer = &g_packetRatePeers[i];
        if (peer->steamId == 0)
            continue;

        if (peer->total == 0)
        {
            if (++peer->idleWindows >= (uint32_t)PKTRATE_PEER_IDLE_WINDOWS)
            {
                ZeroMemory(peer, sizeof(*peer));
                continue;
            }
        }
        else
        {
            peer->idleWindows = 0;
        }
        peer->total = 0;
        peer->overflow = 0;

        for (int j = 0; j < PKTRATE_MAX_BUCKETS; j++)
        {
            PacketRateBucket* b = &peer->buckets[j];
            if (!b->used)
                continue;
            if (b->count == 0)
            {
                if (++b->idleWindows >= PKTRATE_BUCKET_IDLE_WINDOWS)
                {
                    b->used = false;
                    continue;
                }
            }
            else
            {
                b->idleWindows = 0;
            }
            // lastQpc is kept so the first interval of the next window is still measured.
            b->count = 0;
            b->intervalCount = 0;
            b->sumDtQpc = 0;
            b->minDtQpc = 0;
            b->maxDtQpc = 0;
        }
    }
    LeaveCriticalSection(&g_packetRateLock);

    if (untracked != 0)
        WriteLogf("PKTRATE %u packets came from peers beyond the %d tracked SteamIDs and were not bucketed.", untracked, PKTRATE_MAX_PEERS);

    for (int i = 0; i < PKTRATE_MAX_PEERS; i++)
    {
        const PacketRatePeer* peer = &g_packetRateSnapshot[i];
        if (peer->steamId == 0 || peer->total == 0)
            continue;

        int order[PKTRATE_MAX_BUCKETS];
        int bucketCount = 0;
        for (int j = 0; j < PKTRATE_MAX_BUCKETS; j++)
        {
            if (peer->buckets[j].used && peer->buckets[j].count > 0)
                order[bucketCount++] = j;
        }
        // Busiest bucket first.
        for (int a = 1; a < bucketCount; a++)
        {
            int key = order[a];
            int b = a - 1;
            while (b >= 0 && peer->buckets[order[b]].count < peer->buckets[key].count)
            {
                order[b + 1] = order[b];
                b--;
            }
            order[b + 1] = key;
        }

        DWORD steamHigh = (DWORD)(peer->steamId >> 32);
        DWORD steamLow = (DWORD)(peer->steamId & 0xFFFFFFFF);
        uint64_t totalRate10 = ((uint64_t)peer->total * 10000000ULL) / windowUs;

        WriteLogf(
            "PKTRATE steam=%08X%08X window=%ums packets=%u rate=%u.%u/s buckets=%d overflow=%u",
            steamHigh,
            steamLow,
            (unsigned)(windowUs / 1000ULL),
            peer->total,
            (unsigned)(totalRate10 / 10ULL),
            (unsigned)(totalRate10 % 10ULL),
            bucketCount,
            peer->overflow
        );

        for (int k = 0; k < bucketCount; k++)
        {
            const PacketRateBucket* b = &peer->buckets[order[k]];
            uint64_t rate10 = ((uint64_t)b->count * 10000000ULL) / windowUs;

            char b1Text[8];
            if (b->headLen > 1)
                wsprintfA(b1Text, "%02X", (unsigned)b->head[1]);
            else
                lstrcpyA(b1Text, "--");

            char meanText[32];
            char minText[32];
            char maxText[32];
            if (b->intervalCount > 0)
            {
                FormatQpcAsMs(b->sumDtQpc / b->intervalCount, freq, meanText);
                FormatQpcAsMs(b->minDtQpc, freq, minText);
                FormatQpcAsMs(b->maxDtQpc, freq, maxText);
            }
            else
            {
                lstrcpyA(meanText, "-");
                lstrcpyA(minText, "-");
                lstrcpyA(maxText, "-");
            }

            char headText[PKTRATE_HEAD_BYTES * 3 + 1];
            headText[0] = 0;
            int headPos = 0;
            for (int h = 0; h < (int)b->headLen && h < PKTRATE_HEAD_BYTES; h++)
                headPos += wsprintfA(headText + headPos, h == 0 ? "%02X" : " %02X", (unsigned)b->head[h]);

            WriteLogf(
                "PKTRATE   steam=%08X%08X size=%u b0=%02X b1=%s n=%u rate=%u.%u/s dt_mean=%s dt_min=%s dt_max=%s intervals=%u head=%s",
                steamHigh,
                steamLow,
                b->size,
                (unsigned)b->head[0],
                b1Text,
                b->count,
                (unsigned)(rate10 / 10ULL),
                (unsigned)(rate10 % 10ULL),
                meanText,
                minText,
                maxText,
                b->intervalCount,
                headText
            );
        }
    }
}

static void TickTruePingSends()
{
    if (!g_truePingEnabled || !g_truePingSendEnabled || !g_truePingLockReady)
        return;
    std::vector<uint64_t> targets;
    SnapshotTruePingTargets(targets);
    ULONGLONG now = GetTickCount64();
    for (size_t i = 0; i < targets.size(); i++)
    {
        uint64_t steamId = targets[i];
        bool sendHello = false;
        bool sendPing = false;
        uint32_t nonce = 0;
        uint64_t qpc = 0;
        EnterCriticalSection(&g_truePingLock);
        TruePingPeerInfo& info = g_truePingBySteamId[steamId];
        if (!info.handshaken)
        {
            if (info.lastHelloTick == 0 || now - info.lastHelloTick >= (ULONGLONG)g_truePingHelloMs)
            {
                info.lastHelloTick = now;
                nonce = (uint32_t)InterlockedIncrement(&g_truePingNonce);
                qpc = QpcNow();
                sendHello = true;
            }
        }
        else
        {
            bool stale = (info.lastSeenTick == 0 || now - info.lastSeenTick > (ULONGLONG)g_truePingStaleMs);
            if (info.lastPingTick == 0 || now - info.lastPingTick >= (ULONGLONG)g_truePingSendMs || stale)
            {
                info.lastPingTick = now;
                info.lastNonce = (uint32_t)InterlockedIncrement(&g_truePingNonce);
                info.lastPingQpc = QpcNow();
                nonce = info.lastNonce;
                qpc = info.lastPingQpc;
                sendPing = true;
            }
        }
        LeaveCriticalSection(&g_truePingLock);
        if (sendHello)
            SendMctpPacket(steamId, MCTP_HELLO, nonce, qpc);
        else if (sendPing)
            SendMctpPacket(steamId, MCTP_PING, nonce, qpc);
    }
}

static bool GetTruePingForSteamId(uint64_t steamId, int& outPingMs, int& outRttMs)
{
    outPingMs = -1;
    outRttMs = -1;
    if (!g_truePingEnabled || !g_truePingPreferOverlay || !g_truePingLockReady || steamId == 0)
        return false;
    ULONGLONG now = GetTickCount64();
    bool ok = false;
    EnterCriticalSection(&g_truePingLock);
    std::unordered_map<uint64_t, TruePingPeerInfo>::iterator it = g_truePingBySteamId.find(steamId);
    if (it != g_truePingBySteamId.end())
    {
        const TruePingPeerInfo& info = it->second;
        if (info.handshaken && info.sampleCount > 0 && info.pingMs >= 0 && info.lastSeenTick != 0 && now - info.lastSeenTick <= (ULONGLONG)g_truePingStaleMs)
        {
            outPingMs = info.pingMs;
            outRttMs = info.rttMs;
            ok = true;
        }
    }
    LeaveCriticalSection(&g_truePingLock);
    return ok;
}

static void ApplyTruePingToRows(std::vector<OverlayRow>& rows)
{
    if (!g_truePingEnabled || !g_truePingPreferOverlay)
        return;
    for (size_t i = 0; i < rows.size(); i++)
    {
        OverlayRow& row = rows[i];
        int pingMs = -1;
        int rttMs = -1;
        bool matched = false;

        if (row.steamId != 0 && GetTruePingForSteamId(row.steamId, pingMs, rttMs))
        {
            matched = true;
        }
        else
        {
            // v62: red phantoms can see the host's cached Steam node but fail to bind
            // the host WORLD row to its SteamID. If true-ping has already handshaken
            // with a known remote Steam node, attach by visible Steam/persona name.
            uint64_t matchedSteamId = 0;
            if (GetTruePingForDisplayedName(row.name, row.worldName, matchedSteamId, pingMs, rttMs))
            {
                row.steamId = matchedSteamId;
                matched = true;
                if (g_truePingDebug)
                {
                    WriteLogf(
                        "TRUEPING_NAME_ATTACH slot=%s pno=%d steam=%08X%08X name=%s world=%s ping=%d rtt=%d",
                        row.slotName ? row.slotName : "?",
                        row.playerNo,
                        (DWORD)(matchedSteamId >> 32),
                        (DWORD)(matchedSteamId & 0xFFFFFFFF),
                        row.name.c_str(),
                        row.worldName.c_str(),
                        pingMs,
                        rttMs
                    );
                }
            }
        }

        if (matched)
        {
            row.hasTruePing = true;
            row.truePing = pingMs;
            row.trueRtt = rttMs;
            row.hasPing = true;
            row.ping = pingMs;
            row.status = 9001;
        }
    }
}

static bool IsUsableDisplayName(const std::string& name)
{
    return !name.empty() && name != "Unknown" && name != "(unknown)";
}

static const OverlayRow* FindPreviousOverlayRow(const OverlayRow& row, const std::vector<OverlayRow>& previousRows)
{
    if (row.steamId != 0)
    {
        for (size_t i = 0; i < previousRows.size(); i++)
        {
            const OverlayRow& oldRow = previousRows[i];
            if (oldRow.steamId == row.steamId && oldRow.isLocal == row.isLocal)
                return &oldRow;
        }
    }

    if (IsValidPlayerNo(row.playerNo))
    {
        for (size_t i = 0; i < previousRows.size(); i++)
        {
            const OverlayRow& oldRow = previousRows[i];
            if (oldRow.playerNo == row.playerNo && oldRow.slotIndex == row.slotIndex && oldRow.isLocal == row.isLocal)
                return &oldRow;
        }
    }

    if (row.slotIndex >= 0)
    {
        for (size_t i = 0; i < previousRows.size(); i++)
        {
            const OverlayRow& oldRow = previousRows[i];
            if (oldRow.slotIndex == row.slotIndex && oldRow.isLocal == row.isLocal)
                return &oldRow;
        }
    }

    return NULL;
}

static bool ShouldCarryPreviousName(const OverlayRow& row, const OverlayRow& oldRow)
{
    if (!IsUsableDisplayName(oldRow.name))
        return false;

    if (!IsUsableDisplayName(row.name))
        return true;

    // When a Steam identity is stable, do not let the row flicker back to the
    // character/world name for a single frame just because the Steam node blinked.
    if (row.steamId != 0 && row.steamId == oldRow.steamId)
    {
        bool newLooksLikeWorldName = IsUsableDisplayName(row.worldName) && NamesEqualNoCase(row.name, row.worldName);
        bool oldLooksLikePersona = !IsUsableDisplayName(oldRow.worldName) || !NamesEqualNoCase(oldRow.name, oldRow.worldName);
        if (newLooksLikeWorldName && oldLooksLikePersona)
            return true;
    }

    return false;
}

static bool OverlayRosterChanged(const std::vector<OverlayRow>& rows, const std::vector<OverlayRow>& previousRows)
{
    if (rows.size() != previousRows.size())
        return true;

    for (size_t i = 0; i < rows.size(); i++)
    {
        const OverlayRow& row = rows[i];
        bool found = false;

        for (size_t j = 0; j < previousRows.size(); j++)
        {
            const OverlayRow& oldRow = previousRows[j];
            if (row.slotIndex == oldRow.slotIndex &&
                row.playerNo == oldRow.playerNo &&
                row.isLocal == oldRow.isLocal &&
                row.chr == oldRow.chr)
            {
                found = true;
                break;
            }
        }

        if (!found)
            return true;
    }

    return false;
}

// Stable per-player key for tracking across refreshes: SteamID if known, else name, else slot.
static std::string OverlayRowKey(const OverlayRow& r)
{
    if (r.steamId != 0)
        return std::string("s") + std::to_string((unsigned long long)r.steamId);
    if (!r.name.empty())
        return std::string("n") + r.name;
    return std::string("p") + std::to_string(r.playerNo);
}

// Turn players who left the session WITHOUT dying into persistent "Disconnected" placeholder
// rows. A placeholder is kept until that player reconnects (their real row returns) or a
// newcomer joins (which consumes the oldest placeholder, "replacing" it). Pure overlay state:
// `previousRows` is last frame's g_rows (which already carries any placeholders), `rows` is the
// freshly built live roster; surviving placeholders are appended to `rows`.
static void ApplyDisconnectedRows(std::vector<OverlayRow>& rows, const std::vector<OverlayRow>& previousRows)
{
    if (!g_showDisconnected)
        return;

    std::unordered_set<std::string> liveKeys;
    for (size_t i = 0; i < rows.size(); i++)
        liveKeys.insert(OverlayRowKey(rows[i]));

    // Carry forward existing placeholders, dropping any whose player is live again.
    std::vector<OverlayRow> placeholders;
    std::unordered_set<std::string> placeholderKeys;
    for (size_t i = 0; i < previousRows.size(); i++)
    {
        if (!previousRows[i].disconnected)
            continue;
        std::string k = OverlayRowKey(previousRows[i]);
        if (liveKeys.count(k) || placeholderKeys.count(k))
            continue;
        placeholders.push_back(previousRows[i]);
        placeholderKeys.insert(k);
    }

    // New departures: previously-live (real) players no longer present and not killed.
    std::unordered_set<std::string> prevRealKeys;
    for (size_t i = 0; i < previousRows.size(); i++)
    {
        const OverlayRow& pr = previousRows[i];
        if (pr.disconnected)
            continue;
        std::string k = OverlayRowKey(pr);
        prevRealKeys.insert(k);
        if (liveKeys.count(k) || placeholderKeys.count(k))
            continue;
        if (pr.isLocal || pr.name.empty())
            continue;                       // never placeholder the local player / nameless rows
        if (pr.hasHp && pr.hp <= 0)
            continue;                       // died -> not a disconnect

        OverlayRow ph;
        ph.name = pr.name;
        ph.worldName = pr.worldName;
        ph.steamId = pr.steamId;
        ph.playerNo = pr.playerNo;
        ph.hasName = pr.hasName;
        ph.disconnected = true;
        placeholders.push_back(ph);
        placeholderKeys.insert(k);
    }

    // Each newcomer (live now, not previously live) consumes the oldest placeholder.
    int newcomers = 0;
    for (size_t i = 0; i < rows.size(); i++)
        if (!prevRealKeys.count(OverlayRowKey(rows[i])))
            newcomers++;
    while (newcomers > 0 && !placeholders.empty())
    {
        placeholders.erase(placeholders.begin());
        newcomers--;
    }

    for (size_t i = 0; i < placeholders.size(); i++)
        rows.push_back(placeholders[i]);
}

static void StabilizeRowsWithPrevious(std::vector<OverlayRow>& rows, const std::vector<OverlayRow>& previousRows, bool rosterChanged)
{
    if (previousRows.empty())
        return;

    for (size_t i = 0; i < rows.size(); i++)
    {
        OverlayRow& row = rows[i];
        const OverlayRow* old = FindPreviousOverlayRow(row, previousRows);
        if (!old)
            continue;

        if (row.steamId == 0 && old->steamId != 0)
            row.steamId = old->steamId;

        if ((!rosterChanged && IsUsableDisplayName(old->name)) || ShouldCarryPreviousName(row, *old))
        {
            row.name = old->name;
            row.hasName = old->hasName;
        }

        if (!row.hasHp && old->hasHp)
        {
            row.hasHp = true;
            row.hp = old->hp;
            row.hpMax = old->hpMax;
            row.hpCurrentOffset = old->hpCurrentOffset;
            row.hpMaxOffset = old->hpMaxOffset;
        }

        if (old->hpOneUntilTick > row.hpOneUntilTick)
            row.hpOneUntilTick = old->hpOneUntilTick;

        // Latch the 1HP race rank across rebuilds. The rank is decided ONCE, at the first 1HP hit
        // (NoteOneHpForRace, held in g_oneHpRankByChr) and seeded onto the live rows by the HP-write
        // hook -- but the per-poll rebuild derives hpOneUntilTick from hp==1 while leaving oneHpRank 0.
        // Without carrying it, the first-place actor's rank resets to 0 every ~33ms and OneHpMarkerColor
        // (rank 0 == bright green) flashes green over its dark-red marker -- even after the second actor
        // has already gone green. Keep the old row's rank while its 1HP marker is still live.
        if (row.oneHpRank == 0 && old->oneHpRank != 0 && row.hpOneUntilTick != 0)
            row.oneHpRank = old->oneHpRank;

        // Carry the damage-chip ghost across row rebuilds. Without this, each roster re-derive
        // resets it to none and the yellow chunk / damage number blink off until the next HP poll.
        if (old->hpGhostUntilTick > row.hpGhostUntilTick)
        {
            row.hpGhost = old->hpGhost;
            row.hpGhostUntilTick = old->hpGhostUntilTick;
        }

        if (!row.hasPing || (old->hasTruePing && !row.hasTruePing))
        {
            row.hasPing = old->hasPing;
            row.ping = old->ping;
            row.status = old->status;
            row.cid = old->cid;
            row.connection = old->connection;
            row.hasTruePing = old->hasTruePing;
            row.truePing = old->truePing;
            row.trueRtt = old->trueRtt;
        }
    }
}

static void DumpDebugRows(const std::vector<OverlayRow>& overlayRows, const std::vector<WorldActorRow>& worldRows, const std::unordered_map<uint64_t, SteamNodeInfo>& nodesById)
{
    LONG dumpNumber = InterlockedIncrement(&g_dumpCounter);
    bool doDump = g_dumpOverlayData && (dumpNumber <= 15 || (dumpNumber % 10) == 0);
    if (!doDump)
        return;

    WriteLogf("---- Overlay data dump %ld ----", dumpNumber);
    WriteLogf("OVERLAY rows=%d WORLD rows=%d STEAM nodes=%d", (int)overlayRows.size(), (int)worldRows.size(), (int)nodesById.size());

    for (size_t i = 0; i < worldRows.size(); i++)
    {
        const WorldActorRow& w = worldRows[i];

        // v59 join-safe side-channel: when the WorldChr slot is not valid yet, do not
        // format role/name fields at all. This keeps early load debug dumps from
        // touching stale role/name data and also makes it obvious in logs that
        // the game has not produced real world rows yet.
        if (!w.valid)
        {
            WriteLogf(
                "WORLD[%s] valid=0 chr=%08X pparam=%08X pno=%d phantomData=%08X hp=%d/%d",
                w.slotName,
                (DWORD)w.chr,
                (DWORD)w.playerParam,
                w.playerNo,
                (DWORD)w.phantomData,
                w.hasHp ? w.hp : -1,
                w.hasHp ? w.hpMax : -1
            );
            continue;
        }

        WriteLogf(
            "WORLD[%s] valid=%d chr=%08X pparam=%08X pno=%d phantomData=%08X isPh=%d phType=%d redKind=%d invadeType=%d vowType=%d chrType=%d teamType=%d ppChrType=%d hp=%d/%d hpOff=%d/%d roleGuess=%s pparamName=%s",
            w.slotName,
            w.valid ? 1 : 0,
            (DWORD)w.chr,
            (DWORD)w.playerParam,
            w.playerNo,
            (DWORD)w.phantomData,
            w.isPhantom,
            w.phantomType,
            w.redKind,
            w.invadeType,
            w.vowType,
            w.chrType,
            w.teamType,
            w.playerParamChrType,
            w.hasHp ? w.hp : -1,
            w.hasHp ? w.hpMax : -1,
            w.hpCurrentOffset,
            w.hpMaxOffset,
            RoleTextFromWorldRow(w),
            w.inGameName.empty() ? "" : w.inGameName.c_str()
        );

        if (w.valid && LooksLikePointer(w.phantomData))
        {
            char ph0[384];
            char ph80[384];
            HexBytesForDump(w.phantomData, 64, ph0, sizeof(ph0));
            HexBytesForDump(w.phantomData + 0x80, 64, ph80, sizeof(ph80));
            WriteLogf("PHANTOM_BYTES[%s] base=%08X +00=%s", w.slotName, (DWORD)w.phantomData, ph0);
            WriteLogf("PHANTOM_BYTES[%s] base=%08X +80=%s", w.slotName, (DWORD)w.phantomData, ph80);
        }

        if (w.valid && LooksLikePointer(w.playerParam))
        {
            char pp0[384];
            char pp80[384];
            HexBytesForDump(w.playerParam, 64, pp0, sizeof(pp0));
            HexBytesForDump(w.playerParam + 0x80, 64, pp80, sizeof(pp80));
            WriteLogf("PPARAM_BYTES[%s] base=%08X +00=%s", w.slotName, (DWORD)w.playerParam, pp0);
            WriteLogf("PPARAM_BYTES[%s] base=%08X +80=%s", w.slotName, (DWORD)w.playerParam, pp80);
        }
    }

    for (int pno = 0; pno < MAX_TRACKED_PLAYER_NO; pno++)
    {
        PlayerIdentity id;
        if (SnapshotIdentityForPlayerNo(pno, id))
        {
            WriteLogf(
                "IDENTITY[pno=%d] steam=%08X%08X age=%lu count=%ld",
                pno,
                (DWORD)(id.steamId >> 32),
                (DWORD)(id.steamId & 0xFFFFFFFF),
                (DWORD)(GetTickCount64() - id.lastSeenTick),
                id.learnCount
            );
        }
    }

    for (std::unordered_map<uint64_t, SteamNodeInfo>::const_iterator it = nodesById.begin(); it != nodesById.end(); ++it)
    {
        const SteamNodeInfo& n = it->second;
        WriteLogf(
            "STEAM steam=%08X%08X local=%d ping=%d st=%d cid=%d name=%s text=%s",
            (DWORD)(n.steamId >> 32),
            (DWORD)(n.steamId & 0xFFFFFFFF),
            n.isLocal ? 1 : 0,
            n.hasPing ? n.ping.ping : -1,
            n.hasPing ? n.ping.status : -1,
            n.hasPing ? n.ping.cid : -1,
            n.name.c_str(),
            n.steamIdText.c_str()
        );
    }

    for (size_t i = 0; i < overlayRows.size(); i++)
    {
        const OverlayRow& r = overlayRows[i];
        WriteLogf(
            "ROW[%d] slot=%s pno=%d steam=%08X%08X name=%s worldName=%s hasName=%d ping=%d truePing=%d rtt=%d hp=%d/%d hpOff=%d/%d st=%d cid=%d phType=%d age=%lu",
            (int)i,
            r.slotName,
            r.playerNo,
            (DWORD)(r.steamId >> 32),
            (DWORD)(r.steamId & 0xFFFFFFFF),
            r.name.c_str(),
            r.worldName.c_str(),
            r.hasName ? 1 : 0,
            r.hasPing ? r.ping : -1,
            r.hasTruePing ? r.truePing : -1,
            r.hasTruePing ? r.trueRtt : -1,
            r.hasHp ? r.hp : -1,
            r.hasHp ? r.hpMax : -1,
            r.hpCurrentOffset,
            r.hpMaxOffset,
            r.status,
            r.cid,
            r.phantomType,
            (DWORD)r.learnedAgeMs
        );
    }
}

static void HexBytesLimited(const BYTE* data, uint32_t size, char* out, int outSize)
{
    if (!out || outSize <= 0)
        return;

    out[0] = 0;
    if (!data)
        return;

    static const char* hex = "0123456789ABCDEF";
    uint32_t maxBytes = size;
    if (maxBytes > 64)
        maxBytes = 64;

    int pos = 0;
    for (uint32_t i = 0; i < maxBytes && pos + 4 < outSize; ++i)
    {
        BYTE b = data[i];
        out[pos++] = hex[(b >> 4) & 0xF];
        out[pos++] = hex[b & 0xF];
        if (i + 1 < maxBytes)
            out[pos++] = ' ';
    }

    out[pos] = 0;
}

static int FindDwordInBytes(const BYTE* data, uint32_t size, uint32_t value)
{
    if (!data || size < 4)
        return -1;

    for (uint32_t i = 0; i + 4 <= size; ++i)
    {
        uint32_t v = 0;
        memcpy(&v, data + i, sizeof(v));
        if (v == value)
            return (int)i;
    }

    return -1;
}

static bool TryDecodePlayerNoFromP2PPacket(const BYTE* packetBuf, uint32_t bytesRead, int* outPlayerNo, int* outType14Offset)
{
    if (outPlayerNo)
        *outPlayerNo = -1;

    if (outType14Offset)
        *outType14Offset = -1;

    if (!packetBuf || bytesRead < 30)
        return false;

    uint16_t hdr = 0;
    uint32_t family = 0;
    uint32_t eventType = 0;
    memcpy(&hdr, packetBuf + 0, sizeof(hdr));
    memcpy(&family, packetBuf + 2, sizeof(family));
    memcpy(&eventType, packetBuf + 6, sizeof(eventType));

    if (outType14Offset && eventType == 0x14u)
        *outType14Offset = 6;

    // The reliable identity bridge packet observed in the logs is:
    //   72 17 | 0C 00 00 00 | 14 00 00 00 | ... | senderPlayerNo
    // v17 was too loose and learned from family 0x15 / 0x27 packets, which produced false pno=4 churn.
    if (hdr != 0x1772 || family != 0x0Cu || eventType != 0x14u)
        return false;

    uint32_t tail = 0;
    memcpy(&tail, packetBuf + bytesRead - 4, sizeof(tail));
    if (tail >= 1 && tail < (uint32_t)MAX_TRACKED_PLAYER_NO)
    {
        if (outPlayerNo)
            *outPlayerNo = (int)tail;
        return true;
    }

    // Conservative fallback for same packet family only: pick the last valid dword after event type.
    int found = -1;
    for (uint32_t off = 10; off + 4 <= bytesRead; off += 4)
    {
        uint32_t v = 0;
        memcpy(&v, packetBuf + off, sizeof(v));
        if (v >= 1 && v < (uint32_t)MAX_TRACKED_PLAYER_NO)
            found = (int)v;
    }

    if (found >= 0)
    {
        if (outPlayerNo)
            *outPlayerNo = found;
        return true;
    }

    return false;
}

static void LearnIdentityFromP2P(int playerNo, uint64_t steamId)
{
    if (!IsValidPlayerNo(playerNo) || steamId == 0)
        return;

    if (!g_identityLockReady)
        return;

    ULONGLONG now = GetTickCount64();

    EnterCriticalSection(&g_identityLock);

    PlayerIdentity& id = g_identityByPlayerNo[playerNo];
    bool changed = (id.steamId != steamId);

    id.playerNo = playerNo;
    id.steamId = steamId;
    id.lastSeenTick = now;
    id.learnCount++;

    LeaveCriticalSection(&g_identityLock);

    if (changed || g_debugP2PBridge)
    {
        WriteLogf(
            "P2P_ID_LEARN pno=%d steam=%08X%08X changed=%d",
            playerNo,
            (DWORD)(steamId >> 32),
            (DWORD)(steamId & 0xFFFFFFFF),
            changed ? 1 : 0
        );
    }
}

static void RememberRecentP2PRemoteSteamId(uint64_t steamId)
{
    if (steamId == 0 || !g_identityLockReady)
        return;
    if (g_localSteamId != 0 && steamId == g_localSteamId)
        return;

    EnterCriticalSection(&g_identityLock);
    if (g_localSteamId == 0 || steamId != g_localSteamId)
        g_recentP2PRemoteSteamIds[steamId] = GetTickCount64();
    LeaveCriticalSection(&g_identityLock);
}

extern "C" __declspec(noinline) void __cdecl OnSteamP2PReadSuccess(
    uintptr_t steamSessionLight,
    const BYTE* packetBuf,
    uint32_t bytesRead,
    uint32_t steamIdLow,
    uint32_t steamIdHigh
)
{
    if (!packetBuf || bytesRead < 2)
        return;

    uint64_t steamId = ((uint64_t)steamIdHigh << 32) | (uint64_t)steamIdLow;
    RememberRecentP2PRemoteSteamId(steamId);

    if (g_logPacketRates)
        PacketRateTally(steamId, packetBuf, bytesRead);

    uint16_t packetHeader = 0;
    memcpy(&packetHeader, packetBuf, sizeof(packetHeader));

    int playerNo = -1;
    int type14Offset = -1;
    bool decoded = TryDecodePlayerNoFromP2PPacket(packetBuf, bytesRead, &playerNo, &type14Offset);

    if (decoded)
        LearnIdentityFromP2P(playerNo, steamId);

    if (g_debugP2PBridge)
    {
        LONG seq = InterlockedIncrement(&g_p2pRxSeq);
        char hexLine[256];
        HexBytesLimited(packetBuf, bytesRead, hexLine, sizeof(hexLine));

        if (seq <= 800 || decoded || type14Offset >= 0 || packetHeader == 0x2714)
        {
            WriteLogf(
                "P2P_RX seq=%ld ssl=%08X steam=%08X%08X bytes=%u hdr=%04X type14Off=%d decodedPno=%d hex=%s",
                seq,
                (DWORD)steamSessionLight,
                steamIdHigh,
                steamIdLow,
                bytesRead,
                packetHeader,
                type14Offset,
                decoded ? playerNo : -1,
                hexLine
            );
        }
    }
}


extern "C" __declspec(noinline) void __cdecl OnHpWriteHook(uintptr_t chr, int writtenHp, DWORD siteVa)
{
    // Dead simple rule: if the HP setter writes 1, force only the HP field green for the linger window.
    if (writtenHp != 1)
        return;

    if (!LooksLikePointer(chr))
        return;

    int hpMax = -1;
    if (!SafeRead(chr + (uintptr_t)DEFAULT_HP_MAX_OFFSET, hpMax))
        return;

    if (hpMax < 1 || hpMax > 99999)
        return;

    if (g_rowsLockReady)
    {
        EnterCriticalSection(&g_rowsLock);
        // Real-time detection: this fires the instant the game writes 1 to an actor's HP, so it is the
        // most accurate source for who reached 1HP first in a close finish. StartOneHpFlash latches the
        // colour + a fixed 1.5s window; repeated writes while the flash is live change nothing.
        ULONGLONG now = GetTickCount64();
        ULONGLONG until = StartOneHpFlash(chr, now);
        int rank = OneHpRaceRank(chr, now);

        for (size_t i = 0; i < g_rows.size(); i++)
        {
            if (g_rows[i].chr == chr)
            {
                g_rows[i].hpOneUntilTick = until;
                g_rows[i].hasHp = true;
                g_rows[i].hp = 1;
                g_rows[i].oneHpRank = rank;
                if (g_rows[i].hpMax < 1)
                    g_rows[i].hpMax = hpMax;
            }
        }

        LeaveCriticalSection(&g_rowsLock);
    }

    if (g_debugP2PBridge)
        WriteLogf("HP_WRITE_ONE site=%08X chr=%08X hp=1 max=%d lingerMs=%lu", siteVa, (DWORD)chr, hpMax, g_hpOneLingerMs);
}

#ifdef _M_IX86
extern "C" __declspec(naked) void Hook_SteamP2PReadSuccess()
{
    __asm
    {
        // Hooked at VA 0072BBBA, after ReadP2PPacket succeeded.
        // At this point, original function has:
        //   EBX = SteamSessionLight* this
        //   EBP = packet buffer pointer
        //   [ESP+0x14] = bytesRead / message size from Steam
        //   [ESP+0x18] = remote CSteamID low32
        //   [ESP+0x1C] = remote CSteamID high32
        pushfd
        pushad

        mov eax, [esp + 0x40] // steamIdHigh: original [esp+0x1C]
        mov ebx, [esp + 0x3C] // steamIdLow:  original [esp+0x18]
        mov edx, [esp + 0x38] // bytesRead:   original [esp+0x14]
        mov ecx, [esp + 0x08] // packetBuf:   saved original EBP
        mov esi, [esp + 0x10] // this:        saved original EBX

        push eax
        push ebx
        push edx
        push ecx
        push esi
        call OnSteamP2PReadSuccess
        add esp, 20

        popad
        popfd
        jmp dword ptr[g_steamP2PReadSuccessTrampoline]
    }
}

extern "C" __declspec(naked) void Hook_HpWrite_EAX_00E6891D()
{
    __asm
    {
        pushfd
        pushad

        mov ecx, [esp + 0x08] // original EBP = chr
        mov eax, [esp + 0x1C] // original EAX = written HP

        push 0x00E6891D
        push eax
        push ecx
        call OnHpWriteHook
        add esp, 12

        popad
        popfd
        jmp dword ptr[g_hpWriteEax_00E6891D_Trampoline]
    }
}

extern "C" __declspec(naked) void Hook_HpWrite_EBX_00E68960()
{
    __asm
    {
        pushfd
        pushad

        mov ecx, [esp + 0x08] // original EBP = chr
        mov eax, [esp + 0x10] // original EBX = written HP

        push 0x00E68960
        push eax
        push ecx
        call OnHpWriteHook
        add esp, 12

        popad
        popfd
        jmp dword ptr[g_hpWriteEbx_00E68960_Trampoline]
    }
}

extern "C" __declspec(naked) void Hook_HpWrite_EBX_00E68981()
{
    __asm
    {
        pushfd
        pushad

        mov ecx, [esp + 0x08] // original EBP = chr
        mov eax, [esp + 0x10] // original EBX = written HP

        push 0x00E68981
        push eax
        push ecx
        call OnHpWriteHook
        add esp, 12

        popad
        popfd
        jmp dword ptr[g_hpWriteEbx_00E68981_Trampoline]
    }
}

extern "C" __declspec(naked) void Hook_HpWrite_EBX_00E68991()
{
    __asm
    {
        pushfd
        pushad

        mov ecx, [esp + 0x08] // original EBP = chr
        mov eax, [esp + 0x10] // original EBX = written HP

        push 0x00E68991
        push eax
        push ecx
        call OnHpWriteHook
        add esp, 12

        popad
        popfd
        jmp dword ptr[g_hpWriteEbx_00E68991_Trampoline]
    }
}
#endif

static bool WriteRel32Jump(void* src, void* dst, int len, const char* name)
{
    if (len < 5)
        return false;

    DWORD oldProtect = 0;
    if (!VirtualProtect(src, len, PAGE_EXECUTE_READWRITE, &oldProtect))
    {
        WriteLogf("Hook %s VirtualProtect failed err=%lu", name, GetLastError());
        return false;
    }

    BYTE* p = (BYTE*)src;
    intptr_t rel = (intptr_t)dst - ((intptr_t)src + 5);

    p[0] = 0xE9;
    *(int32_t*)(p + 1) = (int32_t)rel;

    for (int i = 5; i < len; i++)
        p[i] = 0x90;

    DWORD ignored = 0;
    VirtualProtect(src, len, oldProtect, &ignored);
    FlushInstructionCache(GetCurrentProcess(), src, len);

    WriteLogf("Hook %s JMP installed at %08X -> %08X len=%d", name, (DWORD)(uintptr_t)src, (DWORD)(uintptr_t)dst, len);
    return true;
}

static bool InstallInlineHook(void* target, void* detour, int len, void** trampoline, const char* name)
{
    BYTE* gateway = (BYTE*)VirtualAlloc(NULL, len + 5, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!gateway)
    {
        WriteLogf("Hook %s trampoline alloc failed err=%lu", name, GetLastError());
        return false;
    }

    CopyMemory(gateway, target, len);
    gateway[len] = 0xE9;
    *(int32_t*)(gateway + len + 1) = (int32_t)((intptr_t)target + len - ((intptr_t)gateway + len + 5));

    *trampoline = gateway;

    if (!WriteRel32Jump(target, detour, len, name))
        return false;

    WriteLogf("Hook %s trampoline=%08X", name, (DWORD)(uintptr_t)gateway);
    return true;
}


static void LogBytes8(const char* name, uintptr_t address)
{
    BYTE* b = (BYTE*)address;
    WriteLogf(
        "%s bytes at %08X: %02X %02X %02X %02X %02X %02X %02X %02X",
        name,
        (DWORD)address,
        b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]
    );
}

static bool PatchBytes(void* dst, const BYTE* src, int len, const char* name)
{
    DWORD oldProtect = 0;
    if (!VirtualProtect(dst, len, PAGE_EXECUTE_READWRITE, &oldProtect))
    {
        WriteLogf("Patch %s VirtualProtect failed at %08X err=%lu", name, (DWORD)(uintptr_t)dst, GetLastError());
        return false;
    }

    CopyMemory(dst, src, len);

    DWORD ignored = 0;
    VirtualProtect(dst, len, oldProtect, &ignored);
    FlushInstructionCache(GetCurrentProcess(), dst, len);
    WriteLogf("Patch %s wrote %d bytes at %08X", name, len, (DWORD)(uintptr_t)dst);
    return true;
}

#ifdef _M_IX86
extern "C" __declspec(naked) void Stub_ReturnHomePopup_Ret8()
{
    __asm
    {
        ret 8
    }
}
#endif

static bool PatchRel32Call(void* callSite, void* dst, const char* name)
{
    BYTE* p = (BYTE*)callSite;
    if (p[0] != 0xE8)
    {
        WriteLogf("Patch %s refused: %08X is not CALL rel32, byte=%02X", name, (DWORD)(uintptr_t)callSite, p[0]);
        return false;
    }

    BYTE patch[5];
    patch[0] = 0xE8;
    *(int32_t*)(patch + 1) = (int32_t)((intptr_t)dst - ((intptr_t)callSite + 5));
    return PatchBytes(callSite, patch, 5, name);
}

static bool NopBytes(void* dst, int len, const char* name)
{
    BYTE patch[16];
    if (len <= 0 || len > (int)sizeof(patch))
        return false;

    for (int i = 0; i < len; i++)
        patch[i] = 0x90;

    return PatchBytes(dst, patch, len, name);
}


static bool ShouldSuppressRequestPopupMessageId(int msgId)
{
    // These are the dismissable return/send-home request-menu popups, not the normal overlay roster.
    // Confirmed/nearby FMG strings:
    //   150013   <?leaveName?> has returned home
    //   20000420 Sent home by summoner. Returning to your world.
    //   20000421 Sent home by summoner. Returning to your world.
    //   20000425 Phantom <?leaveName?> has returned home
    //   20000430 You returned home
    //   20000435 Phantom <?leaveName?> has returned home
    //   20000450 You were sent home
    //   20001020 Phantom <?leaveName?> has returned home
    switch (msgId)
    {
    case 150013:
    case 20000420:
    case 20000421:
    case 20000425:
    case 20000430:
    case 20000435:
    case 20000450:
    case 20001020:
        return true;
    default:
        return false;
    }
}

#ifdef _M_IX86
typedef void(__stdcall* RecallMenuEvent_00D74950_Fn)(int category, int msgId);

static void __stdcall Hook_RecallMenuEvent_00D74950(int category, int msgId)
{
    if (ShouldSuppressRequestPopupMessageId(msgId))
    {
        WriteLogf("Suppress RecallMenuEvent popup category=%d msgId=%d", category, msgId);
        return;
    }

    ((RecallMenuEvent_00D74950_Fn)g_recallMenuEvent_00D74950_Trampoline)(category, msgId);
}
#endif

static bool InstallRecallMenuEventPopupFilter()
{
#ifdef _M_IX86
    uintptr_t target = Rva(OFF_RECALL_MENU_EVENT_00D74950);
    BYTE* b = (BYTE*)target;

    WriteLogf(
        "RecallMenuEvent_00D74950 bytes at %08X: %02X %02X %02X %02X %02X %02X %02X %02X",
        (DWORD)target,
        b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]
    );

    // Actual PTDE prologue from Ghidra:
    //   55                   push ebp
    //   8B EC                mov  ebp, esp
    //   83 E4 F8             and  esp, FFFFFFF8h
    // The function ends in RET 08, so the detour is __stdcall.
    if (b[0] == 0x55 && b[1] == 0x8B && b[2] == 0xEC && b[3] == 0x83 && b[4] == 0xE4 && b[5] == 0xF8)
        return InstallInlineHook((void*)target, (void*)Hook_RecallMenuEvent_00D74950, 6, &g_recallMenuEvent_00D74950_Trampoline, "RecallMenuEvent_00D74950_filter_return_home_popups_stdcall");

    // Fallback: do not guess. Paste these bytes if this refuses.
    WriteLogLine("RecallMenuEvent_00D74950 filter not installed: unexpected prologue bytes; paste RecallMenuEvent bytes above.");
#else
    WriteLogLine("RecallMenuEvent_00D74950 filter not installed: this code requires 32-bit _M_IX86 build.");
#endif
    return false;
}


#ifdef _M_IX86
// FUN_00d4c190 calling convention from Ghidra/callsite:
//   ECX = message id
//   [ESP+4] = popup mode/type, commonly 0x1E
//   RET, caller cleans stack with ADD ESP,4
//
// This naked hook returns directly for the filtered messages, leaving the caller's stack
// exactly as the original plain RET would. Do NOT use __stdcall here.
extern "C" __declspec(naked) void Hook_RequestPopup_00D4C190_FilterReturnHome()
{
    __asm
    {
        // Only suppress the request-popup form used by the return-home path.
        cmp dword ptr[esp + 4], 01Eh
        jne allow_original

        // 150013 = 000249FDh
        cmp ecx, 000249FDh
        je suppress

        // 20000420.. etc. These are already hex values, not RVAs.
        cmp ecx, 01312EA4h
        je suppress
        cmp ecx, 01312EA5h
        je suppress
        cmp ecx, 01312EA9h
        je suppress
        cmp ecx, 01312EAEh
        je suppress
        cmp ecx, 01312EB3h
        je suppress
        cmp ecx, 01312EC2h
        je suppress
        cmp ecx, 013130FCh
        je suppress

        allow_original :
        jmp dword ptr[g_requestPopup_00D4C190_Trampoline]

            suppress :
            // Original function uses plain RET. Caller will still ADD ESP,4.
            ret
    }
}
#endif

static bool InstallRequestPopup_00D4C190_Filter()
{
#ifdef _M_IX86
    uintptr_t target = Rva(OFF_REQUEST_POPUP_00D4C190);
    BYTE* b = (BYTE*)target;

    WriteLogf(
        "RequestPopup_00D4C190 bytes at %08X: %02X %02X %02X %02X %02X %02X %02X %02X",
        (DWORD)target,
        b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]
    );

    // Actual PTDE prologue from Ghidra:
    //   55                   push ebp
    //   8B EC                mov  ebp, esp
    //   83 E4 F8             and  esp, FFFFFFF8h
    if (b[0] == 0x55 && b[1] == 0x8B && b[2] == 0xEC && b[3] == 0x83 && b[4] == 0xE4 && b[5] == 0xF8)
        return InstallInlineHook((void*)target, (void*)Hook_RequestPopup_00D4C190_FilterReturnHome, 6, &g_requestPopup_00D4C190_Trampoline, "RequestPopup_00D4C190_filter_return_home_popups_ecx_msgid");

    WriteLogLine("RequestPopup_00D4C190 filter not installed: unexpected prologue bytes; paste RequestPopup bytes above.");
#else
    WriteLogLine("RequestPopup_00D4C190 filter not installed: this code requires 32-bit _M_IX86 build.");
#endif
    return false;
}

static bool InstallReturnedHomePopupSuppressorForCaller(uintptr_t callerRva, int scanLen, const char* label)
{
#ifdef _M_IX86
    uintptr_t caller = Rva(callerRva);
    uintptr_t display = Rva(OFF_RECALL_MENU_EVENT_00D74950);
    BYTE* bytes = (BYTE*)caller;

    WriteLogf(
        "%s suppressor scan caller=%08X display=%08X scanLen=%X",
        label,
        (DWORD)caller,
        (DWORD)display,
        scanLen
    );
    LogBytes8(label, caller);

    bool anyOk = false;
    for (int i = 0; i < scanLen - 5; i++)
    {
        if (bytes[i] != 0xE8)
            continue;

        uintptr_t callSite = caller + i;
        int32_t rel = *(int32_t*)(bytes + i + 1);
        uintptr_t target = callSite + 5 + rel;

        if (target != display)
            continue;

        WriteLogf("%s display CALL found at %08X -> %08X", label, (DWORD)callSite, (DWORD)target);
        LogBytes8("ReturnedHome callsite before", callSite);

        // FUN_00d74950 ends with RET 08. Replacing the call with a tiny RET 08-compatible stub is
        // safer than NOPing, because most callers expect the callee to clean category+msgId.
        char patchName[160];
        wsprintfA(patchName, "%s_CALL_ret8_stub_to_00D74950", label);
        bool ok = PatchRel32Call((void*)callSite, (void*)Stub_ReturnHomePopup_Ret8, patchName);
        LogBytes8("ReturnedHome callsite after", callSite);
        anyOk = ok || anyOk;
    }

    if (!anyOk)
        WriteLogf("%s suppressor not installed: no CALL to FUN_00d74950 found in scan window.", label);
    return anyOk;
#else
    WriteLogf("%s suppressor not installed: this code requires 32-bit _M_IX86 build.", label);
    return false;
#endif
}

static bool InstallReturnedHomePopupSuppressor()
{
#ifdef _M_IX86
    bool ok = false;
    ok = InstallReturnedHomePopupSuppressorForCaller(OFF_RETURNED_HOME_POPUP_CALLER_00EA1BF0, RETURNED_HOME_CALLER_SCAN_LEN_00EA1BF0, "ReturnedHome_00EA1BF0") || ok;
    ok = InstallReturnedHomePopupSuppressorForCaller(OFF_RETURNED_HOME_POPUP_CALLER_00EA2510, RETURNED_HOME_CALLER_SCAN_LEN_00EA2510, "ReturnedHome_00EA2510") || ok;
    return ok;
#else
    WriteLogLine("ReturnedHome suppressor not installed: this code requires 32-bit _M_IX86 build.");
    return false;
#endif
}

static bool InstallHpWriteHookIfBytesMatch(uintptr_t rva, void* detour, void** trampoline, const char* name, BYTE regOpcode)
{
#ifdef _M_IX86
    uintptr_t target = Rva(rva);
    BYTE* b = (BYTE*)target;

    WriteLogf(
        "%s bytes at %08X: %02X %02X %02X %02X %02X %02X %02X %02X",
        name,
        (DWORD)target,
        b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]
    );

    // Expected:
    //   EAX: 89 85 D4 02 00 00    mov [ebp+000002D4], eax
    //   EBX: 89 9D D4 02 00 00    mov [ebp+000002D4], ebx
    if (b[0] == 0x89 && b[1] == regOpcode && b[2] == 0xD4 && b[3] == 0x02 && b[4] == 0x00 && b[5] == 0x00)
        return InstallInlineHook((void*)target, detour, 6, trampoline, name);

    WriteLogf("%s not installed: unexpected bytes; paste bytes above.", name);
#else
    (void)rva; (void)detour; (void)trampoline; (void)name; (void)regOpcode;
#endif
    return false;
}

static void InstallHooks()
{
#ifdef _M_IX86
    if (g_hooksInstalled)
        return;

    bool anyOk = false;

    uintptr_t p2pSuccess = Rva(OFF_STEAM_P2P_READ_SUCCESS);
    BYTE* p2pBytes = (BYTE*)p2pSuccess;

    WriteLogf(
        "SteamP2PReadSuccess bytes at %08X: %02X %02X %02X %02X %02X %02X %02X %02X",
        (DWORD)p2pSuccess,
        p2pBytes[0], p2pBytes[1], p2pBytes[2], p2pBytes[3],
        p2pBytes[4], p2pBytes[5], p2pBytes[6], p2pBytes[7]
    );

    if (p2pBytes[0] == 0x8B && p2pBytes[1] == 0x7C && p2pBytes[2] == 0x24 && p2pBytes[3] == 0x14 &&
        p2pBytes[4] == 0x83 && p2pBytes[5] == 0xFF && p2pBytes[6] == 0x02)
    {
        if (InstallInlineHook((void*)p2pSuccess, (void*)Hook_SteamP2PReadSuccess, 7, &g_steamP2PReadSuccessTrampoline, "SteamP2PReadSuccess_0072BBBA"))
            anyOk = true;
    }
    else
    {
        WriteLogLine("SteamP2PReadSuccess_0072BBBA not installed: unexpected bytes; paste SteamP2PReadSuccess bytes.");
    }

    bool returnedHomePopupOk = InstallReturnedHomePopupSuppressor();
    if (returnedHomePopupOk)
        anyOk = true;

    bool recallMenuFilterOk = InstallRecallMenuEventPopupFilter();
    if (recallMenuFilterOk)
        anyOk = true;

    bool requestPopupFilterOk = InstallRequestPopup_00D4C190_Filter();
    if (requestPopupFilterOk)
        anyOk = true;

    bool hpOk = false;
    hpOk = InstallHpWriteHookIfBytesMatch(OFF_HP_WRITE_EAX_00E6891D, (void*)Hook_HpWrite_EAX_00E6891D, &g_hpWriteEax_00E6891D_Trampoline, "HpWrite_EAX_00E6891D", 0x85) || hpOk;
    hpOk = InstallHpWriteHookIfBytesMatch(OFF_HP_WRITE_EBX_00E68960, (void*)Hook_HpWrite_EBX_00E68960, &g_hpWriteEbx_00E68960_Trampoline, "HpWrite_EBX_00E68960", 0x9D) || hpOk;
    hpOk = InstallHpWriteHookIfBytesMatch(OFF_HP_WRITE_EBX_00E68981, (void*)Hook_HpWrite_EBX_00E68981, &g_hpWriteEbx_00E68981_Trampoline, "HpWrite_EBX_00E68981", 0x9D) || hpOk;
    hpOk = InstallHpWriteHookIfBytesMatch(OFF_HP_WRITE_EBX_00E68991, (void*)Hook_HpWrite_EBX_00E68991, &g_hpWriteEbx_00E68991_Trampoline, "HpWrite_EBX_00E68991", 0x9D) || hpOk;

    if (hpOk)
        anyOk = true;

    g_hooksInstalled = anyOk;
    WriteLogf("Hooks installed: any=%d returnedHomePopup=%d recallMenuFilter=%d requestPopupFilter=%d hpWrite=%d", anyOk ? 1 : 0, returnedHomePopupOk ? 1 : 0, recallMenuFilterOk ? 1 : 0, requestPopupFilterOk ? 1 : 0, hpOk ? 1 : 0);
#else
    WriteLogLine("Hooks not installed: this code requires 32-bit _M_IX86 build.");
#endif
}

static void MakeOverlayOwnedByGame()
{
    if (g_overlayWnd == NULL)
        return;

    if (g_gameWnd == NULL || !IsWindow(g_gameWnd))
        return;

    if (g_overlayOwnerWnd == g_gameWnd)
        return;

    SetWindowLongPtrA(g_overlayWnd, GWLP_HWNDPARENT, (LONG_PTR)g_gameWnd);
    g_overlayOwnerWnd = g_gameWnd;
    WriteLogf("Overlay owner set to game window: %08X", (DWORD)g_gameWnd);
}

static void UpdateOverlayPosition()
{
    if (g_overlayWnd == NULL)
        return;

    HWND found = FindGameWindow();

    if (found == NULL || found == g_overlayWnd || !IsWindow(found) || !IsWindowVisible(found) || IsIconic(found))
    {
        g_gameWnd = NULL;
        g_overlayOwnerWnd = NULL;
        ShowWindow(g_overlayWnd, SW_HIDE);
        return;
    }

    g_gameWnd = found;

    RECT client;
    if (!GetClientRect(g_gameWnd, &client))
    {
        ShowWindow(g_overlayWnd, SW_HIDE);
        return;
    }

    POINT topLeft;
    topLeft.x = 0;
    topLeft.y = 0;
    ClientToScreen(g_gameWnd, &topLeft);

    int width = client.right - client.left;
    int height = client.bottom - client.top;
    if (width <= 0 || height <= 0)
    {
        ShowWindow(g_overlayWnd, SW_HIDE);
        return;
    }

    // Apply the window styles + colour-key once (they never change at runtime). Doing
    // this every timer tick forced needless window-manager work and recomposition.
    if (!g_overlayStyleApplied)
    {
        DWORD exStyle = GetWindowLongA(g_overlayWnd, GWL_EXSTYLE);
        exStyle |= WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
        if (g_forceTopmost) exStyle |= WS_EX_TOPMOST; else exStyle &= ~WS_EX_TOPMOST;
        SetWindowLongA(g_overlayWnd, GWL_EXSTYLE, exStyle);
        SetLayeredWindowAttributes(g_overlayWnd, OVERLAY_TRANSPARENT_KEY, 255, LWA_COLORKEY);
        MakeOverlayOwnedByGame();
        g_overlayStyleApplied = true;
    }

    // Only move/resize when the target actually changed (and never with SWP_FRAMECHANGED,
    // which forced a non-client recalc + recomposition on every tick).
    if (topLeft.x != g_lastOverlayRect.left || topLeft.y != g_lastOverlayRect.top ||
        width != g_lastOverlayRect.right || height != g_lastOverlayRect.bottom)
    {
        SetWindowPos(
            g_overlayWnd,
            g_forceTopmost ? HWND_TOPMOST : HWND_TOP,
            topLeft.x, topLeft.y, width, height,
            SWP_NOACTIVATE | SWP_SHOWWINDOW
        );
        g_lastOverlayRect.left = topLeft.x;
        g_lastOverlayRect.top = topLeft.y;
        g_lastOverlayRect.right = width;
        g_lastOverlayRect.bottom = height;
    }
}

static void DrawTextShadow(HDC hdc, int x, int y, COLORREF color, const char* text)
{
    if (DsDraw())
    {
        // Borderless in DS mode (shadow dropped); this helper is never the steam name.
        DsPush(x, y, text, lstrlenA(text), color, 0, 0);
        return;
    }
    SetTextColor(hdc, RGB(1, 1, 1));
    TextOutA(hdc, x + 1, y + 1, text, lstrlenA(text));

    SetTextColor(hdc, color);
    TextOutA(hdc, x, y, text, lstrlenA(text));
}

static void DrawTextOutlineThick(HDC hdc, int x, int y, COLORREF outline, COLORREF fill, const char* text)
{
    const int len = lstrlenA(text);

    if (DsDraw())
    {
        DsPush(x, y, text, len, fill, g_dsNameCtx ? outline : 0, g_dsNameCtx ? 2 : 0);
        return;
    }

    // Thicker readable border for host and non-invader phantoms.
    // Two-pixel full outline: cardinal + diagonal offsets at radius 1 and 2.
    SetTextColor(hdc, outline);

    for (int oy = -2; oy <= 2; oy++)
    {
        for (int ox = -2; ox <= 2; ox++)
        {
            if (ox == 0 && oy == 0)
                continue;

            if (ox * ox + oy * oy > 5)
                continue;

            TextOutA(hdc, x + ox, y + oy, text, len);
        }
    }

    SetTextColor(hdc, fill);
    TextOutA(hdc, x, y, text, len);
}

static void DrawTextOutlineInvaderBlackWhite(HDC hdc, int x, int y, COLORREF outline, COLORREF fill, const char* text)
{
    const int len = lstrlenA(text);

    if (DsDraw())
    {
        DsPush(x, y, text, len, fill, g_dsNameCtx ? outline : 0, g_dsNameCtx ? 3 : 0);
        return;
    }

    // Invader: maximum visibility; solid black fill with thick red border.
    // The overlay transparent key is bright magenta, so pure black is safe.
    SetTextColor(hdc, outline);

    for (int oy = -3; oy <= 3; oy++)
    {
        for (int ox = -3; ox <= 3; ox++)
        {
            if (ox == 0 && oy == 0)
                continue;

            if (ox * ox + oy * oy > 10)
                continue;

            TextOutA(hdc, x + ox, y + oy, text, len);
        }
    }

    SetTextColor(hdc, fill);

    // Draw a heavy center without expanding the row width too much.
    TextOutA(hdc, x, y, text, len);
    TextOutA(hdc, x + 1, y, text, len);
    TextOutA(hdc, x, y + 1, text, len);
    TextOutA(hdc, x + 1, y + 1, text, len);
}

static void DrawTextOutlineHpOneBold(HDC hdc, int x, int y, const char* text)
{
    const int len = lstrlenA(text);

    if (DsDraw())
    {
        // Borderless: draw the green itself as the fill so it stays visible without the outline.
        DsPush(x, y, text, len, RGB(40, 255, 80), 0, 0);
        return;
    }

    // Competition marker: 1 HP rows become bold near-black with green border.
    // v36 uses a bright magenta overlay colorkey, so pure RGB(0,0,0) is safe and opaque.
    SetTextColor(hdc, RGB(40, 255, 80));
    TextOutA(hdc, x - 1, y, text, len);
    TextOutA(hdc, x + 1, y, text, len);
    TextOutA(hdc, x, y - 1, text, len);
    TextOutA(hdc, x, y + 1, text, len);
    TextOutA(hdc, x - 1, y - 1, text, len);
    TextOutA(hdc, x + 1, y - 1, text, len);
    TextOutA(hdc, x - 1, y + 1, text, len);
    TextOutA(hdc, x + 1, y + 1, text, len);

    SetTextColor(hdc, RGB(0, 0, 0));
    TextOutA(hdc, x, y, text, len);
    TextOutA(hdc, x + 1, y, text, len);
    TextOutA(hdc, x, y + 1, text, len);
    TextOutA(hdc, x + 1, y + 1, text, len);
}

// Colour for the live 1HP marker, chosen by the actor's race rank: dark red for the first to hit
// 1HP in a window, bright green for the second. Rank 0 (uncontested / not yet ranked) keeps the
// original bright-green marker so single-player 1HP still flashes green.
static COLORREF OneHpMarkerColor(const OverlayRow& row)
{
    if (row.oneHpRank == 1) return RGB(170, 20, 20);   // first to 1HP in the window: dark red
    return RGB(40, 255, 80);                            // second within 1.5s / uncontested: bright green
}

// Classic Font mode: the covenant/role icon index for a row (0..7), or -1 for none. Mirrors the
// same route classification DrawOverlayName uses for colours. 0 White,1 Red summon,2 Red invader,
// 3 Darkmoon,4 Gravelord,5 Forest hunter,6 Sunlight,7 Dragon.
static int IconIndexForRow(const OverlayRow& row)
{
    if (row.disconnected) return -1;
    if (IsSunlightSummonWorldRow(row)) return 6;
    if (LiveChrTeamStyleKindForRow(row) == STICKY_ROUTE_HOST_LIVE_TYPE)
    {
        // Host appearance: chrType 8 = hollow, chrType 0 = human (see IsRecognizedLiveChrTeam).
        if (g_iconsReady && ICON_LOCAL_MARKER < g_iconCount)
            return (row.chrType == 8) ? ICON_HOST_HOLLOW : ICON_HOST_HUMAN;
        return -1;
    }
    if (IsWhiteSummonWorldRow(row)) return 0;
    if (IsDragonSummonWorldRow(row)) return 7;
    if (IsForestHunterWorldRow(row)) return 5;
    if (IsGravelordBlueWorldRow(row)) return 4;
    if (IsDarkmoonBlueWorldRow(row)) return 3;
    if (IsGenericBlueAppearanceWorldRow(row)) return 3;
    if (IsRedSummonWorldRow(row)) return 1;
    if (IsInvaderWorldRow(row)) return 2;
    return -1;   // host / unclassified phantom -> no icon
}

static void DrawOverlayName(HDC hdc, int x, int y, const OverlayRow& row, const char* text)
{
    if (row.disconnected)
    {
        // Disconnected placeholder row: muted gray text, black outline.
        DrawTextOutlineThick(hdc, x, y, RGB(0, 0, 0), RGB(150, 150, 150), text);
        return;
    }

    // The 1HP race NEVER tints text -- only the HP bar changes colour (see DrawOverlayHpBar). Names,
    // ping/markers and HP numbers keep their normal role colours throughout a 1HP flash.

    if (LiveChrTeamStyleKindForRow(row) == STICKY_ROUTE_HOST_LIVE_TYPE)
    {
        // Live ChrType/TeamType was changed to human/hollow host appearance.
        DrawTextOutlineThick(hdc, x, y, RGB(0, 0, 0), RGB(255, 165, 60), text);
        return;
    }

    if (IsSunlightSummonWorldRow(row))
    {
        // Warrior of Sunlight white summon: yellow text with black border.
        DrawTextOutlineThick(hdc, x, y, RGB(0, 0, 0), RGB(255, 220, 40), text);
        return;
    }

    if (IsWhiteSummonWorldRow(row))
    {
        // Normal white summon: white text with black border.
        DrawTextOutlineThick(hdc, x, y, RGB(0, 0, 0), RGB(245, 245, 245), text);
        return;
    }

    if (IsDragonSummonWorldRow(row))
    {
        // Path of the Dragon summon: tan text with black border.
        DrawTextOutlineThick(hdc, x, y, RGB(0, 0, 0), RGB(210, 180, 120), text);
        return;
    }

    if (IsForestHunterWorldRow(row))
    {
        // Cat Ring / Forest Hunter invader: black text with cyan border.
        DrawTextOutlineThick(hdc, x, y, RGB(0, 220, 255), RGB(0, 0, 0), text);
        return;
    }

    if (IsGravelordBlueWorldRow(row))
    {
        // Gravelord Servant / Spirit of Vengeance route: black text with purple border.
        DrawTextOutlineThick(hdc, x, y, RGB(170, 70, 255), RGB(0, 0, 0), text);
        return;
    }

    if (IsDarkmoonBlueWorldRow(row))
    {
        // Darkmoon Spirit of Vengeance: black text with blue border.
        DrawTextOutlineThick(hdc, x, y, RGB(80, 150, 255), RGB(0, 0, 0), text);
        return;
    }

    if (IsGenericBlueAppearanceWorldRow(row))
    {
        // Conservative blue-route fallback: do not ever render blue phantoms as
        // blue text with a black border. If the exact blue route is not resolved
        // yet, use the Darkmoon-style black text with blue border until it is.
        DrawTextOutlineThick(hdc, x, y, RGB(80, 150, 255), RGB(0, 0, 0), text);
        return;
    }

    if (IsRedSummonWorldRow(row))
    {
        // Red-sign / red summon: red text with black border. Must be checked
        // before generic red invader styling.
        DrawTextOutlineThick(hdc, x, y, RGB(0, 0, 0), RGB(255, 70, 70), text);
        return;
    }

    if (IsInvaderWorldRow(row))
    {
        // Red-eye / hostile red invader: black text with red border.
        DrawTextOutlineInvaderBlackWhite(hdc, x, y, RGB(255, 40, 40), RGB(0, 0, 0), text);
        return;
    }

    if (row.isPhantom != 0)
    {
        // Normal red summons and uncertain phantoms: role color with black border.
        DrawTextOutlineThick(hdc, x, y, RGB(0, 0, 0), ColorForWorldRow(row), text);
        return;
    }

    // Host: orange text with black border.
    DrawTextOutlineThick(hdc, x, y, RGB(0, 0, 0), ColorForWorldRow(row), text);
}


static void DrawOverlayHp(HDC hdc, int x, int y, const OverlayRow& row, const char* text)
{
    // The 1HP race never colours the HP number (or any text) -- only the HP bar. In number mode the
    // HP just reads normally.
    DrawOverlayName(hdc, x, y, row, text);
}

// Print the just-lost damage inside an HP bar in bar-yellow (matching the yellow damage chunk),
// with a black outline for legibility over both the green fill and the dark backing. Sits on the
// left, but flips to the right once current HP drops below half so the digits stay clear of the
// shrinking fill / lingering yellow chip.
static void DrawHpBarInlineValue(HDC hdc, int x, int y, int w, int h, HFONT font,
                                 int value, bool onRight)
{
    if (!font)
        return;
    char buf[16];
    wsprintfA(buf, "%d", value);
    HGDIOBJ oldF = SelectObject(hdc, font);
    SIZE ts;
    ZeroMemory(&ts, sizeof(ts));
    GetTextExtentPoint32A(hdc, buf, lstrlenA(buf), &ts);
    const int pad = 3;
    int tx = onRight ? (x + w - ts.cx - pad) : (x + pad);
    if (tx < x + pad) tx = x + pad;                 // never spill past the left edge on a narrow bar
    int ty = y + (h - ts.cy) / 2;
    DrawTextOutlineThick(hdc, tx, ty, RGB(0, 0, 0), RGB(255, 255, 255), buf);   // damage number = white
    SelectObject(hdc, oldF);
}

// Detailed HP-bar style: the current HP value, drawn in white with a black outline beside the name.
// It sits on the OUTER side of the name (away from the HP bar): to the left of the name when the
// overlay is right-anchored (name is left-most), otherwise to the right.
static void DrawNameHpNumber(HDC hdc, int nameX, int nameW, int y, HFONT font,
                             const OverlayRow& row, bool hpLeftOfName, int gap)
{
    if (!font || row.hp < 0)
        return;
    char buf[16];
    wsprintfA(buf, "%d", row.hp);
    HGDIOBJ oldF = SelectObject(hdc, font);
    SIZE ts;
    ZeroMemory(&ts, sizeof(ts));
    GetTextExtentPoint32A(hdc, buf, lstrlenA(buf), &ts);
    int dx = hpLeftOfName ? (nameX - gap - ts.cx) : (nameX + nameW + gap);
    if (dx < 0) dx = 0;
    DrawTextOutlineThick(hdc, dx, y, RGB(0, 0, 0), RGB(255, 255, 255), buf);
    SelectObject(hdc, oldF);
}

// Fill a rect with one of the game's actual gauge-fill gradients, sampled row-for-row from the fill
// strips in menu/Menu08.dds and stretched to the bar height.
static void FillGaugeGrad(HDC hdc, int x, int y, int w, int h, const int prof[12][3])
{
    if (w <= 0 || h <= 0) return;
    for (int i = 0; i < h; i++)
    {
        double fp = (h > 1) ? (double)i / (h - 1) * 11.0 : 0.0;
        int a = (int)fp; if (a > 10) a = 10; double u = fp - a;
        int r = (int)(prof[a][0] + (prof[a+1][0] - prof[a][0]) * u + 0.5);
        int g = (int)(prof[a][1] + (prof[a+1][1] - prof[a][1]) * u + 0.5);
        int b = (int)(prof[a][2] + (prof[a+1][2] - prof[a][2]) * u + 0.5);
        RECT rr = { x, y + i, x + w, y + i + 1 };
        HBRUSH hb = CreateSolidBrush(RGB(r, g, b)); FillRect(hdc, &rr, hb); DeleteObject(hb);
    }
}
// Red HP gradient (light dusty top -> deep maroon bottom).
static void FillGaugeRed(HDC hdc, int x, int y, int w, int h)
{
    static const int PROF[12][3] = {
        {123,93,90},{112,80,77},{101,66,63},{90,53,49},{74,36,41},{69,28,30},
        {63,20,19},{58,12,8},{58,4,8},{60,3,5},{66,0,0},{66,0,0} };
    FillGaugeGrad(hdc, x, y, w, h, PROF);
}
// Olive-gold gradient used for the recently-lost ("damage") chunk -- the 4th fill strip in Menu08.
static void FillGaugeYellow(HDC hdc, int x, int y, int w, int h)
{
    static const int PROF[12][3] = {
        {107,101,25},{99,93,25},{90,85,25},{82,77,25},{74,65,16},{66,59,14},
        {58,54,11},{49,49,8},{58,53,8},{66,59,11},{74,66,14},{82,73,16} };
    FillGaugeGrad(hdc, x, y, w, h, PROF);
}

// HP rendered as a Souls-style gauge: dark backing + a fill proportional to hp/hpMax, with a
// 1px black outline. Colours shift green->amber->red as the bar empties; a live 1HP marker
// flashes bright green. Drawn into the same color-keyed DIB, so it must avoid the magenta key.
// valueFont (may be null) is used to print the in-bar number for the damage/detailed styles.
static void DrawOverlayHpBar(HDC hdc, int x, int y, int w, int h, const OverlayRow& row, HFONT valueFont)
{
    if (row.hpMax <= 0 || w < 4 || h < 3)
        return;
    double frac = (double)row.hp / (double)row.hpMax;
    if (frac < 0.0) frac = 0.0;
    if (frac > 1.0) frac = 1.0;

    ULONGLONG now = GetTickCount64();
    double ghostFrac = 0.0;
    if (row.hpGhost > row.hp && row.hpGhostUntilTick > now)
    {
        ghostFrac = (double)row.hpGhost / (double)row.hpMax;
        if (ghostFrac > 1.0) ghostFrac = 1.0;
    }

    // Textured gauge: a fixed two-segment ruler scaled to sit 1:1 with the in-game HP bar (its width
    // is what the HP field reserves). Backing + fills are GDI (color-keyed); the frame is deferred and
    // alpha-composited after the key pass. Gated on the D3D target so the real gauge shows in any font
    // mode; the GDI-window PaintOverlay path (g_rtBits null) uses the hand-drawn fallback below.
    if (g_rtBits != nullptr && g_gaugeReady)
    {
        int segW = GaugeSegWpx(), capW = GaugeCapWpx();
        int gaugeW = 2 * segW + capW;
        int gaugeH = GaugeHpx();
        int gy = y + (h - gaugeH) / 2;                       // centre in the row's HP slot

        RECT bg = { x, gy, x + gaugeW, gy + gaugeH };         // empty backing: deep maroon
        HBRUSH bgb = CreateSolidBrush(RGB(30, 8, 6)); FillRect(hdc, &bg, bgb); DeleteObject(bgb);

        int fw = (int)(gaugeW * frac + 0.5);                 // current HP width
        int gw = (int)(gaugeW * ghostFrac + 0.5);            // pre-damage width (top of the lost chunk)

        // 1HP race flash: for the whole latched 1.5s the ENTIRE bar goes one solid colour -- dark red
        // for the first actor to hit 1HP, bright green for a second within 1.5s -- overriding the normal
        // gauge/damage-chip entirely. The colour was decided once at the first hit and never changes.
        bool oneHpFlash = (row.hpOneUntilTick != 0 && now <= row.hpOneUntilTick);
        if (oneHpFlash)
        {
            RECT fr = { x, gy, x + gaugeW, gy + gaugeH };
            HBRUSH fb = CreateSolidBrush(OneHpMarkerColor(row)); FillRect(hdc, &fr, fb); DeleteObject(fb);
        }
        else
        {
            // Recently-lost chunk (olive-gold, Menu08 4th strip), then the red gauge gradient.
            if (gw > fw) FillGaugeYellow(hdc, x + fw, gy, gw - fw, gaugeH);
            if (fw > 0)  FillGaugeRed(hdc, x, gy, fw, gaugeH);
        }

        // Frame: two ruler tiles + a right divider cap, deferred as scaled real-alpha blits.
        DsGaugeCmd t0 = { g_gaugeTile, g_gaugeTileW, g_gaugeTileH, x,            gy, segW, gaugeH };
        DsGaugeCmd t1 = { g_gaugeTile, g_gaugeTileW, g_gaugeTileH, x + segW,     gy, segW, gaugeH };
        DsGaugeCmd cc = { g_gaugeCap,  g_gaugeCapW,  g_gaugeCapH,  x + 2 * segW, gy, capW, gaugeH };
        g_dsGaugeCmds.push_back(t0); g_dsGaugeCmds.push_back(t1); g_dsGaugeCmds.push_back(cc);

        if ((g_hpBarStyle == HPBAR_DAMAGE || g_hpBarStyle == HPBAR_DETAILED) &&
            row.hpGhost > row.hp && row.hpGhostUntilTick > now)
        {
            bool onRight = (row.hp * 2 < row.hpMax);
            DrawHpBarInlineValue(hdc, x, gy, gaugeW, gaugeH, valueFont, row.hpGhost - row.hp, onRight);
        }
        return;
    }

    // ---- GDI fallback (PaintOverlay window / gauge texture unavailable): hand-drawn 2-segment ruler.
    RECT bg = { x, y, x + w, y + h };
    HBRUSH bgb = CreateSolidBrush(RGB(30, 8, 6)); FillRect(hdc, &bg, bgb); DeleteObject(bgb);

    int fw = (int)(w * frac + 0.5);
    int gw = (int)(w * ghostFrac + 0.5);
    if (row.hpOneUntilTick != 0 && now <= row.hpOneUntilTick)
    {
        // Solid full-bar 1HP flash (see textured path).
        RECT fr = { x, y, x + w, y + h };
        HBRUSH fb = CreateSolidBrush(OneHpMarkerColor(row)); FillRect(hdc, &fr, fb); DeleteObject(fb);
    }
    else
    {
        if (gw > fw) FillGaugeYellow(hdc, x + fw, y, gw - fw, h);
        if (fw > 0)  FillGaugeRed(hdc, x, y, fw, h);
    }
    {
        HPEN blk = CreatePen(PS_SOLID, 1, RGB(0, 0, 0));
        HGDIOBJ opn = SelectObject(hdc, blk);
        MoveToEx(hdc, x, y, NULL);         LineTo(hdc, x + w, y);
        MoveToEx(hdc, x, y + h - 1, NULL); LineTo(hdc, x + w, y + h - 1);
        for (int s = 0; s <= 2; s++) { int mx = x + (int)(w * s / 2.0 + 0.5); if (mx > x + w - 1) mx = x + w - 1; MoveToEx(hdc, mx, y, NULL); LineTo(hdc, mx, y + h); }
        int tickLen = max(2, h / 3);
        for (int s = 0; s < 2; s++)
        {
            int sx = x + (int)(w * s / 2.0 + 0.5);
            int segW = (int)(w / 2.0 + 0.5);
            for (int k = 1; k <= 3; k++) { int tx = sx + (int)(segW * k / 4.0 + 0.5); MoveToEx(hdc, tx, y, NULL); LineTo(hdc, tx, y + tickLen); }
        }
        SelectObject(hdc, opn);
        DeleteObject(blk);
    }
    if ((g_hpBarStyle == HPBAR_DAMAGE || g_hpBarStyle == HPBAR_DETAILED) &&
        row.hpGhost > row.hp && row.hpGhostUntilTick > now)
    {
        bool onRight = (row.hp * 2 < row.hpMax);
        DrawHpBarInlineValue(hdc, x, y, w, h, valueFont, row.hpGhost - row.hp, onRight);
    }
}

// Spacewar controller-setup instruction panel. The first line is the gold heading;
// the remaining lines are the white step-by-step body. Both backends share this.
static const char* const kControllerSetupLines[] = {
    "=[Spacewar Controller Setup]=",
    "Press SHIFT + TAB",
    "Click Controller Settings",
    "Select your controller",
    "Select Templates at the top",
    "Select Gamepad in the list",
    "Select Apply Configuration at the bottom right",
    "",   // the "hide this menu" line: built per input device (see ControllerSetupHideLine)
};
static const int kControllerSetupLineCount =
    (int)(sizeof(kControllerSetupLines) / sizeof(kControllerSetupLines[0]));

// Last line: how to hide the panel, for whichever input the player is using.
static const char* const kSetupHidePad  = "Hold LB + RB + LT + RT to hide this menu";   // text fallback
static const char* const kSetupHideHold = "Hold ";
static const char* const kSetupHideTail = " to hide this menu";
static const int kSetupHideIcons[4] = { ICON_BTN_LB, ICON_BTN_RB, ICON_BTN_LT, ICON_BTN_RT };
static const char* ControllerSetupLine(int i)
{
    if (i == kControllerSetupLineCount - 1)
        return g_setupInputPad ? kSetupHidePad : g_setupHideKbmLine;
    return kControllerSetupLines[i];
}
// The game's own LB/RB/LT/RT art can replace the text only in Classic Font mode (icons composite in
// the g_rtActive flush) and only when the icon cache has them (launcher 0.6.0+).
// forDraw: only the DS render target composites icons (DsDraw); the measure pass runs before it's live.
static bool SetupHideUsesIcons(bool forDraw)
{
    bool ds = forDraw ? DsDraw() : (g_useDsFont && DSFont_Ready());
    return g_setupInputPad && g_iconsReady && ds && ICON_BTN_RT < g_iconCount;
}
// The labels' letters fill their whole crop, so at full font height they read taller than the
// text around them; ~80% matches the DS font's capital height.
static int SetupIconH() { int px = g_dsCurPx > 0 ? g_dsCurPx : g_fontHeight; return max(8, px * 4 / 5); }
static const char* const kSetupHideSep = " + ";   // between labels, like the old text line
static int SetupTextW(HDC hdc, const char* t)
{
    SIZE s; ZeroMemory(&s, sizeof(s));
    MeasA(hdc, t, lstrlenA(t), g_dsCurPx, &s);   // DS font when it draws the text, else GDI
    return s.cx;
}
static int SetupIconsLineW(HDC hdc)
{
    int w = SetupTextW(hdc, kSetupHideHold) + SetupTextW(hdc, kSetupHideTail) + 3 * SetupTextW(hdc, kSetupHideSep);
    for (int k = 0; k < 4; k++) w += IconWidthAt(kSetupHideIcons[k], SetupIconH());
    return w;
}

static int ControllerSetupLineHeight(HDC hdc)
{
    TEXTMETRICA tm;
    ZeroMemory(&tm, sizeof(tm));
    GetTextMetricsA(hdc, &tm);
    return tm.tmHeight + 6;
}

// Caller must have the small font selected into hdc. Reports the panel's pixel size.
static void MeasureControllerSetupPanel(HDC hdc, int* outW, int* outH)
{
    int maxW = 0;
    for (int i = 0; i < kControllerSetupLineCount; i++)
    {
        SIZE s;
        ZeroMemory(&s, sizeof(s));
        const char* line = ControllerSetupLine(i);
        GetTextExtentPoint32A(hdc, line, lstrlenA(line), &s);
        if (i == kControllerSetupLineCount - 1 && SetupHideUsesIcons(false) && SetupIconsLineW(hdc) > s.cx)
            s.cx = SetupIconsLineW(hdc);
        if (s.cx > maxW)
            maxW = s.cx;
    }
    if (outW) *outW = maxW;
    if (outH) *outH = ControllerSetupLineHeight(hdc) * kControllerSetupLineCount;
}

// Caller must have the small font selected into hdc. Returns the y just below the panel.
static int DrawControllerSetupPanel(HDC hdc, int x, int y)
{
    int lineHeight = ControllerSetupLineHeight(hdc);
    for (int i = 0; i < kControllerSetupLineCount; i++)
    {
        COLORREF fill = (i == 0) ? RGB(255, 220, 40)    // gold heading
                                 : RGB(245, 245, 245);  // white body
        if (i == kControllerSetupLineCount - 1 && SetupHideUsesIcons(true))
        {
            // "Hold [LB] [RB] [LT] [RT] to hide this menu" with the game's own button labels.
            int cx = x;
            DrawTextOutlineThick(hdc, cx, y, RGB(0, 0, 0), fill, kSetupHideHold);
            cx += SetupTextW(hdc, kSetupHideHold);
            int ih = SetupIconH();
            int px = g_dsCurPx > 0 ? g_dsCurPx : g_fontHeight;
            int iy = y + max(0, (px - ih) / 2) + px / 12;   // sit on the text's baseline band
            int sepW = SetupTextW(hdc, kSetupHideSep);
            for (int k = 0; k < 4; k++)
            {
                int iw = IconWidthAt(kSetupHideIcons[k], ih);
                DsIconCmd c; c.idx = kSetupHideIcons[k]; c.x = cx; c.y = iy; c.size = ih; c.w = iw;
                g_dsIconCmds.push_back(c);
                cx += iw;
                if (k < 3)
                {
                    DrawTextOutlineThick(hdc, cx, y, RGB(0, 0, 0), fill, kSetupHideSep);
                    cx += sepW;
                }
            }
            DrawTextOutlineThick(hdc, cx, y, RGB(0, 0, 0), fill, kSetupHideTail);
        }
        else
        {
            DrawTextOutlineThick(hdc, x, y, RGB(0, 0, 0), fill, ControllerSetupLine(i));
        }
        y += lineHeight;
    }
    return y;
}

// ------------------------------------------------------------
// Live settings quick-panel (Shift+F4). Each row toggles a display global in place; the
// change takes effect on the next rasterized frame (no relaunch) and, where a section/key
// is given, is persisted to the INI. Launch-only config (PhantomUnleashed, launcher
// behavior) is intentionally NOT here -- it can't change safely mid-session.
// ------------------------------------------------------------
struct LiveSettingItem
{
    const char*    label;
    volatile bool* var;      // display global toggled in place
    const char*    section;  // INI section to persist to, or nullptr = transient (not saved)
    const char*    key;
};

static LiveSettingItem kLiveSettings[] = {
    { "Overlay rows",      &g_overlayVisible,      nullptr,   nullptr },              // transient; mirrors Shift+F3
    { "Controller setup",  &g_showControllerSetup, "Overlay", "ShowControllerSetup" },
    { "Show disconnected", &g_showDisconnected,    "Overlay", "ShowDisconnected" },
    { "Show HP",           &g_showHpField,         "Overlay", "ShowHp" },
    { "Show ping",         &g_showPing,            "Overlay", "ShowPing" },
    { "Show local marker", &g_showLocalMarker,     "Overlay", "ShowLocalMarker" },
};
static const int kLiveSettingsCount = (int)(sizeof(kLiveSettings) / sizeof(kLiveSettings[0]));

static const char* const kLiveSettingsHeading = "=[mctde Settings  (Shift+arrows)]=";

// Caller must have the small font selected into hdc. Reports the panel's pixel size
// (heading + one line per row). Rows are measured at their widest rendering.
static void MeasureLiveSettingsPanel(HDC hdc, int* outW, int* outH)
{
    int maxW = 0;
    SIZE s;
    ZeroMemory(&s, sizeof(s));
    GetTextExtentPoint32A(hdc, kLiveSettingsHeading, lstrlenA(kLiveSettingsHeading), &s);
    maxW = s.cx;
    for (int i = 0; i < kLiveSettingsCount; i++)
    {
        char line[96];
        // "> label: off" is the widest form (cursor prefix + the longer "off" value).
        wsprintfA(line, "> %s: off", kLiveSettings[i].label);
        ZeroMemory(&s, sizeof(s));
        GetTextExtentPoint32A(hdc, line, lstrlenA(line), &s);
        if (s.cx > maxW)
            maxW = s.cx;
    }
    if (outW) *outW = maxW;
    if (outH) *outH = ControllerSetupLineHeight(hdc) * (kLiveSettingsCount + 1);
}

// Caller must have the small font selected into hdc. Returns the y just below the panel.
static int DrawLiveSettingsPanel(HDC hdc, int x, int y)
{
    int lineHeight = ControllerSetupLineHeight(hdc);
    DrawTextOutlineThick(hdc, x, y, RGB(0, 0, 0), RGB(255, 220, 40), kLiveSettingsHeading);
    y += lineHeight;

    int cursor = g_settingsCursor;
    for (int i = 0; i < kLiveSettingsCount; i++)
    {
        bool sel = (i == cursor);
        char line[96];
        wsprintfA(line, "%s %s: %s", sel ? ">" : " ",
                  kLiveSettings[i].label, *kLiveSettings[i].var ? "ON" : "off");
        COLORREF fill = sel ? RGB(120, 230, 120)      // highlighted row: green
                            : RGB(235, 235, 235);     // idle: white
        DrawTextOutlineThick(hdc, x, y, RGB(0, 0, 0), fill, line);
        y += lineHeight;
    }
    return y;
}

static void FormatFixedField(char* out, int outSize, int value, int width, const char* missing)
{
    if (!out || outSize <= 0)
        return;

    if (width < 1)
        width = 1;

    if (value < 0)
    {
        SafeLstrcpynA(out, missing, outSize);
        return;
    }

    char temp[32];
    wsprintfA(temp, "%d", value);

    int len = lstrlenA(temp);

    if (len > width)
    {
        // Keep the field fixed-width no matter what. Overflow becomes ###/#### instead of shifting the name.
        int n = min(width, outSize - 1);
        for (int i = 0; i < n; i++)
            out[i] = '#';
        out[n] = 0;
        return;
    }

    int spaces = width - len;
    int pos = 0;

    while (spaces > 0 && pos < outSize - 1)
    {
        out[pos++] = ' ';
        spaces--;
    }

    for (int i = 0; i < len && pos < outSize - 1; i++)
        out[pos++] = temp[i];

    out[pos] = 0;
}

// Returns true only when the INI's last-write time has changed since the last check
// (so we reload config on demand instead of opening/parsing the file every paint).
static bool IniChanged()
{
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExA(g_iniPath, GetFileExInfoStandard, &fa))
        return false;
    if (!g_iniLastWriteValid || CompareFileTime(&fa.ftLastWriteTime, &g_iniLastWrite) != 0)
    {
        g_iniLastWrite = fa.ftLastWriteTime;
        g_iniLastWriteValid = true;
        return true;
    }
    return false;
}

// (Re)create the overlay fonts only when their parameters actually change, instead of
// calling CreateFontA/DeleteObject on every paint.
static void EnsureWindowFonts()
{
    if (g_winSmallFont && g_winHpFont &&
        g_winFontHeightCached == g_fontHeight &&
        g_winHpFontHeightCached == g_hpFontHeight &&
        lstrcmpA(g_winFontFaceCached, g_fontFace) == 0)
        return;

    if (g_winSmallFont) { DeleteObject(g_winSmallFont); g_winSmallFont = NULL; }
    if (g_winHpFont)    { DeleteObject(g_winHpFont);    g_winHpFont = NULL; }

    g_winSmallFont = CreateFontA(g_fontHeight, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        ANSI_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        NONANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, g_fontFace);
    if (!g_winSmallFont)
        g_winSmallFont = CreateFontA(g_fontHeight, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
            ANSI_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            NONANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, "Tahoma");

    g_winHpFont = CreateFontA(g_hpFontHeight, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        ANSI_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        NONANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, g_fontFace);
    if (!g_winHpFont)
        g_winHpFont = CreateFontA(g_hpFontHeight, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
            ANSI_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            NONANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, "Tahoma");

    g_winFontHeightCached = g_fontHeight;
    g_winHpFontHeightCached = g_hpFontHeight;
    lstrcpynA(g_winFontFaceCached, g_fontFace, sizeof(g_winFontFaceCached));
}

static void PaintOverlay(HWND hwnd)
{
    if (IniChanged())
        LoadConfig(true);
    EnsureWindowFonts();

    PAINTSTRUCT ps;
    HDC paintHdc = BeginPaint(hwnd, &ps);

    RECT rc;
    GetClientRect(hwnd, &rc);
    int paintWidth = max(1, rc.right - rc.left);
    int paintHeight = max(1, rc.bottom - rc.top);

    HDC backHdc = CreateCompatibleDC(paintHdc);
    HBITMAP backBitmap = NULL;
    HBITMAP oldBitmap = NULL;
    HDC hdc = paintHdc;

    if (backHdc != NULL)
    {
        backBitmap = CreateCompatibleBitmap(paintHdc, paintWidth, paintHeight);
        if (backBitmap != NULL)
        {
            oldBitmap = (HBITMAP)SelectObject(backHdc, backBitmap);
            hdc = backHdc;
        }
    }

    HBRUSH transparentBrush = CreateSolidBrush(OVERLAY_TRANSPARENT_KEY);
    FillRect(hdc, &rc, transparentBrush);
    DeleteObject(transparentBrush);

    SetBkMode(hdc, TRANSPARENT);

    // Cached fonts (created once / on config change). See EnsureWindowFonts().
    HFONT smallFont = g_winSmallFont;
    HFONT hpFont = g_winHpFont;

    HFONT oldFont = (HFONT)SelectObject(hdc, smallFont);

    TEXTMETRICA smallTm;
    ZeroMemory(&smallTm, sizeof(smallTm));
    GetTextMetricsA(hdc, &smallTm);

    SelectObject(hdc, hpFont);

    TEXTMETRICA hpTm;
    ZeroMemory(&hpTm, sizeof(hpTm));
    GetTextMetricsA(hdc, &hpTm);

    SIZE hpMaxSize;
    ZeroMemory(&hpMaxSize, sizeof(hpMaxSize));
    GetTextExtentPoint32A(hdc, "9999HP", 6, &hpMaxSize);

    SIZE markerMaxSize;
    ZeroMemory(&markerMaxSize, sizeof(markerMaxSize));
    // Wide enough for the largest prefix we draw: 999MS(C).
    // Local \[T]/ is centered inside this same field so it no longer hugs the left edge.
    SelectObject(hdc, smallFont);
    if (g_showPing)
        GetTextExtentPoint32A(hdc, "999MS(C)", 8, &markerMaxSize);

    if (g_showLocalMarker)
    {
        SIZE localMarkerMaxSize;
        ZeroMemory(&localMarkerMaxSize, sizeof(localMarkerMaxSize));
        GetTextExtentPoint32A(hdc, "\\[T]/", 5, &localMarkerMaxSize);
        if (localMarkerMaxSize.cx > markerMaxSize.cx)
            markerMaxSize.cx = localMarkerMaxSize.cx;
    }

    std::vector<OverlayRow> rows;

    if (g_rowsLockReady)
    {
        EnterCriticalSection(&g_rowsLock);
        rows = g_rows;
        LeaveCriticalSection(&g_rowsLock);
    }

    // v39 readable layout:
    // - no header
    // - no p1/p2/p3/p4 slots
    // - no role text
    // - no "no rows" filler
    // - format: ----HP [marker]      Name
    // - HP is drawn with a separate 2x font
    // - marker + name are vertically centered in the same row
    // - the marker is drawn near the HP field, not centered in a wide gutter
    // - the name x-position still never moves as HP/ping/marker changes
    int lineHeight = g_lineHeight;
    if (lineHeight < hpTm.tmHeight + 2)
        lineHeight = hpTm.tmHeight + 2;

    // v80: keep the v79 centered-gutter layout, but shrink the gutter.
    // v79 centered correctly but left too much space on both sides of the marker.
    // MarkerGutterExtra can be tuned in the INI without rebuilding.
    // HP column is gated by [HP] Enabled (subsystem) AND [Overlay] ShowHp (display).
    bool drawHpField = g_showHp && g_showHpField;
    // The marker gutter collapses to zero when neither marker can ever appear.
    bool anyMarker = g_showPing || g_showLocalMarker;
    int hpFieldWidth = drawHpField ? ((g_hpBars ? hpMaxSize.cx * 2 : hpMaxSize.cx) + 6) : 0;
    int markerGutterWidth = anyMarker ? (markerMaxSize.cx + g_markerGutterExtra) : 0;
    int widthEstimate = hpFieldWidth + markerGutterWidth + 360;
    int totalLines = (int)rows.size();

    // Spacewar controller-setup panel rides above the rows in the same block, anchored
    // to the same corner. It is gated by the master toggle so Shift+F3 hides it too.
    bool drawSetup = g_showControllerSetup && g_overlayVisible;
    int setupWidth = 0;
    int setupHeight = 0;
    if (drawSetup)
    {
        SelectObject(hdc, smallFont);
        MeasureControllerSetupPanel(hdc, &setupWidth, &setupHeight);
        if (setupWidth + 8 > widthEstimate)
            widthEstimate = setupWidth + 8;
    }

    // Live settings quick-panel. Not gated by g_overlayVisible: opening it must show the
    // panel even when the rows are hidden (so you can toggle them back on from here).
    bool drawSettings = g_settingsOpen;
    int settingsWidth = 0;
    int settingsHeight = 0;
    if (drawSettings)
    {
        SelectObject(hdc, smallFont);
        MeasureLiveSettingsPanel(hdc, &settingsWidth, &settingsHeight);
        if (settingsWidth + 8 > widthEstimate)
            widthEstimate = settingsWidth + 8;
    }

    if (totalLines < 1 && !drawSetup && !drawSettings)
    {
        SelectObject(hdc, oldFont); // fonts are cached; do not delete
        if (hdc == backHdc)
        {
            BitBlt(paintHdc, 0, 0, paintWidth, paintHeight, backHdc, 0, 0, SRCCOPY);
            if (oldBitmap)
                SelectObject(backHdc, oldBitmap);
            DeleteObject(backBitmap);
            DeleteDC(backHdc);
        }
        else if (backHdc)
        {
            DeleteDC(backHdc);
        }
        EndPaint(hwnd, &ps);
        return;
    }

    // Rows only occupy space when actually drawn (they're gated on g_overlayVisible below);
    // don't reserve their height when hidden, so the panels anchor correctly on bottom corners.
    int rowLines = g_overlayVisible ? totalLines : 0;
    int blockHeight = settingsHeight + setupHeight + rowLines * lineHeight;
    int overlayWidth = rc.right - rc.left;
    int overlayHeight = rc.bottom - rc.top;

    int x = g_paddingX;
    int y = g_paddingY;

    if (g_corner == CORNER_TOP_RIGHT || g_corner == CORNER_BOTTOM_RIGHT)
        x = overlayWidth - widthEstimate - g_paddingX;

    if (g_corner == CORNER_BOTTOM_LEFT || g_corner == CORNER_BOTTOM_RIGHT)
        y = overlayHeight - blockHeight - g_paddingY;

    if (x < g_paddingX)
        x = g_paddingX;

    if (y < g_paddingY)
        y = g_paddingY;

    // Draw the live settings panel first (when open), then the controller-setup panel;
    // rows fall in below both.
    if (drawSettings)
    {
        SelectObject(hdc, smallFont);
        y = DrawLiveSettingsPanel(hdc, x, y);
    }

    // Draw the controller-setup panel next; rows fall in below it.
    if (drawSetup)
    {
        SelectObject(hdc, smallFont);
        y = DrawControllerSetupPanel(hdc, x, y);
    }

    // Master hotkey toggle: skip all row drawing but still blit the cleared buffer.
    for (size_t i = 0; g_overlayVisible && i < rows.size(); i++)
    {
        const OverlayRow& row = rows[i];

        char pingText[32];
        char pingSourceText[8];
        char hpText[32];
        char hpLine[64];
        char markerLine[64];
        const char* nameLine = row.name.c_str();

        if (g_showPing && row.hasPing && row.ping >= 0)
            FormatFixedField(pingText, sizeof(pingText), row.ping, 3, "---");
        else
            lstrcpyA(pingText, "---");

        pingSourceText[0] = 0;
        // v76 display rules:
        //   - true-ping rows no longer show a "(T)" suffix; numeric true ping is just NNNMS.
        //   - cached/session-table fallback rows may show "(C)".
        //   - missing true-ping is just ---MS, not ---MS(T).
        //   - the local/self row shows \[T]/ instead of a meaningless ---MS field.
        if (g_truePingShowSourceMarker && g_showPing && row.hasPing && row.ping >= 0 && !row.hasTruePing && !row.isLocal)
            lstrcpyA(pingSourceText, "(C)");

        if (g_showHp && row.hasHp && row.hp >= 0)
            FormatFixedField(hpText, sizeof(hpText), row.hp, 4, "----");
        else
            lstrcpyA(hpText, "----");

        wsprintfA(hpLine, "%sHP", hpText);
        if (row.isLocal)
            lstrcpyA(markerLine, "\\[T]/");
        else
            wsprintfA(markerLine, "%sMS%s", pingText, pingSourceText);

        if (row.disconnected)
        {
            // Placeholder for a player who left without dying: "Disconnected    ---MS    Name".
            lstrcpyA(hpLine, "Disconnected");
            lstrcpyA(markerLine, "---MS");
        }

        int hpY = y + ((lineHeight - hpTm.tmHeight) / 2);
        int smallY = y + ((lineHeight - smallTm.tmHeight) / 2);
        int markerGutterX = x + hpFieldWidth;
        int nameX = markerGutterX + markerGutterWidth;

        if (drawHpField)
        {
            if (g_hpBars && row.hasHp && row.hpMax > 0 && !row.disconnected)
            {
                DrawOverlayHpBar(hdc, x, hpY, hpFieldWidth - 6, hpTm.tmHeight, row, smallFont);
            }
            else
            {
                SelectObject(hdc, hpFont);
                DrawOverlayHp(hdc, x, hpY, row, hpLine);
            }
        }

        SelectObject(hdc, smallFont);

        bool drawMarker = row.isLocal ? g_showLocalMarker : g_showPing;
        if (drawMarker)
        {
            SIZE markerSize;
            ZeroMemory(&markerSize, sizeof(markerSize));
            GetTextExtentPoint32A(hdc, markerLine, lstrlenA(markerLine), &markerSize);
            int markerX = markerGutterX + max(0, (markerGutterWidth - markerSize.cx) / 2);
            // Ping/marker text is always neutral white (never role- or 1HP-coloured); disconnected grey.
            COLORREF markerFill = row.disconnected ? RGB(150, 150, 150) : RGB(240, 240, 240);
            DrawTextOutlineThick(hdc, markerX, smallY, RGB(0, 0, 0), markerFill, markerLine);
        }

        if (g_showName)
            DrawOverlayName(hdc, nameX, smallY, row, nameLine);

        // Detailed style: the HP number sits past the name (the outer edge). This GDI path never
        // mirrors the columns, so the name is always right-most -> HP to its right.
        if (g_hpBars && g_hpBarStyle == HPBAR_DETAILED && g_showName && row.hasHp &&
            row.hpMax > 0 && !row.disconnected)
        {
            SelectObject(hdc, smallFont);
            SIZE nameSize;
            ZeroMemory(&nameSize, sizeof(nameSize));
            GetTextExtentPoint32A(hdc, nameLine, lstrlenA(nameLine), &nameSize);
            DrawNameHpNumber(hdc, nameX, nameSize.cx, smallY, smallFont, row, false, smallTm.tmAveCharWidth);
        }

        y += lineHeight;
    }

    SelectObject(hdc, oldFont); // fonts are cached; do not delete

    if (hdc == backHdc)
    {
        BitBlt(paintHdc, 0, 0, paintWidth, paintHeight, backHdc, 0, 0, SRCCOPY);
        if (oldBitmap)
            SelectObject(backHdc, oldBitmap);
        DeleteObject(backBitmap);
        DeleteDC(backHdc);
    }
    else if (backHdc)
    {
        DeleteDC(backHdc);
    }

    EndPaint(hwnd, &ps);
}

static LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_TIMER:
        UpdateOverlayPosition();
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;

    case WM_PAINT:
        PaintOverlay(hwnd);
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_CLOSE:
        ShowWindow(hwnd, SW_HIDE);
        DestroyWindow(hwnd);
        g_overlayWnd = NULL;
        return 0;

    case WM_DESTROY:
        g_overlayWnd = NULL;
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProcA(hwnd, msg, wParam, lParam);
}


static std::string JsonEscape(const std::string& input)
{
    std::string out;
    out.reserve(input.size() + 8);

    for (size_t i = 0; i < input.size(); i++)
    {
        unsigned char c = (unsigned char)input[i];

        if (c == '\\')
            out += "\\\\";
        else if (c == '"')
            out += "\\\"";
        else if (c == '\b')
            out += "\\b";
        else if (c == '\f')
            out += "\\f";
        else if (c == '\n')
            out += "\\n";
        else if (c == '\r')
            out += "\\r";
        else if (c == '\t')
            out += "\\t";
        else if (c < 0x20)
        {
            char tmp[8];
            wsprintfA(tmp, "\\u%04X", (unsigned int)c);
            out += tmp;
        }
        else
            out += (char)c;
    }

    return out;
}

static const char* RoleTextForRow(const OverlayRow& row)
{
    if (row.isLocal)
        return "Local";

    int liveKind = LiveChrTeamStyleKindForRow(row);
    if (liveKind == STICKY_ROUTE_HOST_LIVE_TYPE)
        return "Host";
    if (liveKind == STICKY_ROUTE_SUNLIGHT)
        return "SunlightSummon";
    if (liveKind == STICKY_ROUTE_WHITE_SUMMON)
        return "WhiteSummon";
    if (liveKind == STICKY_ROUTE_DRAGON)
        return "DragonSummon";
    if (liveKind == STICKY_ROUTE_FOREST)
        return "ForestHunter";
    if (liveKind == STICKY_ROUTE_GRAVELORD)
        return "GravelordServant";
    if (liveKind == STICKY_ROUTE_DARKMOON)
        return "DarkmoonInvader";
    if (liveKind == STICKY_ROUTE_BLUE_GENERIC)
        return "BlueRoute";
    if (liveKind == STICKY_ROUTE_RED_SUMMON)
        return "RedSummon";
    if (liveKind == STICKY_ROUTE_RED_INVADER)
        return "RedInvader";

    if (row.isPhantom == 0)
        return "Host";

    if (IsSunlightSummonWorldRow(row))
        return "SunlightSummon";
    if (IsDragonSummonWorldRow(row))
        return "DragonSummon";
    if (IsForestHunterWorldRow(row))
        return "ForestHunter";
    if (IsGravelordBlueWorldRow(row))
        return "GravelordServant";
    if (IsDarkmoonBlueWorldRow(row))
        return "DarkmoonInvader";
    if (IsGenericBlueAppearanceWorldRow(row))
        return "BlueRoute";
    if (IsRedSummonWorldRow(row))
        return "RedSummon";
    if (IsInvaderWorldRow(row))
        return "RedInvader";
    if (IsWhiteSummonWorldRow(row))
        return "WhiteSummon";

    if (PhantomTypeBase(row.phantomType) == 1)
        return "WhiteSummon";
    if (PhantomTypeBase(row.phantomType) == 2)
        return "BlueRoute";
    if (PhantomTypeBase(row.phantomType) == 3)
        return "Red";

    return "Phantom";
}

static std::string BuildOverlayJsonSnapshot()
{
    std::vector<OverlayRow> rows;

    if (g_rowsLockReady)
    {
        EnterCriticalSection(&g_rowsLock);
        rows = g_rows;
        LeaveCriticalSection(&g_rowsLock);
    }

    ULONGLONG now = GetTickCount64();
    LONG seq = InterlockedIncrement(&g_webSocketSendSeq);

    std::string json;
    char header[256];
    wsprintfA(
        header,
        "{\"type\":\"mctde_hp\",\"version\":1,\"seq\":%ld,\"timeMs\":%lu,\"players\":[",
        seq,
        (DWORD)now
    );
    json += header;

    for (size_t i = 0; i < rows.size(); i++)
    {
        const OverlayRow& r = rows[i];

        if (i > 0)
            json += ",";

        int displayHp = r.hp;
        if (r.hpOneUntilTick > now && r.hasHp)
            displayHp = 1;

        char fixedPart[512];
        wsprintfA(
            fixedPart,
            "{\"slotIndex\":%d,\"playerNo\":%d,\"isLocal\":%s,\"role\":\"%s\",\"invadeType\":%d,\"vowType\":%d,\"hasHp\":%s,\"hp\":%d,\"maxHp\":%d,\"hasPing\":%s,\"ping\":%d,\"hasTruePing\":%s,\"truePing\":%d,\"trueRtt\":%d,\"status\":%d,\"steamId\":\"%I64u\",",
            r.slotIndex,
            r.playerNo,
            r.isLocal ? "true" : "false",
            RoleTextForRow(r),
            r.invadeType,
            r.vowType,
            r.hasHp ? "true" : "false",
            displayHp,
            r.hpMax,
            r.hasPing ? "true" : "false",
            r.ping,
            r.hasTruePing ? "true" : "false",
            r.hasTruePing ? r.truePing : -1,
            r.hasTruePing ? r.trueRtt : -1,
            r.status,
            r.steamId
        );

        json += fixedPart;
        json += "\"slot\":\"";
        json += JsonEscape(r.slotName ? r.slotName : "");
        json += "\",\"name\":\"";
        json += JsonEscape(r.name);
        json += "\",\"worldName\":\"";
        json += JsonEscape(r.worldName);
        json += "\",\"pingSource\":\"";
        json += r.hasTruePing ? "true" : (r.hasPing ? "cached" : "none");
        json += "\"}";
    }

    json += "]}";
    return json;
}

static const char* GetEmbeddedOverlayHtml()
{
    return
        "<!doctype html>\n"
        "<html>\n"
        "<head>\n"
        "<meta charset='utf-8'>\n"
        "<title>MCTDE HP Overlay</title>\n"
        "<style>\n"
        "html,body{margin:0;padding:0;background:transparent;overflow:hidden;font-family:Tahoma,Arial,sans-serif;color:#fff;}\n"
        "#wrap{padding:18px;width:520px;}\n"
        ".row{margin:0 0 10px 0;text-shadow:2px 2px 2px #000;}\n"
        ".top{display:flex;justify-content:space-between;align-items:flex-end;font-size:22px;font-weight:700;}\n"
        ".role{font-size:14px;opacity:.8;margin-left:8px;}\n"
        ".hp{font-size:28px;font-weight:900;color:#70ff80;}\n"
        ".bar{height:14px;background:rgba(0,0,0,.65);border:1px solid rgba(255,255,255,.45);box-shadow:2px 2px 2px #000;}\n"
        ".fill{height:100%;background:#38d95a;width:0%;transition:width 80ms linear;}\n"
        ".dead .fill{background:#ff4040;}\n"
        ".dead .hp{color:#ff6060;}\n"
        "#status{font-size:13px;opacity:.7;text-shadow:1px 1px 1px #000;}\n"
        "</style>\n"
        "</head>\n"
        "<body>\n"
        "<div id='wrap'><div id='status'>Connecting to MCTDE...</div><div id='players'></div></div>\n"
        "<script>\n"
        "const statusEl=document.getElementById('status');\n"
        "const playersEl=document.getElementById('players');\n"
        "let ws=null;\n"
        "function esc(s){return String(s||'').replace(/[&<>\"]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','\\\"':'&quot;'}[c]));}\n"
        "function draw(msg){\n"
        "  const rows=msg.players||[];\n"
        "  statusEl.textContent=rows.length?'':'No live HP rows';\n"
        "  playersEl.innerHTML=rows.map(p=>{\n"
        "    const has=p.hasHp&&p.maxHp>0;\n"
        "    const hp=has?Math.max(0,p.hp):0;\n"
        "    const max=has?p.maxHp:0;\n"
        "    const pct=has?Math.max(0,Math.min(100,hp*100/max)):0;\n"
        "    const dead=has&&hp<=1?' dead':'';\n"
        "    const label=esc(p.name||p.worldName||('PlayerNo '+p.playerNo));\n"
        "    const role=esc(p.role||'');\n"
        "    const hpText=has?(hp+' / '+max):'--- / ---';\n"
        "    return `<div class='row${dead}'><div class='top'><div>${label}<span class='role'>${role}</span></div><div class='hp'>${hpText}</div></div><div class='bar'><div class='fill' style='width:${pct}%'></div></div></div>`;\n"
        "  }).join('');\n"
        "}\n"
        "function connect(){\n"
        "  const url='ws://'+location.host+'/ws';\n"
        "  statusEl.textContent='Connecting to '+url;\n"
        "  ws=new WebSocket(url);\n"
        "  ws.onopen=()=>{statusEl.textContent='Connected';};\n"
        "  ws.onmessage=e=>{try{draw(JSON.parse(e.data));}catch(err){statusEl.textContent='Bad JSON';}};\n"
        "  ws.onclose=()=>{statusEl.textContent='Disconnected; retrying...';setTimeout(connect,1000);};\n"
        "  ws.onerror=()=>{try{ws.close();}catch(e){}};\n"
        "}\n"
        "connect();\n"
        "</script>\n"
        "</body>\n"
        "</html>\n";
}

static std::string Base64Encode(const BYTE* data, size_t len)
{
    static const char* table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);

    for (size_t i = 0; i < len; i += 3)
    {
        DWORD value = ((DWORD)data[i]) << 16;
        if (i + 1 < len)
            value |= ((DWORD)data[i + 1]) << 8;
        if (i + 2 < len)
            value |= ((DWORD)data[i + 2]);

        out += table[(value >> 18) & 0x3F];
        out += table[(value >> 12) & 0x3F];
        out += (i + 1 < len) ? table[(value >> 6) & 0x3F] : '=';
        out += (i + 2 < len) ? table[value & 0x3F] : '=';
    }

    return out;
}

struct Sha1Context
{
    DWORD state[5];
    DWORD count[2];
    BYTE buffer[64];
};

static DWORD Rol32(DWORD value, int bits)
{
    return (value << bits) | (value >> (32 - bits));
}

static void Sha1Transform(DWORD state[5], const BYTE buffer[64])
{
    DWORD block[80];
    for (int i = 0; i < 16; i++)
    {
        block[i] = ((DWORD)buffer[i * 4 + 0] << 24) |
            ((DWORD)buffer[i * 4 + 1] << 16) |
            ((DWORD)buffer[i * 4 + 2] << 8) |
            ((DWORD)buffer[i * 4 + 3]);
    }

    for (int i = 16; i < 80; i++)
        block[i] = Rol32(block[i - 3] ^ block[i - 8] ^ block[i - 14] ^ block[i - 16], 1);

    DWORD a = state[0];
    DWORD b = state[1];
    DWORD c = state[2];
    DWORD d = state[3];
    DWORD e = state[4];

    for (int i = 0; i < 80; i++)
    {
        DWORD f;
        DWORD k;

        if (i < 20)
        {
            f = (b & c) | ((~b) & d);
            k = 0x5A827999;
        }
        else if (i < 40)
        {
            f = b ^ c ^ d;
            k = 0x6ED9EBA1;
        }
        else if (i < 60)
        {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8F1BBCDC;
        }
        else
        {
            f = b ^ c ^ d;
            k = 0xCA62C1D6;
        }

        DWORD temp = Rol32(a, 5) + f + e + k + block[i];
        e = d;
        d = c;
        c = Rol32(b, 30);
        b = a;
        a = temp;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
}

static void Sha1Init(Sha1Context* ctx)
{
    ctx->state[0] = 0x67452301;
    ctx->state[1] = 0xEFCDAB89;
    ctx->state[2] = 0x98BADCFE;
    ctx->state[3] = 0x10325476;
    ctx->state[4] = 0xC3D2E1F0;
    ctx->count[0] = 0;
    ctx->count[1] = 0;
    ZeroMemory(ctx->buffer, sizeof(ctx->buffer));
}

static void Sha1Update(Sha1Context* ctx, const BYTE* data, size_t len)
{
    DWORD j = (ctx->count[0] >> 3) & 63;

    if ((ctx->count[0] += ((DWORD)len << 3)) < ((DWORD)len << 3))
        ctx->count[1]++;
    ctx->count[1] += ((DWORD)len >> 29);

    DWORD i = 0;
    if ((j + len) > 63)
    {
        DWORD partLen = 64 - j;
        CopyMemory(&ctx->buffer[j], data, partLen);
        Sha1Transform(ctx->state, ctx->buffer);

        for (i = partLen; i + 63 < len; i += 64)
            Sha1Transform(ctx->state, &data[i]);

        j = 0;
    }

    if (i < len)
        CopyMemory(&ctx->buffer[j], &data[i], len - i);
}

static void Sha1Final(BYTE digest[20], Sha1Context* ctx)
{
    BYTE finalCount[8];
    for (int i = 0; i < 8; i++)
        finalCount[i] = (BYTE)((ctx->count[(i >= 4 ? 0 : 1)] >> ((3 - (i & 3)) * 8)) & 255);

    BYTE c = 0x80;
    Sha1Update(ctx, &c, 1);
    while (((ctx->count[0] >> 3) & 63) != 56)
    {
        c = 0x00;
        Sha1Update(ctx, &c, 1);
    }

    Sha1Update(ctx, finalCount, 8);

    for (int i = 0; i < 20; i++)
        digest[i] = (BYTE)((ctx->state[i >> 2] >> ((3 - (i & 3)) * 8)) & 255);

    ZeroMemory(ctx, sizeof(*ctx));
}

static std::string Sha1Base64(const std::string& text)
{
    Sha1Context ctx;
    BYTE digest[20];
    Sha1Init(&ctx);
    Sha1Update(&ctx, (const BYTE*)text.c_str(), text.size());
    Sha1Final(digest, &ctx);
    return Base64Encode(digest, sizeof(digest));
}

static bool SendAll(SOCKET s, const char* data, int len)
{
    int sentTotal = 0;
    while (sentTotal < len)
    {
        int sent = send(s, data + sentTotal, len - sentTotal, 0);
        if (sent <= 0)
            return false;
        sentTotal += sent;
    }
    return true;
}

static bool SendHttpText(SOCKET s, const char* contentType, const char* body)
{
    char header[512];
    wsprintfA(
        header,
        "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Type: %s\r\nContent-Length: %d\r\nCache-Control: no-store\r\nAccess-Control-Allow-Origin: *\r\n\r\n",
        contentType,
        lstrlenA(body)
    );

    return SendAll(s, header, lstrlenA(header)) && SendAll(s, body, lstrlenA(body));
}

static std::string FindHttpHeaderValue(const std::string& request, const char* headerName)
{
    std::string needle = headerName;
    needle += ":";

    size_t pos = request.find(needle);
    if (pos == std::string::npos)
    {
        std::string lowerReq = request;
        std::string lowerNeedle = needle;
        for (size_t i = 0; i < lowerReq.size(); i++)
            lowerReq[i] = (char)tolower((unsigned char)lowerReq[i]);
        for (size_t i = 0; i < lowerNeedle.size(); i++)
            lowerNeedle[i] = (char)tolower((unsigned char)lowerNeedle[i]);
        pos = lowerReq.find(lowerNeedle);
    }

    if (pos == std::string::npos)
        return std::string();

    pos += needle.size();
    while (pos < request.size() && (request[pos] == ' ' || request[pos] == '\t'))
        pos++;

    size_t end = request.find("\r\n", pos);
    if (end == std::string::npos)
        end = request.find('\n', pos);
    if (end == std::string::npos)
        end = request.size();

    std::string value = request.substr(pos, end - pos);
    while (!value.empty() && (value[value.size() - 1] == '\r' || value[value.size() - 1] == '\n' || value[value.size() - 1] == ' ' || value[value.size() - 1] == '\t'))
        value.erase(value.size() - 1);

    return value;
}

static bool SendWebSocketTextFrame(SOCKET s, const std::string& payload)
{
    BYTE header[10];
    int headerLen = 0;
    size_t len = payload.size();

    header[0] = 0x81;

    if (len <= 125)
    {
        header[1] = (BYTE)len;
        headerLen = 2;
    }
    else if (len <= 65535)
    {
        header[1] = 126;
        header[2] = (BYTE)((len >> 8) & 0xFF);
        header[3] = (BYTE)(len & 0xFF);
        headerLen = 4;
    }
    else
    {
        header[1] = 127;
        unsigned __int64 bigLen = (unsigned __int64)len;
        for (int i = 0; i < 8; i++)
            header[2 + i] = (BYTE)((bigLen >> (56 - i * 8)) & 0xFF);
        headerLen = 10;
    }

    if (!SendAll(s, (const char*)header, headerLen))
        return false;

    if (!payload.empty() && !SendAll(s, payload.c_str(), (int)payload.size()))
        return false;

    return true;
}

static void AddWebSocketClient(SOCKET client)
{
    if (!g_webSocketClientsLockReady)
    {
        closesocket(client);
        return;
    }

    DWORD timeout = 100;
    setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, (const char*)&timeout, sizeof(timeout));

    EnterCriticalSection(&g_webSocketClientsLock);
    g_webSocketClients.push_back(client);
    InterlockedExchange(&g_webSocketClientCount, (LONG)g_webSocketClients.size());
    LeaveCriticalSection(&g_webSocketClientsLock);
}

static DWORD WINAPI WebSocketClientThread(LPVOID param)
{
    SOCKET client = (SOCKET)(uintptr_t)param;

    char buffer[8192];
    ZeroMemory(buffer, sizeof(buffer));
    int received = recv(client, buffer, sizeof(buffer) - 1, 0);

    if (received <= 0)
    {
        closesocket(client);
        return 0;
    }

    std::string request(buffer, received);

    if (request.find("GET /data.json") == 0)
    {
        std::string json = BuildOverlayJsonSnapshot();
        SendHttpText(client, "application/json; charset=utf-8", json.c_str());
        closesocket(client);
        return 0;
    }

    bool wantsWebSocket = (request.find("GET /ws") == 0) && (request.find("Upgrade: websocket") != std::string::npos || request.find("upgrade: websocket") != std::string::npos);

    if (wantsWebSocket)
    {
        std::string key = FindHttpHeaderValue(request, "Sec-WebSocket-Key");
        if (key.empty())
        {
            closesocket(client);
            return 0;
        }

        std::string accept = Sha1Base64(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
        std::string response =
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: " + accept + "\r\n\r\n";

        if (!SendAll(client, response.c_str(), (int)response.size()))
        {
            closesocket(client);
            return 0;
        }

        AddWebSocketClient(client);
        return 0;
    }

    SendHttpText(client, "text/html; charset=utf-8", GetEmbeddedOverlayHtml());
    closesocket(client);
    return 0;
}

static DWORD WINAPI WebSocketAcceptThread(LPVOID)
{
    WriteLogLine("WebSocket accept thread started.");

    while (g_running && g_webSocketEnabled && g_webSocketListenSocket != INVALID_SOCKET)
    {
        SOCKET client = accept(g_webSocketListenSocket, NULL, NULL);
        if (client == INVALID_SOCKET)
        {
            Sleep(50);
            continue;
        }

        HANDLE thread = CreateThread(NULL, 0, WebSocketClientThread, (LPVOID)(uintptr_t)client, 0, NULL);
        if (thread)
            CloseHandle(thread);
        else
            closesocket(client);
    }

    WriteLogLine("WebSocket accept thread stopped.");
    return 0;
}

static DWORD WINAPI WebSocketSendThread(LPVOID)
{
    WriteLogLine("WebSocket send thread started.");

    while (g_running && g_webSocketEnabled)
    {
        std::string json = BuildOverlayJsonSnapshot();

        if (g_webSocketClientsLockReady)
        {
            EnterCriticalSection(&g_webSocketClientsLock);

            for (std::vector<SOCKET>::iterator it = g_webSocketClients.begin(); it != g_webSocketClients.end(); )
            {
                if (!SendWebSocketTextFrame(*it, json))
                {
                    closesocket(*it);
                    it = g_webSocketClients.erase(it);
                }
                else
                {
                    ++it;
                }
            }

            InterlockedExchange(&g_webSocketClientCount, (LONG)g_webSocketClients.size());
            LeaveCriticalSection(&g_webSocketClientsLock);
        }

        Sleep(g_webSocketSendMs);
    }

    WriteLogLine("WebSocket send thread stopped.");
    return 0;
}

static void StartWebSocketServer()
{
    if (!g_webSocketEnabled)
    {
        WriteLogLine("WebSocket server disabled by INI.");
        return;
    }

    if (!g_webSocketClientsLockReady)
    {
        InitializeCriticalSection(&g_webSocketClientsLock);
        g_webSocketClientsLockReady = true;
    }

    WSADATA wsa;
    int wsaResult = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (wsaResult != 0)
    {
        WriteLogf("WebSocket WSAStartup failed: %d", wsaResult);
        return;
    }

    g_webSocketListenSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (g_webSocketListenSocket == INVALID_SOCKET)
    {
        WriteLogf("WebSocket socket() failed: %d", WSAGetLastError());
        WSACleanup();
        return;
    }

    BOOL reuse = TRUE;
    setsockopt(g_webSocketListenSocket, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));

    sockaddr_in addr;
    ZeroMemory(&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((u_short)g_webSocketPort);

    if (bind(g_webSocketListenSocket, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR)
    {
        WriteLogf("WebSocket bind 127.0.0.1:%d failed: %d", g_webSocketPort, WSAGetLastError());
        closesocket(g_webSocketListenSocket);
        g_webSocketListenSocket = INVALID_SOCKET;
        WSACleanup();
        return;
    }

    if (listen(g_webSocketListenSocket, SOMAXCONN) == SOCKET_ERROR)
    {
        WriteLogf("WebSocket listen failed: %d", WSAGetLastError());
        closesocket(g_webSocketListenSocket);
        g_webSocketListenSocket = INVALID_SOCKET;
        WSACleanup();
        return;
    }

    WriteLogf("WebSocket server listening: http://127.0.0.1:%d/overlay.html", g_webSocketPort);

    HANDLE acceptThread = CreateThread(NULL, 0, WebSocketAcceptThread, NULL, 0, NULL);
    if (acceptThread)
        CloseHandle(acceptThread);

    HANDLE sendThread = CreateThread(NULL, 0, WebSocketSendThread, NULL, 0, NULL);
    if (sendThread)
        CloseHandle(sendThread);
}

static void StopWebSocketServer()
{
    if (g_webSocketListenSocket != INVALID_SOCKET)
    {
        closesocket(g_webSocketListenSocket);
        g_webSocketListenSocket = INVALID_SOCKET;
    }

    if (g_webSocketClientsLockReady)
    {
        EnterCriticalSection(&g_webSocketClientsLock);
        for (size_t i = 0; i < g_webSocketClients.size(); i++)
            closesocket(g_webSocketClients[i]);
        g_webSocketClients.clear();
        InterlockedExchange(&g_webSocketClientCount, 0);
        LeaveCriticalSection(&g_webSocketClientsLock);
    }

    WSACleanup();
}


static DWORD WINAPI TruePingThread(LPVOID)
{
    WriteLogLine("TRUEPING thread started.");
    QueryPerformanceFrequency(&g_qpcFrequency);
    EnableTruePingTimerPeriod();
    ULONGLONG lastResolveLog = 0;
    ULONGLONG lastSendTick = 0;
    while (g_running)
    {
        if (!g_truePingEnabled)
        {
            Sleep(250);
            continue;
        }
        static bool loggedMode = false;
        if (!loggedMode)
        {
            WriteLogf("TRUEPING staged mode: sendEnabled=%d recvEnabled=%d ch=%d sendType=%d. When both are 0, v80 does not resolve/call SteamNetworking at all. Channel <16 is guarded by default; unmodded peers keep cached/session-table ping fallback; true ping uses low-latency polling and floor display by default.", g_truePingSendEnabled ? 1 : 0, g_truePingReceiveEnabled ? 1 : 0, g_truePingChannel, g_truePingSendType);
            loggedMode = true;
        }

        // Crashguard: if both sides are disabled, this thread should be inert.
        // v56 still resolved SteamNetworking in this mode, which made crash attribution noisy.
        if (!g_truePingSendEnabled && !g_truePingReceiveEnabled)
        {
            Sleep(250);
            continue;
        }

        if (g_truePingChannel < 16 && !g_truePingAllowGameChannel)
        {
            WriteLogf("TRUEPING runtime guard: channel %d is reserved/game-facing; disabling true-ping send/recv for this run.", g_truePingChannel);
            g_truePingSendEnabled = false;
            g_truePingReceiveEnabled = false;
            Sleep(1000);
            continue;
        }

        ULONGLONG nowResolve = GetTickCount64();
        bool logResolve = (lastResolveLog == 0 || nowResolve - lastResolveLog > 5000);
        if (!ResolveSteamNetworking(logResolve))
        {
            if (logResolve)
                lastResolveLog = nowResolve;
            Sleep(1000);
            continue;
        }

        int packets = 0;
        if (g_truePingReceiveEnabled)
        {
            while (packets < 64 && ReadOneMctpPacket())
                packets++;
        }
        ULONGLONG now = GetTickCount64();
        if (g_truePingSendEnabled && (lastSendTick == 0 || now - lastSendTick >= 100))
        {
            TickTruePingSends();
            lastSendTick = now;
        }
        if (g_truePingLogRelayState)
            TickRelayStateLog();
        if (g_truePingPollSleepMs > 0)
            Sleep((DWORD)g_truePingPollSleepMs);
        else
            SwitchToThread();
    }
    DisableTruePingTimerPeriod();
    WriteLogLine("TRUEPING thread stopped.");
    return 0;
}

static DWORD WINAPI PollThread(LPVOID)
{
    WriteLogLine("Poll thread started.");

    while (g_running)
    {
        std::vector<WorldActorRow> worldRows = ReadWorldActors();
        std::unordered_map<uint64_t, SteamNodeInfo> nodesById = ReadSteamNodesById();
        UpdateTruePingKnownRemoteSteamNodes(nodesById);

        // Every client can at least bind its own visible WORLD playerNo to its local Steam node.
        // This does not invent remote names; it just prevents the local row from staying Unknown.
        LearnLocalSelfIdentity(worldRows, nodesById);
        PruneIdentitiesForWorldRows(worldRows);

        std::vector<OverlayRow> rows = BuildOverlayRows(worldRows, nodesById);
        std::vector<OverlayRow> previousRows;

        if (g_rowsLockReady)
        {
            EnterCriticalSection(&g_rowsLock);
            previousRows = g_rows;
            LeaveCriticalSection(&g_rowsLock);
        }

        // Stabilization/roster-change compares against real (live) rows only, so the synthetic
        // "Disconnected" placeholders carried in g_rows don't churn the comparison every refresh.
        std::vector<OverlayRow> previousReal;
        previousReal.reserve(previousRows.size());
        for (size_t i = 0; i < previousRows.size(); i++)
            if (!previousRows[i].disconnected)
                previousReal.push_back(previousRows[i]);

        bool rosterChanged = OverlayRosterChanged(rows, previousReal);

        StabilizeRowsWithPrevious(rows, previousReal, rosterChanged);
        ApplyTruePingToRows(rows);
        StabilizeRowsWithPrevious(rows, previousReal, rosterChanged);

        DumpDebugRows(rows, worldRows, nodesById);
        FlushPacketRateLog();

        if (g_rowsLockReady)
        {
            EnterCriticalSection(&g_rowsLock);

            ULONGLONG now = GetTickCount64();
            for (size_t i = 0; i < rows.size(); i++)
            {
                OverlayRow& newRow = rows[i];

                for (size_t j = 0; j < g_rows.size(); j++)
                {
                    const OverlayRow& oldRow = g_rows[j];
                    if (oldRow.playerNo == newRow.playerNo && oldRow.hpOneUntilTick > newRow.hpOneUntilTick)
                    {
                        newRow.hpOneUntilTick = oldRow.hpOneUntilTick;
                        break;
                    }
                }

                // Display-only: read the latched 1HP flash. The flash is STARTED elsewhere, edge-
                // triggered on the transition to 1HP (the HP-write hook and the HP poll) -- never here,
                // so a player sitting at 1HP flashes once for a fixed 1.5s then reverts to a normal bar
                // instead of re-flashing every window. Take the end tick as-is while it is live.
                std::unordered_map<uintptr_t, ULONGLONG>::iterator forcedOne = g_oneHpUntilByChr.find(newRow.chr);
                if (forcedOne != g_oneHpUntilByChr.end() && forcedOne->second > now)
                    newRow.hpOneUntilTick = forcedOne->second;
                newRow.oneHpRank = OneHpRaceRank(newRow.chr, now);
            }

            for (std::unordered_map<uintptr_t, ULONGLONG>::iterator it = g_oneHpUntilByChr.begin(); it != g_oneHpUntilByChr.end(); )
            {
                if (it->second + 5000 < now)
                    it = g_oneHpUntilByChr.erase(it);
                else
                    ++it;
            }

            for (std::unordered_map<uintptr_t, OneHpRank>::iterator it = g_oneHpRankByChr.begin(); it != g_oneHpRankByChr.end(); )
            {
                if (it->second.untilTick + 5000 < now)
                    it = g_oneHpRankByChr.erase(it);
                else
                    ++it;
            }

            // Carry/forward "Disconnected" placeholder rows (left-without-dying), append survivors.
            ApplyDisconnectedRows(rows, previousRows);

            g_rows = rows;
            g_worldRows = worldRows;
            LeaveCriticalSection(&g_rowsLock);
        }

        Sleep(g_refreshMs);
    }

    WriteLogLine("Poll thread stopped.");
    return 0;
}

static DWORD WINAPI HpPollThread(LPVOID)
{
    WriteLogLine("HP poll thread started.");

    // Give the HP watcher the best chance of catching a one-frame 1 HP value.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

    while (g_running)
    {
        if (g_showHp && g_rowsLockReady)
        {
            std::vector<WorldActorRow> worldRows = ReadWorldActors();

            EnterCriticalSection(&g_rowsLock);

            ULONGLONG now = GetTickCount64();

            for (size_t i = 0; i < g_rows.size(); i++)
            {
                OverlayRow& row = g_rows[i];

                if (row.disconnected)
                    continue; // placeholder row: no live HP to poll

                int oldHp = row.hp;
                int oldHpMax = row.hpMax;
                bool oldHadHp = row.hasHp;

                for (size_t j = 0; j < worldRows.size(); j++)
                {
                    const WorldActorRow& w = worldRows[j];
                    if (!w.valid || w.playerNo != row.playerNo)
                        continue;

                    if (!w.hasHp)
                        break;

                    row.hasHp = w.hasHp;
                    row.hp = w.hp;
                    row.hpMax = w.hpMax;
                    row.hpCurrentOffset = w.hpCurrentOffset;
                    row.hpMaxOffset = w.hpMaxOffset;

                    if (row.hasHp)
                    {
                        // Edge-triggered: fire only on the TRANSITION to 1HP (not every frame the actor
                        // sits at 1), so the flash is a single fixed 1.5s that then reverts to normal.
                        bool oneHpEdge = (oldHadHp && oldHp != 1 && row.hp == 1);

                        bool instantRefillHit = false;
                        if (g_hpDetectInstantRefill && oldHadHp && oldHp > 1 && row.hp > oldHp)
                        {
                            int gain = row.hp - oldHp;
                            int maxHp = row.hpMax > 0 ? row.hpMax : oldHpMax;
                            bool nearFull = (maxHp > 0 && row.hp >= maxHp - 2);

                            if (gain >= g_hpInstantRefillMinGain && nearFull)
                                instantRefillHit = true;
                        }

                        if (oneHpEdge || instantRefillHit)
                        {
                            row.hpOneUntilTick = StartOneHpFlash(row.chr, now);   // latched fixed 1.5s
                            row.oneHpRank = OneHpRaceRank(row.chr, now);
                        }
                    }

                    break;
                }

                // Damage chip: when HP drops, hold the pre-hit level as a lingering yellow
                // segment (so you can see how much was just taken). Rapid hits accumulate to
                // the highest recent level until the linger expires.
                if (row.hasHp && oldHadHp && oldHp >= 0 && row.hp < oldHp && row.hpMax > 0)
                {
                    int ghostHp = oldHp;
                    std::unordered_map<uintptr_t, DmgGhost>::iterator g = g_dmgGhostByChr.find(row.chr);
                    if (g != g_dmgGhostByChr.end() && g->second.untilTick > now && g->second.ghostHp > ghostHp)
                        ghostHp = g->second.ghostHp;
                    DmgGhost dg; dg.ghostHp = ghostHp; dg.untilTick = now + g_hpDmgLingerMs;
                    g_dmgGhostByChr[row.chr] = dg;
                }
                {
                    std::unordered_map<uintptr_t, DmgGhost>::iterator g = g_dmgGhostByChr.find(row.chr);
                    if (g != g_dmgGhostByChr.end() && g->second.untilTick > now && g->second.ghostHp > row.hp)
                    {
                        row.hpGhost = g->second.ghostHp;
                        row.hpGhostUntilTick = g->second.untilTick;
                    }
                    else
                    {
                        row.hpGhost = -1;
                        row.hpGhostUntilTick = 0;
                    }
                }
            }

            for (std::unordered_map<uintptr_t, DmgGhost>::iterator it = g_dmgGhostByChr.begin(); it != g_dmgGhostByChr.end(); )
            {
                if (it->second.untilTick + 2000 < now) it = g_dmgGhostByChr.erase(it);
                else ++it;
            }

            LeaveCriticalSection(&g_rowsLock);
        }

        Sleep(g_hpPollMs);
    }

    WriteLogLine("HP poll thread stopped.");
    return 0;
}

// ------------------------------------------------------------
// Direct3D backend: rasterize the same rows into a tight 32-bit BGRA bitmap
// (reusing the exact GDI text/outline drawing) and hand it to D3DOverlay, which
// draws it as a single in-frame quad. No window, no DWM composition.
// ------------------------------------------------------------
static void RenderOverlayToDIBAndSubmit()
{
    // Master hotkey toggle: submit an empty bitmap so the in-frame overlay clears. The live
    // settings panel is exempt -- it must stay visible even with the rows toggled off.
    if (!g_overlayVisible && !g_settingsOpen)
    {
        D3DOverlay_Submit(NULL, 0, 0, (int)g_corner, g_paddingX, g_paddingY);
        return;
    }

    std::vector<OverlayRow> rows;
    if (g_rowsLockReady)
    {
        EnterCriticalSection(&g_rowsLock);
        rows = g_rows;
        LeaveCriticalSection(&g_rowsLock);
    }

    // Rows hidden by the master toggle: drop them so only the settings panel (which got us
    // past the early-out above) rasterizes. Setup panel is also gated on g_overlayVisible.
    if (!g_overlayVisible)
        rows.clear();

    {
        static int s_lastRowCount = -1;
        if ((int)rows.size() != s_lastRowCount)
        {
            WriteLogf("[mctde-d3d] submit rows %d -> %d", s_lastRowCount, (int)rows.size());
            s_lastRowCount = (int)rows.size();
        }
    }

    // The controller-setup panel can render on its own at the main menu, where no
    // player rows exist yet. Gated on g_overlayVisible so Shift+F3 hides it too.
    bool drawSetup = g_showControllerSetup && g_overlayVisible;
    bool drawSettings = g_settingsOpen;

    if (rows.empty() && !drawSetup && !drawSettings)
    {
        D3DOverlay_Submit(NULL, 0, 0, (int)g_corner, g_paddingX, g_paddingY);
        return;
    }

    // Classic Font: match the in-game menu font size. DS1's UI is authored for 720p and scaled by
    // the render resolution, so render the bitmap font at the same whole-number UI factor
    // (renderH/720). Integer factor keeps it crisp; sizing tracks the game menu exactly.
    if (g_useDsFont && DSFont_Ready())
    {
        int rh = D3DOverlay_RenderHeight();
        int cell = DSFont_CellHeight();
        float scale = ((rh > 0) ? (float)rh / (float)DS_UI_REF_H : 1.0f) * (g_dsFontPercent / 100.0f);
        if (scale < 0.4f) scale = 0.4f;
        if (scale > 8.0f) scale = 8.0f;
        DSFont_SetScale(scale);                                // exact scale, no pixel rounding
        DSFont_SetSmooth(g_dsFontSmooth != 0);                 // bilinear (game-like) vs hard point
        int fh = (int)(scale * cell + 0.5f);                   // integer height for layout + icons
        g_fontHeight   = fh;
        g_hpFontHeight = fh;
        g_lineHeight   = fh + fh / 8;
    }

    // Gauge scale: the in-game HP bar (like the whole HUD) is authored for the DS_UI_REF_H virtual
    // screen and drawn scaled by the render resolution, so blit the gauge at the same factor to sit
    // 1:1 with it. [Overlay] HpBarScale is an optional user multiplier (100 = exact HUD match). Set
    // unconditionally (the gauge shows in any font mode) and before the HP-field width is computed.
    {
        int rhg = D3DOverlay_RenderHeight();
        float gs = ((rhg > 0) ? (float)rhg / (float)DS_UI_REF_H : 1.0f) * (g_hpBarScalePct / 100.0f);
        if (gs < 0.4f) gs = 0.4f;
        if (gs > 8.0f) gs = 8.0f;
        g_gaugeScale = gs;
    }

    HFONT smallFont = CreateFontA(
        g_fontHeight, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        ANSI_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        NONANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, g_fontFace);
    if (smallFont == NULL)
        smallFont = CreateFontA(g_fontHeight, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
            ANSI_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            NONANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, "Tahoma");

    HFONT hpFont = CreateFontA(
        g_hpFontHeight, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        ANSI_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        NONANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, g_fontFace);
    if (hpFont == NULL)
        hpFont = CreateFontA(g_hpFontHeight, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
            ANSI_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            NONANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, "Tahoma");

    HDC screenDC = GetDC(NULL);
    HDC hdc = CreateCompatibleDC(screenDC);

    HFONT oldFont = (HFONT)SelectObject(hdc, hpFont);
    TEXTMETRICA hpTm; ZeroMemory(&hpTm, sizeof(hpTm));
    GetTextMetricsA(hdc, &hpTm);
    if (g_useDsFont && DSFont_Ready()) { hpTm.tmHeight = g_hpFontHeight; hpTm.tmAveCharWidth = DSFont_MeasureUTF8("0", 1, g_hpFontHeight); }
    SIZE hpMaxSize; ZeroMemory(&hpMaxSize, sizeof(hpMaxSize));
    MeasA(hdc, "9999HP", 6, g_hpFontHeight, &hpMaxSize);
    // Disconnected placeholder rows render "Disconnected" in the HP column; widen it to fit.
    for (size_t di = 0; di < rows.size(); di++)
    {
        if (rows[di].disconnected)
        {
            SIZE dcSize; ZeroMemory(&dcSize, sizeof(dcSize));
            MeasA(hdc, "Disconnected", 12, g_hpFontHeight, &dcSize);
            if (dcSize.cx > hpMaxSize.cx) hpMaxSize.cx = dcSize.cx;
            break;
        }
    }

    SelectObject(hdc, smallFont);
    TEXTMETRICA smallTm; ZeroMemory(&smallTm, sizeof(smallTm));
    GetTextMetricsA(hdc, &smallTm);
    if (g_useDsFont && DSFont_Ready()) { smallTm.tmHeight = g_fontHeight; smallTm.tmAveCharWidth = DSFont_MeasureUTF8("n", 1, g_fontHeight); }
    SIZE markerMaxSize; ZeroMemory(&markerMaxSize, sizeof(markerMaxSize));
    if (g_showPing)
        MeasA(hdc, "999MS(C)", 8, g_fontHeight, &markerMaxSize);
    if (g_showLocalMarker)
    {
        SIZE localMarkerMaxSize; ZeroMemory(&localMarkerMaxSize, sizeof(localMarkerMaxSize));
        MeasA(hdc, "\\[T]/", 5, g_fontHeight, &localMarkerMaxSize);
        if (localMarkerMaxSize.cx > markerMaxSize.cx)
            markerMaxSize.cx = localMarkerMaxSize.cx;
    }

    int lineHeight = g_lineHeight;
    if (lineHeight < hpTm.tmHeight + 2)
        lineHeight = hpTm.tmHeight + 2;

    // HP column is gated by [HP] Enabled (subsystem) AND [Overlay] ShowHp (display).
    bool drawHpField = g_showHp && g_showHpField;
    // The marker gutter collapses to zero when neither marker can ever appear.
    bool anyMarker = g_showPing || g_showLocalMarker;
    // With the textured gauge, the HP field reserves the fixed two-segment bar width (1:1 with the
    // in-game bar); otherwise it sizes to the HP text (bar or number).
    int hpFieldWidth;
    if (!drawHpField)                        hpFieldWidth = 0;
    else if (g_hpBars && g_gaugeReady)       hpFieldWidth = GaugeBarWpx() + 6;
    else                                     hpFieldWidth = (g_hpBars ? hpMaxSize.cx * 2 : hpMaxSize.cx) + 6;
    int markerGutterWidth = anyMarker ? (markerMaxSize.cx + g_markerGutterExtra) : 0;
    int nameX = hpFieldWidth + markerGutterWidth;
    int totalLines = (int)rows.size();
    int blockHeight = totalLines * lineHeight;

    // Measure the widest name so the bitmap is sized tightly (no clipping).
    int maxNameWidth = 0;
    if (g_showName)
    {
        for (size_t i = 0; i < rows.size(); i++)
        {
            const char* nm = rows[i].name.c_str();
            int len = lstrlenA(nm);
            if (len <= 0)
                continue;
            SIZE ns; ZeroMemory(&ns, sizeof(ns));
            MeasA(hdc, nm, len, g_fontHeight, &ns);
            if (ns.cx > maxNameWidth)
                maxNameWidth = ns.cx;
        }
        // Classic Font: reserve room for the covenant icon drawn left of the name.
        if (g_useDsFont && DSFont_Ready() && g_iconsReady && maxNameWidth > 0)
            maxNameWidth += g_fontHeight + 3;
    }

    // Column order: HP | marker | name. On a RIGHT-anchored corner, mirror it to name | marker |
    // HP so the HP element hugs the screen edge instead of the name (which otherwise leaves the
    // whole row "padded" off the corner). Same total width either way.
    bool rightAlign = (g_corner == CORNER_TOP_RIGHT || g_corner == CORNER_BOTTOM_RIGHT);
    int colHpX, colMarkerX, colNameX;
    if (rightAlign)
    {
        colNameX   = 0;
        colMarkerX = maxNameWidth;
        colHpX     = maxNameWidth + markerGutterWidth;
    }
    else
    {
        colHpX     = 0;
        colMarkerX = hpFieldWidth;
        colNameX   = hpFieldWidth + markerGutterWidth;
    }

    // Measure the controller-setup panel so the bitmap fits it above the rows.
    int setupWidth = 0;
    int setupHeight = 0;
    if (drawSetup)
    {
        SelectObject(hdc, smallFont);
        MeasureControllerSetupPanel(hdc, &setupWidth, &setupHeight);
    }

    // Measure the live settings panel likewise.
    int settingsWidth = 0;
    int settingsHeight = 0;
    if (drawSettings)
    {
        SelectObject(hdc, smallFont);
        MeasureLiveSettingsPanel(hdc, &settingsWidth, &settingsHeight);
    }

    int contentW = nameX + maxNameWidth + 3;   // small trailing margin (keeps the name outline unclipped)
    if (drawSetup && setupWidth + 8 > contentW)
        contentW = setupWidth + 8;
    if (drawSettings && settingsWidth + 8 > contentW)
        contentW = settingsWidth + 8;

    // Detailed HP-bar style prints the HP number on the OUTER side of the name. The bitmap is
    // otherwise sized tightly, so reserve room for it: on the left when columns are mirrored
    // (name left-most), otherwise on the right. All row/setup drawing shifts right by leftPad.
    int leftPad = 0, rightPad = 0;
    if (g_hpBars && g_hpBarStyle == HPBAR_DETAILED && g_showName)
    {
        SIZE dmgMax; ZeroMemory(&dmgMax, sizeof(dmgMax));
        MeasA(hdc, "9999", 4, g_fontHeight, &dmgMax);
        int reserve = dmgMax.cx + smallTm.tmAveCharWidth + 3;
        if (rightAlign) leftPad = reserve; else rightPad = reserve;
        contentW += leftPad + rightPad;
    }
    int contentH = blockHeight + setupHeight + settingsHeight + 2;
    if (contentW < 1) contentW = 1;
    if (contentH < 1) contentH = 1;

    // Top-down 32bpp DIB so row 0 is the top scanline.
    BITMAPINFO bmi;
    ZeroMemory(&bmi, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = contentW;
    bmi.bmiHeader.biHeight = -contentH;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = NULL;
    HBITMAP dib = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);

    if (dib != NULL && bits != NULL)
    {
        HBITMAP oldBmp = (HBITMAP)SelectObject(hdc, dib);

        // Always magenta color-key fill: GDI graphics (HP bars, boxes) draw opaque and get keyed to
        // alpha in the post-pass. DSFont text is DEFERRED (DsPush) and composited AFTER that pass so
        // glyph anti-aliasing blends over the finished bars/background, not over magenta.
        g_rtBits = (uint32_t*)bits; g_rtW = contentW; g_rtH = contentH; g_rtStride = contentW;
        g_rtActive = (g_useDsFont && DSFont_Ready());
        g_dsCurPx = g_fontHeight;
        g_dsCmds.clear();
        g_dsIconCmds.clear();
        g_dsGaugeCmds.clear();
        {
            RECT rcAll = { 0, 0, contentW, contentH };
            HBRUSH keyBrush = CreateSolidBrush(OVERLAY_TRANSPARENT_KEY);
            FillRect(hdc, &rcAll, keyBrush);
            DeleteObject(keyBrush);
        }

        SetBkMode(hdc, TRANSPARENT);

        int x = leftPad;   // reserve a left gutter for the detailed-style damage number (0 otherwise)
        int y = 0;

        // Live settings panel rides at the top of the bitmap when open.
        if (drawSettings)
        {
            SelectObject(hdc, smallFont);
            y = DrawLiveSettingsPanel(hdc, x, y);
        }

        // Controller-setup panel rides above the rows in the same bitmap.
        if (drawSetup)
        {
            SelectObject(hdc, smallFont);
            y = DrawControllerSetupPanel(hdc, x, y);
        }

        for (size_t i = 0; i < rows.size(); i++)
        {
            const OverlayRow& row = rows[i];

            char pingText[32];
            char pingSourceText[8];
            char hpText[32];
            char hpLine[64];
            char markerLine[64];
            const char* nameLine = row.name.c_str();

            if (g_showPing && row.hasPing && row.ping >= 0)
                FormatFixedField(pingText, sizeof(pingText), row.ping, 3, "---");
            else
                lstrcpyA(pingText, "---");

            pingSourceText[0] = 0;
            if (g_truePingShowSourceMarker && g_showPing && row.hasPing && row.ping >= 0 && !row.hasTruePing && !row.isLocal)
                lstrcpyA(pingSourceText, "(C)");

            if (g_showHp && row.hasHp && row.hp >= 0)
                FormatFixedField(hpText, sizeof(hpText), row.hp, 4, "----");
            else
                lstrcpyA(hpText, "----");

            wsprintfA(hpLine, "%sHP", hpText);
            if (row.isLocal)
                lstrcpyA(markerLine, "\\[T]/");
            else
                wsprintfA(markerLine, "%sMS%s", pingText, pingSourceText);

            if (row.disconnected)
            {
                // Placeholder for a player who left without dying: "Disconnected    ---MS    Name".
                lstrcpyA(hpLine, "Disconnected");
                lstrcpyA(markerLine, "---MS");
            }

            int hpY = y + ((lineHeight - hpTm.tmHeight) / 2);
            int smallY = y + ((lineHeight - smallTm.tmHeight) / 2);
            int markerGutterX = x + colMarkerX;
            int hpColX = x + colHpX;

            if (drawHpField)
            {
                if (g_hpBars && row.hasHp && row.hpMax > 0 && !row.disconnected)
                {
                    DrawOverlayHpBar(hdc, hpColX, hpY, hpFieldWidth - 6, hpTm.tmHeight, row, smallFont);
                }
                else
                {
                    SelectObject(hdc, hpFont);
                    g_dsCurPx = g_hpFontHeight;
                    DrawOverlayHp(hdc, hpColX, hpY, row, hpLine);
                }
            }

            SelectObject(hdc, smallFont);
            g_dsCurPx = g_fontHeight;

            bool drawMarker = row.isLocal ? g_showLocalMarker : g_showPing;
            if (drawMarker)
            {
                // Own row: show the white circlet icon in place of the "\[T]/" text. Icons only
                // composite in Classic Font mode (the g_rtActive flush), so gate on it and fall back to
                // the text marker otherwise.
                if (row.isLocal && g_iconsReady && g_useDsFont && DSFont_Ready() &&
                    ICON_LOCAL_MARKER < g_iconCount)
                {
                    int size = g_fontHeight;
                    int ix = markerGutterX + max(0, (markerGutterWidth - size) / 2);
                    int iy = y + max(0, (lineHeight - size) / 2);
                    DsIconCmd c; c.idx = ICON_LOCAL_MARKER; c.x = ix; c.y = iy; c.size = size;
                    g_dsIconCmds.push_back(c);
                }
                else
                {
                    SIZE markerSize; ZeroMemory(&markerSize, sizeof(markerSize));
                    MeasA(hdc, markerLine, lstrlenA(markerLine), g_fontHeight, &markerSize);
                    int markerX = markerGutterX + max(0, (markerGutterWidth - markerSize.cx) / 2);
                    // Ping/marker text is neutral info -> white, NOT role-coloured (which renders black
                    // for invaders/forest/blue). Always neutral white; disconnected grey. Never 1HP-tinted.
                    COLORREF markerFill = row.disconnected ? RGB(150, 150, 150) : RGB(240, 240, 240);
                    DrawTextOutlineThick(hdc, markerX, smallY, RGB(0, 0, 0), markerFill, markerLine);
                }
            }

            if (g_showName)
            {
                bool iconsActive = (g_useDsFont && DSFont_Ready() && g_iconsReady);
                int  ico    = iconsActive ? IconIndexForRow(row) : -1;
                int  iconW  = g_fontHeight;
                int  slot   = iconsActive ? (iconW + 3) : 0;   // icon column (reserved for every row)
                int  colLeft = x + colNameX;
                int  colRight = colLeft + maxNameWidth;

                SIZE ns; ZeroMemory(&ns, sizeof(ns));
                MeasA(hdc, nameLine, lstrlenA(nameLine), g_fontHeight, &ns);

                int nameX;
                if (rightAlign)
                {
                    // Right-anchored: icon to the RIGHT of the name, name right-aligned to the column.
                    // The icon slot is reserved for every row so names line up regardless of icon.
                    nameX = colRight - slot - ns.cx;
                    if (ico >= 0)
                    {
                        DsIconCmd c; c.idx = ico; c.x = colRight - iconW; c.y = smallY; c.size = iconW;
                        g_dsIconCmds.push_back(c);
                    }
                }
                else
                {
                    // Left-anchored: icon to the LEFT of the name, name left-aligned.
                    nameX = colLeft;
                    if (ico >= 0)
                    {
                        DsIconCmd c; c.idx = ico; c.x = nameX; c.y = smallY; c.size = iconW;
                        g_dsIconCmds.push_back(c);
                        nameX += iconW + 3;
                    }
                }

                // No outline on the name in Classic Font mode (icon carries the type; g_dsNameCtx
                // stays false so DrawTextOutlineThick draws the fill only).
                if (g_useDsFont && DSFont_Ready())
                    DrawTextOutlineThick(hdc, nameX, smallY, RGB(0, 0, 0), RGB(240, 240, 240), nameLine);
                else
                    DrawOverlayName(hdc, nameX, smallY, row, nameLine);

                // Detailed style: the HP number sits on the outer side of the name (to its left on a
                // right-anchored corner, to its right otherwise) -- anchored to the actual name X.
                if (g_hpBars && g_hpBarStyle == HPBAR_DETAILED && row.hasHp && row.hpMax > 0 && !row.disconnected)
                {
                    SelectObject(hdc, smallFont);
                    DrawNameHpNumber(hdc, nameX, ns.cx, smallY, smallFont, row, rightAlign, smallTm.tmAveCharWidth);
                }
            }

            y += lineHeight;
        }

        GdiFlush();

        // GDI leaves the alpha byte at 0. Convert the color-key to transparent and make every other
        // (GDI-drawn) pixel opaque, producing valid A8R8G8B8 (0xAARRGGBB).
        {
            DWORD* px = (DWORD*)bits;
            int count = contentW * contentH;
            for (int i = 0; i < count; i++)
            {
                DWORD c = px[i];
                if ((c & 0x00FFFFFF) == 0x00FF00FF) // OVERLAY_TRANSPARENT_KEY = magenta
                    px[i] = 0x00000000;
                else
                    px[i] = c | 0xFF000000;
            }
        }

        // Composite the deferred DSFont glyphs over the finished (keyed) buffer with real alpha,
        // so text sits on top of the HP bars and blends cleanly against the transparent background.
        // Gauge frames blit over the finished (keyed) bars in any font mode -- they only need the D3D
        // target, not the DsFont deferred-text machinery. They go first so covenant icons and names on
        // the same row sit on top.
        if (g_rtBits)
        {
            for (size_t gi = 0; gi < g_dsGaugeCmds.size(); gi++)
            {
                const DsGaugeCmd& gc = g_dsGaugeCmds[gi];
                BlitGaugeRT(gc.src, gc.sw, gc.sh, gc.dx, gc.dy, gc.dw, gc.dh);
            }
        }
        if (g_rtActive)
        {
            for (size_t ii = 0; ii < g_dsIconCmds.size(); ii++)
            {
                const DsIconCmd& ic = g_dsIconCmds[ii];
                BlitIconRT(ic.idx, ic.x, ic.y, ic.w > 0 ? ic.w : ic.size, ic.size);
            }
            for (size_t ci = 0; ci < g_dsCmds.size(); ci++)
            {
                const DsTextCmd& cmd = g_dsCmds[ci];
                DSFont_DrawUTF8(g_rtBits, g_rtW, g_rtH, g_rtStride, cmd.x, cmd.y,
                                cmd.text.c_str(), (int)cmd.text.size(), cmd.fill, cmd.px, cmd.outline, cmd.rad);
            }
        }

        D3DOverlay_Submit(bits, contentW, contentH, (int)g_corner, g_paddingX, g_paddingY);

        g_rtActive = false; g_rtBits = nullptr; g_dsCmds.clear(); g_dsIconCmds.clear(); g_dsGaugeCmds.clear();
        SelectObject(hdc, oldBmp);
    }

    SelectObject(hdc, oldFont);
    if (dib) DeleteObject(dib);
    DeleteObject(smallFont);
    DeleteObject(hpFont);
    DeleteDC(hdc);
    ReleaseDC(NULL, screenDC);
}

static DWORD WINAPI D3DSubmitThread(LPVOID)
{
    WriteLogLine("D3D overlay submit thread started.");
    int tick = 0;
    while (g_running)
    {
        if ((tick++ % 16) == 0)
            LoadConfig(false); // refresh config ~1Hz instead of every submit
        RenderOverlayToDIBAndSubmit();
        Sleep(g_d3dSubmitMs);
    }
    WriteLogLine("D3D overlay submit thread stopped.");
    return 0;
}

static DWORD WINAPI OverlayThread(LPVOID)
{
    WriteLogLine("Overlay thread started.");

    if (g_renderBackend == 1)
    {
        WriteLogLine("Overlay backend = d3d (in-frame). Skipping layered window.");
        return D3DSubmitThread(NULL);
    }

    WNDCLASSEXA wc;
    ZeroMemory(&wc, sizeof(wc));

    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = OverlayWndProc;
    wc.hInstance = g_hInstance;
    wc.lpszClassName = "MCTDE_NetOverlay_Window_Class";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);

    RegisterClassExA(&wc);

    g_gameWnd = FindGameWindow();
    if (g_gameWnd != NULL)
        WriteLogf("Initial game window: %08X", (DWORD)g_gameWnd);
    else
        WriteLogLine("Initial game window not found. Overlay will stay hidden until found.");

    DWORD exStyle = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
    if (g_forceTopmost)
        exStyle |= WS_EX_TOPMOST;

    HWND owner = NULL;
    if (!g_forceTopmost && g_gameWnd != NULL && IsWindow(g_gameWnd))
        owner = g_gameWnd;

    g_overlayWnd = CreateWindowExA(
        exStyle,
        wc.lpszClassName,
        "MCTDE Net Overlay v40",
        WS_POPUP,
        0,
        0,
        100,
        100,
        owner,
        NULL,
        g_hInstance,
        NULL
    );

    if (g_overlayWnd == NULL)
    {
        WriteLogf("Failed to create overlay window. GetLastError=%lu", GetLastError());
        return 0;
    }

    g_overlayOwnerWnd = owner;
    WriteLogf("Created overlay window: %08X owner=%08X", (DWORD)g_overlayWnd, (DWORD)g_overlayOwnerWnd);

    SetLayeredWindowAttributes(g_overlayWnd, OVERLAY_TRANSPARENT_KEY, 255, LWA_COLORKEY);
    SetTimer(g_overlayWnd, 1, (UINT)(g_repaintMs > 0 ? g_repaintMs : 66), NULL);

    UpdateOverlayPosition();
    ShowWindow(g_overlayWnd, SW_SHOWNOACTIVATE);

    MSG msg;
    while (g_running && GetMessageA(&msg, NULL, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    WriteLogLine("Overlay thread stopped.");
    return 0;
}

// Polls the configured virtual-key and flips g_overlayVisible on a rising edge.
// Only fires while the game window is focused so the bind never triggers while the
// user is alt-tabbed and typing elsewhere.
static bool ShowSteamControllerBindingPanel();   // defined below, near the nudge thread

// XInput, resolved at runtime so there's no new link dependency. Prefer the copy the
// game already loaded (xinput1_3 for PTDE) so we see the same pad state Steam Input
// feeds the game.
typedef DWORD (WINAPI* XInputGetStateFn)(DWORD, XINPUT_STATE*);
static XInputGetStateFn ResolveXInputGetState()
{
    static XInputGetStateFn fn = NULL;
    static bool tried = false;
    if (tried)
        return fn;
    tried = true;

    const char* names[] = { "xinput1_3.dll", "xinput1_4.dll", "xinput9_1_0.dll" };
    HMODULE mod = NULL;
    for (int i = 0; i < 3 && !mod; i++)
        mod = GetModuleHandleA(names[i]);
    for (int i = 0; i < 3 && !mod; i++)
        mod = LoadLibraryA(names[i]);
    if (mod)
        fn = (XInputGetStateFn)GetProcAddress(mod, "XInputGetState");
    WriteLogf("XInput for controller-setup hide combo: %s", fn ? "resolved" : "unavailable");
    return fn;
}

// Polls every connected pad once. Returns true when any holds L1+R1+L2+R2 (LB+RB+LT+RT) at
// once; *activity is set when any pad shows deliberate input (a button, a stick past the deadzone,
// or a pulled trigger) and *connected when any pad answered. Slots that report "not connected" are
// re-checked about once a second, since polling empty slots in old XInput is slow.
static bool PollPadsForSetup(bool* activity, bool* connected)
{
    *activity = false; *connected = false;
    XInputGetStateFn getState = ResolveXInputGetState();
    if (!getState)
        return false;
    bool combo = false;

    static int emptySlotWait[XUSER_MAX_COUNT] = { 0 };
    for (DWORD i = 0; i < XUSER_MAX_COUNT; i++)
    {
        if (emptySlotWait[i] > 0)
        {
            emptySlotWait[i]--;
            continue;
        }

        XINPUT_STATE st;
        ZeroMemory(&st, sizeof(st));
        if (getState(i, &st) != ERROR_SUCCESS)
        {
            emptySlotWait[i] = 33;   // ~1s at the 30ms hotkey tick
            continue;
        }

        *connected = true;
        const XINPUT_GAMEPAD& g = st.Gamepad;
        const SHORT DZ = 9000;
        if (g.wButtons != 0 ||
            g.bLeftTrigger > XINPUT_GAMEPAD_TRIGGER_THRESHOLD || g.bRightTrigger > XINPUT_GAMEPAD_TRIGGER_THRESHOLD ||
            g.sThumbLX > DZ || g.sThumbLX < -DZ || g.sThumbLY > DZ || g.sThumbLY < -DZ ||
            g.sThumbRX > DZ || g.sThumbRX < -DZ || g.sThumbRY > DZ || g.sThumbRY < -DZ)
            *activity = true;

        const WORD bumpers = XINPUT_GAMEPAD_LEFT_SHOULDER | XINPUT_GAMEPAD_RIGHT_SHOULDER;
        if ((g.wButtons & bumpers) == bumpers &&
            g.bLeftTrigger > XINPUT_GAMEPAD_TRIGGER_THRESHOLD &&
            g.bRightTrigger > XINPUT_GAMEPAD_TRIGGER_THRESHOLD)
            combo = true;
    }
    return combo;
}

// True when the keyboard or mouse shows input this tick: any key or mouse button down. Used to
// switch the setup panel's hide line to the Shift+F2 bind. Cursor MOVEMENT is deliberately not
// counted: DSFix's cursor capture (and the game itself) re-centre the cursor every frame, which
// would read as mouse input and flip a controller player's hint to the keyboard bind.
static bool KbmActivity()
{
    for (int vk = 0x01; vk <= 0xFE; vk++)
    {
        if (vk == 0x07 || (vk >= 0x0A && vk <= 0x0B) || vk == 0xFF) continue;
        if (GetAsyncKeyState(vk) & 0x8000) return true;
    }
    return false;
}

static DWORD WINAPI HotkeyThread(LPVOID)
{
    WriteLogLine("Hotkey thread started.");
    bool prevDown = false;
    bool setupPrevDown = false;
    bool setupKbPrevDown = false;     // Shift+F2 edge
    bool setupInputSeen = false;      // any deliberate input yet? until then the hint follows pad presence
    bool setupPadSeen = false;        // last logged pad presence
    DWORD lastPadTick = 0;
    // Optional manual trigger for the Steam controller binding panel (0 = off).
    int bindKey = GetPrivateProfileIntA("Controller", "BindingNudgeKey", 0, g_iniPath);
    bool bindPrevDown = false;
    // Live settings quick-panel edge state (open/close + Up/Down/toggle).
    bool settingsOpenPrev = false, navUpPrev = false, navDnPrev = false, navTogPrev = false;
    while (g_running)
    {
        // Resolve game focus once per tick; the binds below only fire while the game
        // window is foreground so they never trigger while alt-tabbed and typing.
        bool gameFocused = false;
        HWND fg = GetForegroundWindow();
        if (fg != NULL)
        {
            DWORD fgPid = 0;
            GetWindowThreadProcessId(fg, &fgPid);
            gameFocused = (fgPid == GetCurrentProcessId());
        }

        if (bindKey > 0 && bindKey <= 255)
        {
            bool bd = (GetAsyncKeyState(bindKey) & 0x8000) != 0;
            if (bd && !bindPrevDown)
            {
                WriteLogf("ControllerNudge: manual trigger via hotkey (vk=0x%02X).", bindKey);
                ShowSteamControllerBindingPanel();
            }
            bindPrevDown = bd;
        }

        // Controller-setup panel: hide binds + input-device detection. Holding L1+R1+L2+R2 on any
        // pad, or Shift+F2 on the keyboard, hides the panel on a rising edge and persists
        // ShowControllerSetup=0 so it stays hidden across launches. While it shows, the last input
        // device decides which bind its "hide" line names. Only polled while the panel is showing.
        {
            if (g_showControllerSetup)
            {
                bool padActive = false, padConnected = false;
                bool down = PollPadsForSetup(&padActive, &padConnected);
                if (padConnected != setupPadSeen)
                {
                    setupPadSeen = padConnected;
                    WriteLogLine(padConnected ? "Setup panel: XInput pad connected." : "Setup panel: no XInput pad.");
                }
                if (gameFocused)
                {
                    DWORD nowTick = GetTickCount();
                    if (padActive)
                    {
                        lastPadTick = nowTick;
                        setupInputSeen = true;
                        if (!g_setupInputPad) { g_setupInputPad = true; WriteLogLine("Setup panel: controller input -> showing LB+RB+LT+RT."); }
                    }
                    // Keyboard/mouse only wins after the pad has been idle ~1s, so Steam Input's
                    // keyboard/mouse emulation of a pad can't flip the hint back and forth.
                    else if (nowTick - lastPadTick > 1000 && KbmActivity())
                    {
                        setupInputSeen = true;
                        if (g_setupInputPad)
                        {
                            g_setupInputPad = false;
                            WriteLogLine("Setup panel: keyboard/mouse input -> showing Shift+F2.");
                        }
                    }
                }
                // Until the player actually uses an input, follow pad presence: Proton/Wine can take a
                // few seconds after launch to expose the controller, so a one-shot check at startup
                // would wrongly settle on the keyboard bind.
                if (!setupInputSeen)
                    g_setupInputPad = padConnected;
                if (down && !setupPrevDown && gameFocused)
                {
                    g_showControllerSetup = false;
                    WritePrivateProfileStringA("Overlay", "ShowControllerSetup", "0", g_iniPath);
                    WriteLogLine("Controller setup panel hidden via L1+R1+L2+R2; ShowControllerSetup=0 saved.");
                }
                setupPrevDown = down;

                bool kbHide = (GetAsyncKeyState(g_setupHideKey) & 0x8000) &&
                              (g_setupHideModifier == 0 || (GetAsyncKeyState(g_setupHideModifier) & 0x8000));
                if (kbHide && !setupKbPrevDown && gameFocused && g_showControllerSetup)
                {
                    g_showControllerSetup = false;
                    WritePrivateProfileStringA("Overlay", "ShowControllerSetup", "0", g_iniPath);
                    WriteLogLine("Controller setup panel hidden via the keyboard bind; ShowControllerSetup=0 saved.");
                }
                setupKbPrevDown = kbHide;
            }
            else
            {
                setupPrevDown = false;
                setupKbPrevDown = false;
            }
        }

        // Live settings quick-panel. The settings bind (default Shift+F4) opens/closes the
        // panel; while open, the modifier + Up/Down move the highlighted row and modifier +
        // Enter/Left/Right toggle it -- writing the change to the INI (when the row persists)
        // and applying it in-frame. The Shift modifier keeps the nav keys off DS's own
        // bindings so the game ignores them. Only fires while the game window is focused.
        // NOTE: a bare in-game menu cursor may still move on Up/Down; fully blocking game
        // input (the game's input_state byte) is a possible future refinement.
        {
            bool modOk = (g_settingsModifier <= 0) ||
                ((GetAsyncKeyState(g_settingsModifier) & 0x8000) != 0);

            int sKey = g_settingsKey;
            bool openDown = (sKey > 0 && sKey <= 255) &&
                ((GetAsyncKeyState(sKey) & 0x8000) != 0);
            if (openDown && !settingsOpenPrev && gameFocused && modOk)
            {
                g_settingsOpen = !g_settingsOpen;
                WriteLogf("Settings panel %s via hotkey (vk=0x%02X mod=0x%02X).",
                    g_settingsOpen ? "opened" : "closed", sKey, g_settingsModifier);
            }
            settingsOpenPrev = openDown;

            if (g_settingsOpen && gameFocused && modOk)
            {
                bool up  = (GetAsyncKeyState(VK_UP)   & 0x8000) != 0;
                bool dn  = (GetAsyncKeyState(VK_DOWN) & 0x8000) != 0;
                bool tog = ((GetAsyncKeyState(VK_RETURN) & 0x8000) != 0) ||
                           ((GetAsyncKeyState(VK_LEFT)   & 0x8000) != 0) ||
                           ((GetAsyncKeyState(VK_RIGHT)  & 0x8000) != 0);

                if (up && !navUpPrev)
                    g_settingsCursor = (g_settingsCursor + kLiveSettingsCount - 1) % kLiveSettingsCount;
                if (dn && !navDnPrev)
                    g_settingsCursor = (g_settingsCursor + 1) % kLiveSettingsCount;
                if (tog && !navTogPrev)
                {
                    int idx = g_settingsCursor;
                    if (idx >= 0 && idx < kLiveSettingsCount)
                    {
                        LiveSettingItem& it = kLiveSettings[idx];
                        bool now = !(*it.var);
                        *it.var = now;
                        if (it.section != NULL && it.key != NULL)
                            WritePrivateProfileStringA(it.section, it.key, now ? "1" : "0", g_iniPath);
                        WriteLogf("Settings: %s -> %s%s.", it.label, now ? "ON" : "off",
                            it.section ? " (saved)" : "");
                    }
                }
                navUpPrev = up; navDnPrev = dn; navTogPrev = tog;
            }
            else
            {
                navUpPrev = navDnPrev = navTogPrev = false;
            }
        }

        int key = g_toggleKey;
        if (key > 0 && key <= 255)
        {
            bool down = (GetAsyncKeyState(key) & 0x8000) != 0;

            // Optional modifier must be held at the moment the key goes down.
            bool modOk = (g_toggleModifier <= 0) ||
                ((GetAsyncKeyState(g_toggleModifier) & 0x8000) != 0);

            if (down && !prevDown && gameFocused && modOk)
            {
                g_overlayVisible = !g_overlayVisible;
                WriteLogf("Overlay toggled %s via hotkey (vk=0x%02X mod=0x%02X).",
                    g_overlayVisible ? "ON" : "OFF", key, g_toggleModifier);
            }
            prevDown = down;
        }
        else
        {
            prevDown = false;
        }
        Sleep(30);
    }
    WriteLogLine("Hotkey thread stopped.");
    return 0;
}

// Anti-zombie watchdog. DS1 (with DSFix + this mod's background threads) can leave a lingering
// DARKSOULS.exe after the window closes if the game doesn't fully ExitProcess. Once we've seen
// the game window, we watch it; when it's destroyed AND no game window can be found for a few
// consecutive seconds (i.e. the game is really closing, not minimized or briefly recreated),
// we force a clean process exit. IsWindow() stays true while minimized, so this won't fire then.
static DWORD WINAPI WatchdogThread(LPVOID)
{
    WriteLogLine("Watchdog thread started.");

    HWND gw = NULL;
    while (g_running && gw == NULL)
    {
        gw = FindGameWindow();
        if (gw == NULL)
            Sleep(750);
    }
    if (!g_running)
        return 0;

    WriteLogf("Watchdog: tracking game window %08X", (DWORD)(uintptr_t)gw);

    int goneStreak = 0;
    while (g_running)
    {
        Sleep(1000);

        if (!g_exitWithGame)
        {
            goneStreak = 0;
            continue;
        }

        if (IsWindow(gw))           // true even while minimized; false only once destroyed
        {
            goneStreak = 0;
            continue;
        }

        HWND again = FindGameWindow();
        if (again != NULL)          // game recreated its window -> keep tracking the new one
        {
            gw = again;
            goneStreak = 0;
            continue;
        }

        if (++goneStreak >= 3)      // ~3s with no game window at all -> game is closing
        {
            WriteLogLine("Watchdog: game window gone; terminating process to avoid a zombie process.");
            g_running = false;
            // TerminateProcess, NOT ExitProcess, and no patch restore first. The restore path
            // suspends every other thread (ThreadFreezer) and then allocates/logs; if any
            // suspended thread holds the heap lock or the log lock, this thread deadlocks and
            // the exit never happens -- the exact zombie DARKSOULS.exe this watchdog exists to
            // prevent. ExitProcess has the same class of hazard (DLL detach against threads
            // that died holding locks). The process is dying, so in-memory patches need no
            // restore; terminate outright.
            TerminateProcess(GetCurrentProcess(), 0);
        }
    }

    WriteLogLine("Watchdog thread stopped.");
    return 0;
}

// ---------------------------------------------------------------------------
// Steam controller "binding panel" nudge.
//
// We launch under Steam appid 480 (Spacewar). Spacewar's stock controller
// config is Valve's "Official Configuration", which uses inputs that don't map
// to a real pad, so controllers appear dead in-game until the user manually
// applies Steam's "Gamepad" template. The correct binding is a SIGNED,
// cloud-synced blob we can't forge, but Steam exposes ShowBindingPanel(), which
// pops the in-overlay configurator one step from Browse Configs -> Templates ->
// Gamepad. We fire it once per install when a controller is actually connected.
//
// PTDE's bundled steam_api.dll is too old (ISteamController v001) to reach
// ShowBindingPanel, so we drive a modern steam_api.dll shipped beside us
// (default "mctde_input.dll") through its named *flat* exports. We never call
// SteamAPI_Init on it (that would be a second init and could disturb the game's
// networking / DSCM). Instead we borrow the game's already-valid HSteamUser/
// HSteamPipe and resolve the interface straight out of the running steamclient.
// All flat exports are __cdecl, so an arg-count mismatch across SDK versions is
// harmless (the caller cleans the stack). Everything is __try-guarded; the worst
// failure mode is "no panel appears", never a crash.
// ---------------------------------------------------------------------------

typedef int      (__cdecl* SteamHandleGetter_t)();                                  // GetHSteamUser/Pipe
typedef void*    (__cdecl* SteamInternal_CreateInterface_t)(const char*);
typedef void*    (__cdecl* SteamInternal_FindOrCreateUserInterface_t)(int, const char*);
typedef void*    (__cdecl* GetISteamInput_t)(void*, int, int, const char*);
typedef bool     (__cdecl* ISteamInput_Init_t)(void*, bool);
typedef void     (__cdecl* ISteamInput_RunFrame_t)(void*, bool);
typedef int      (__cdecl* ISteamInput_GetConnectedControllers_t)(void*, uint64_t*);
typedef bool     (__cdecl* ISteamInput_ShowBindingPanel_t)(void*, uint64_t);

#define MCTDE_STEAM_INPUT_MAX 16

// Resolve ISteamInput from the running Steam client and pop the binding panel if
// a controller is connected. Returns true only if ShowBindingPanel reported the
// overlay opened. Never throws; logs every step.
static bool ShowSteamControllerBindingPanel()
{
    HMODULE gameApi = GetModuleHandleA("steam_api.dll");
    if (!gameApi)
    {
        WriteLogLine("ControllerNudge: steam_api.dll not loaded yet; skipping.");
        return false;
    }

    SteamHandleGetter_t getUser = (SteamHandleGetter_t)GetProcAddress(gameApi, "SteamAPI_GetHSteamUser");
    SteamHandleGetter_t getPipe = (SteamHandleGetter_t)GetProcAddress(gameApi, "SteamAPI_GetHSteamPipe");
    if (!getUser || !getPipe)
    {
        WriteLogLine("ControllerNudge: game steam_api.dll missing GetHSteamUser/Pipe exports.");
        return false;
    }

    int hUser = 0, hPipe = 0;
    __try { hUser = getUser(); hPipe = getPipe(); }
    __except (EXCEPTION_EXECUTE_HANDLER) { WriteLogLine("ControllerNudge: GetHSteamUser/Pipe crashed."); return false; }
    if (hUser == 0)
    {
        WriteLogLine("ControllerNudge: HSteamUser is 0 (Steam not ready); will retry next launch.");
        return false;
    }

    // Locate the modern steam_api.dll we ship beside our DLL.
    char modName[64] = {0};
    GetPrivateProfileStringA("Controller", "BindingNudgeModule", "mctde_input.dll",
                             modName, sizeof(modName), g_iniPath);
    char modPath[MAX_PATH];
    lstrcpynA(modPath, g_iniPath, MAX_PATH);
    char* slash = strrchr(modPath, '\\');
    if (slash) slash[1] = '\0'; else modPath[0] = '\0';
    lstrcatA(modPath, modName);

    HMODULE modApi = LoadLibraryA(modPath);
    if (!modApi)
    {
        WriteLogf("ControllerNudge: could not load modern Steam DLL '%s' (err=%lu). "
                  "Ship a current steam_api.dll under that name to enable the controller nudge.",
                  modPath, GetLastError());
        return false;
    }

    SteamInternal_FindOrCreateUserInterface_t findIface =
        (SteamInternal_FindOrCreateUserInterface_t)GetProcAddress(modApi, "SteamInternal_FindOrCreateUserInterface");
    SteamInternal_CreateInterface_t createIface =
        (SteamInternal_CreateInterface_t)GetProcAddress(modApi, "SteamInternal_CreateInterface");
    GetISteamInput_t getInput =
        (GetISteamInput_t)GetProcAddress(modApi, "SteamAPI_ISteamClient_GetISteamInput");
    ISteamInput_Init_t inputInit =
        (ISteamInput_Init_t)GetProcAddress(modApi, "SteamAPI_ISteamInput_Init");
    ISteamInput_RunFrame_t inputRunFrame =
        (ISteamInput_RunFrame_t)GetProcAddress(modApi, "SteamAPI_ISteamInput_RunFrame");
    ISteamInput_GetConnectedControllers_t inputGetControllers =
        (ISteamInput_GetConnectedControllers_t)GetProcAddress(modApi, "SteamAPI_ISteamInput_GetConnectedControllers");
    ISteamInput_ShowBindingPanel_t inputShowPanel =
        (ISteamInput_ShowBindingPanel_t)GetProcAddress(modApi, "SteamAPI_ISteamInput_ShowBindingPanel");

    if (!inputInit || !inputGetControllers || !inputShowPanel || (!findIface && !(createIface && getInput)))
    {
        WriteLogLine("ControllerNudge: modern Steam DLL is missing required flat exports; aborting.");
        return false;
    }

    // The version string MUST match the SteamInput interface version that
    // BindingNudgeModule's flat wrappers were built against: steamclient returns
    // an object whose vtable matches the requested version, and the shipped DLL's
    // SteamAPI_ISteamInput_* wrappers call a slot baked for *their* version. A
    // mismatch points the wrapper at the wrong slot. Defaults match the bundled
    // mctde_input.dll; override both if you ship a different SDK build.
    char inputVer[32], clientVer[32];
    GetPrivateProfileStringA("Controller", "BindingNudgeInputVersion", "SteamInput002",
                             inputVer, sizeof(inputVer), g_iniPath);
    GetPrivateProfileStringA("Controller", "BindingNudgeClientVersion", "SteamClient020",
                             clientVer, sizeof(clientVer), g_iniPath);

    void* input = NULL;
    __try
    {
        if (findIface)
        {
            void* p = findIface(hUser, inputVer);
            if (LooksLikePointer((uintptr_t)p)) { input = p; WriteLogf("ControllerNudge: ISteamInput via FindOrCreateUserInterface(%s).", inputVer); }
        }
        if (!input && createIface && getInput)
        {
            void* client = createIface(clientVer);
            if (LooksLikePointer((uintptr_t)client))
            {
                void* p = getInput(client, hUser, hPipe, inputVer);
                if (LooksLikePointer((uintptr_t)p)) { input = p; WriteLogf("ControllerNudge: ISteamInput via %s/%s.", clientVer, inputVer); }
            }
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { WriteLogLine("ControllerNudge: interface resolution crashed."); return false; }

    if (!input)
    {
        WriteLogLine("ControllerNudge: could not resolve ISteamInput from steamclient; aborting.");
        return false;
    }

    int timeoutMs = GetPrivateProfileIntA("Controller", "BindingNudgeControllerTimeoutMs", 6000, g_iniPath);
    bool shown = false;
    __try
    {
        inputInit(input, false);

        uint64_t handles[MCTDE_STEAM_INPUT_MAX];
        int count = 0;
        for (int waited = 0; waited <= timeoutMs; waited += 250)
        {
            if (inputRunFrame) inputRunFrame(input, true);
            ZeroMemory(handles, sizeof(handles));
            count = inputGetControllers(input, handles);
            if (count > 0) break;
            Sleep(250);
        }

        if (count <= 0)
        {
            WriteLogLine("ControllerNudge: no controller connected; not nudging (keyboard/mouse user).");
            return false;   // leave the sentinel unwritten so we retry when a pad is plugged in
        }

        WriteLogf("ControllerNudge: %d controller(s) connected; opening binding panel for handle %08X%08X.",
                  count, (DWORD)(handles[0] >> 32), (DWORD)(handles[0] & 0xFFFFFFFF));
        shown = inputShowPanel(input, handles[0]);
        WriteLogf("ControllerNudge: ShowBindingPanel returned %s.", shown ? "true (overlay opened)" : "false (overlay disabled or unavailable)");
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { WriteLogLine("ControllerNudge: Init/poll/ShowBindingPanel crashed."); return false; }

    return shown;
}

// Once-per-install driver: gated by [Controller] BindingNudge, a marker file, and
// an actually-connected controller. Runs on its own thread so a slow Steam
// handshake never blocks overlay startup.
static DWORD WINAPI ControllerNudgeThread(LPVOID)
{
    if (GetPrivateProfileIntA("Controller", "BindingNudge", 1, g_iniPath) == 0)
    {
        WriteLogLine("ControllerNudge: disabled via [Controller] BindingNudge=0.");
        return 0;
    }

    // Marker file beside the INI so the nudge only fires until it succeeds once.
    char marker[MAX_PATH];
    lstrcpynA(marker, g_iniPath, MAX_PATH);
    char* slash = strrchr(marker, '\\');
    if (slash) slash[1] = '\0'; else marker[0] = '\0';
    lstrcatA(marker, "mctde-link.controller.done");

    bool force = GetPrivateProfileIntA("Controller", "BindingNudgeForce", 0, g_iniPath) != 0;
    if (!force && GetFileAttributesA(marker) != INVALID_FILE_ATTRIBUTES)
    {
        WriteLogLine("ControllerNudge: already done (marker present); skipping.");
        return 0;
    }

    // Let Steam's overlay and input subsystem settle before we ask for the panel.
    int waitMs = GetPrivateProfileIntA("Controller", "BindingNudgeWaitMs", 9000, g_iniPath);
    if (waitMs > 0) Sleep(waitMs);

    if (ShowSteamControllerBindingPanel())
    {
        HANDLE h = CreateFileA(marker, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h != INVALID_HANDLE_VALUE)
        {
            const char* note = "mctde-Link opened the Steam controller binding panel once.\r\n";
            DWORD wrote = 0;
            WriteFile(h, note, (DWORD)strlen(note), &wrote, NULL);
            CloseHandle(h);
        }
        WriteLogLine("ControllerNudge: binding panel shown; marker written.");
    }
    return 0;
}

static DWORD WINAPI DelayedStartThread(LPVOID)
{
    WriteLogLine("Delayed start thread started.");

    // --- Early overlay bring-up (no settle delay) -------------------------------
    // The controller-setup panel has to be on screen at the very first frame -- the
    // pre-title "OK" prompt -- because a player whose controller isn't configured yet
    // can't advance past it to reach the title screen where it used to appear. Overlay
    // rendering and the dismiss hotkey touch no game memory, so they run immediately.
    // Only the hook install + memory pollers below still wait for the game to settle.
    LoadConfig(true); // also enables the D3D overlay (D3DOverlay_SetEnabled)

    if (!g_rowsLockReady)
    {
        InitializeCriticalSection(&g_rowsLock);
        g_rowsLockReady = true;
    }

    g_running = true;

    HANDLE overlay = CreateThread(NULL, 0, OverlayThread, NULL, 0, NULL);
    if (overlay)
        CloseHandle(overlay);

    HANDLE hotkey = CreateThread(NULL, 0, HotkeyThread, NULL, 0, NULL);
    if (hotkey)
        CloseHandle(hotkey);

    // --- Let the game finish loading, then wire up the memory-facing systems ----
    WriteLogLine("Overlay up at startup; sleeping before hook install.");
    Sleep(8000);
    WriteLogLine("Delayed start awake. Installing hooks and starting pollers.");

    if (!g_identityLockReady)
    {
        InitializeCriticalSection(&g_identityLock);
        ZeroMemory(g_identityByPlayerNo, sizeof(g_identityByPlayerNo));
        g_identityLockReady = true;
    }

    if (!g_truePingLockReady)
    {
        InitializeCriticalSection(&g_truePingLock);
        g_truePingLockReady = true;
    }

    if (!g_packetRateLockReady)
    {
        InitializeCriticalSection(&g_packetRateLock);
        ZeroMemory(g_packetRatePeers, sizeof(g_packetRatePeers));
        g_packetRateLockReady = true;
    }

    InstallHooks();

    HANDLE poll = CreateThread(NULL, 0, PollThread, NULL, 0, NULL);
    if (poll)
        CloseHandle(poll);

    HANDLE hpPoll = CreateThread(NULL, 0, HpPollThread, NULL, 0, NULL);
    if (hpPoll)
        CloseHandle(hpPoll);

    HANDLE truePing = CreateThread(NULL, 0, TruePingThread, NULL, 0, NULL);
    if (truePing)
        CloseHandle(truePing);

    HANDLE watchdog = CreateThread(NULL, 0, WatchdogThread, NULL, 0, NULL);
    if (watchdog)
        CloseHandle(watchdog);

    StartWebSocketServer();

    HANDLE ctrlNudge = CreateThread(NULL, 0, ControllerNudgeThread, NULL, 0, NULL);
    if (ctrlNudge)
        CloseHandle(ctrlNudge);

    WriteLogLine("Delayed start finished.");
    return 0;
}

extern "C" __declspec(dllexport) void initialize_plugin()
{
    BuildPaths();
    LoadLoggingSetting();

    if (g_loggingEnabled)
        DeleteFileA(g_logPath);

    WriteLogLine("----------------------------------------");
    WriteLogLine("MCTDE NetOverlay v80 narrow centered gutter initialize_plugin called.");
    WriteLogf("EXE base=%08X", (DWORD)ExeBase());
    WriteLogf("INI path=%s", g_iniPath);

    HANDLE thread = CreateThread(NULL, 0, DelayedStartThread, NULL, 0, NULL);
    if (thread)
        CloseHandle(thread);
}

#ifdef MCTDE_LINK_SINGLE_DLL
extern "C" void McTDE_NetOverlay_OnProcessAttach(HMODULE hModule)
{
    g_hInstance = (HINSTANCE)hModule;
}

extern "C" void McTDE_NetOverlay_OnProcessDetach(int processTerminating)
{
    g_running = false;

    // Process termination (ExitProcess): every other thread is already dead, possibly killed
    // mid-allocation while owning the heap lock or a critical section. Any teardown below that
    // touches the heap, a lock, or the log can then deadlock inside ExitProcess and leave a
    // zombie DARKSOULS.exe holding the Steam session. The image dies with the process, so
    // there is nothing worth unpatching -- bail out and let the OS reclaim everything.
    if (processTerminating)
        return;

    // FreeLibrary while the process lives: our code caves are about to unmap, so the patches
    // MUST be reverted or the game jumps into freed memory.
    PhantomUnleashed_Restore(); // revert phantom-cap patches so a half-patched image never outlives us
    HideSoulCounter_Restore();  // revert the soul-counter patch so a half-patched image never outlives us
    DisableTruePingTimerPeriod();
    StopWebSocketServer();
    D3DOverlay_Shutdown();
}

// Lets the D3D overlay module route diagnostics into the same log file
// (only writes when [Settings] EnableLogging=1).
extern "C" void McTDE_NetOverlay_Log(const char* text)
{
    if (text)
        WriteLogLine(text);
}
#else
BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        g_hInstance = (HINSTANCE)hModule;
        DisableThreadLibraryCalls(hModule);
    }
    else if (reason == DLL_PROCESS_DETACH)
    {
        g_running = false;
        DisableTruePingTimerPeriod();
        StopWebSocketServer();
    }

    return TRUE;
}
#endif
