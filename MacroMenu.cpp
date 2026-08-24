// MacroMenu.cpp  — Invoker Macro System v2.0
// Complete rewrite: custom ImGui theme, orb visualizer, mana bar,
// animated spell display, tabbed macros, config persistence, stats panel.
// Right Shift — show/hide | All original functionality preserved + extended.

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <d3d11.h>
#include <tlhelp32.h>
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#ifdef _MSC_VER
#pragma comment(linker, "/SUBSYSTEM:WINDOWS")
#endif

#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"

#include <string>
#include <vector>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <array>
#include <unordered_map>
#include <cstdio>
#include <cmath>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <chrono>

extern LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

#ifndef LLKHF_INJECTED
#define LLKHF_INJECTED 0x10
#endif

// =============================================================================
//  CONSTANTS & COLOR PALETTE — Invoker theme
// =============================================================================

// Orb colors
static const ImVec4 kQuasColor = ImVec4(0.30f, 0.60f, 1.00f, 1.0f); // cold blue
static const ImVec4 kWexColor = ImVec4(0.55f, 0.20f, 0.90f, 1.0f); // electric purple
static const ImVec4 kExortColor = ImVec4(1.00f, 0.45f, 0.10f, 1.0f); // fire orange
static const ImVec4 kNoneColor = ImVec4(0.18f, 0.18f, 0.20f, 1.0f); // empty

// UI accent
static const ImVec4 kAccent = ImVec4(0.72f, 0.50f, 0.12f, 1.0f); // gold
static const ImVec4 kAccentDim = ImVec4(0.40f, 0.28f, 0.07f, 1.0f);
static const ImVec4 kBg = ImVec4(0.06f, 0.06f, 0.07f, 1.0f);
static const ImVec4 kBgPanel = ImVec4(0.10f, 0.10f, 0.12f, 1.0f);
static const ImVec4 kBgHover = ImVec4(0.16f, 0.16f, 0.18f, 1.0f);
static const ImVec4 kSeparator = ImVec4(0.22f, 0.22f, 0.25f, 1.0f);
static const ImVec4 kTextDim = ImVec4(0.50f, 0.50f, 0.55f, 1.0f);
static const ImVec4 kTextBright = ImVec4(0.92f, 0.88f, 0.75f, 1.0f);

// =============================================================================
//  STRUCTURES
// =============================================================================

struct Macro
{
    std::string label;
    std::string sequence;
    std::vector<BYTE> keys;
    int bind = 0;
    bool binding = false;
    int minLevel = 1;
    int maxLevel = 30;
    bool favorite = false;
    int execCount = 0;  // runtime stat
};

enum class SpellId : int
{
    None = 0,
    ColdSnap, GhostWalk, IceWall,
    EMP, Tornado, Alacrity,
    SunStrike, ForgeSpirit, ChaosMeteor,
    DeafeningBlast, IceBlast, InvokedSpell,
    COUNT
};

static const char* SpellNames[] = {
    "None",
    "Cold Snap","Ghost Walk","Ice Wall",
    "EMP","Tornado","Alacrity",
    "Sun Strike","Forge Spirit","Chaos Meteor",
    "Deafening Blast","Ice Blast","???"
};

// Settings persisted to disk
struct Config
{
    int heroLevel = 25;
    int quasLevel = 7;
    int wexLevel = 7;
    int exortLevel = 7;
    int stopBind = 0;
    bool showFavorites = false;
    bool compactMode = false;
    float uiScale = 1.0f;
    float macroDelay = 25.0f; // ms per key
    bool alwaysOnTop = true;
    int themeIndex = 0;     // 0=Invoker Dark, 1=Compact Gray, 2=Neon
};
static Config g_Cfg;
static const char* kConfigPath = "invoker_macros.cfg";

// =============================================================================
//  D3D11 GLOBALS
// =============================================================================

static ID3D11Device* g_pd3dDevice = nullptr;
static ID3D11DeviceContext* g_pd3dDeviceContext = nullptr;
static IDXGISwapChain* g_pSwapChain = nullptr;
static ID3D11RenderTargetView* g_mainRenderTargetView = nullptr;

// =============================================================================
//  WINDOW / MENU STATE
// =============================================================================

static std::atomic<bool> g_ToggleRequested{ false };
static bool g_MenuCollapsed = false;
static bool g_Dragging = false;
static POINT g_DragLast{};
static int g_TargetW = 360;
static int g_TargetH = 640;
static constexpr int kMenuWidth = 360;
static constexpr int kCollapsedHeight = 28;

// Tab index
static int g_ActiveTab = 0; // 0=Procast, 1=Combos, 2=Favorites, 3=Settings

// Animated elements
static float g_AnimTime = 0.0f;
static float g_LastRender = 0.0f;
static SpellId g_CurrentSpell1 = SpellId::None;
static SpellId g_CurrentSpell2 = SpellId::None;
static float g_SpellFlashTimer = 0.0f;

// =============================================================================
//  KEYBOARD HOOK
// =============================================================================

static HHOOK g_KeyboardHook = nullptr;
static bool  g_PhysicalDown[256] = {};
static bool  g_SuppressUp[256] = {};

// =============================================================================
//  MACROS
// =============================================================================

static std::vector<Macro> g_Procast;
static std::vector<Macro> g_Combos;
static Macro* g_BindingMacro = nullptr;
static bool   g_BindingStop = false;
static std::atomic<int> g_StopBind{ 0 };

// =============================================================================
//  MACRO EXECUTION QUEUE
// =============================================================================

struct QueuedMacro
{
    std::vector<BYTE>   keys;
    unsigned long long  generation = 0;
    float               delayMs = 25.0f;
};

static std::queue<QueuedMacro>        g_MacroQueue;
static std::mutex                     g_MacroMutex;
static std::condition_variable        g_MacroCv;
static bool                           g_StopMacroThread = false;
static std::thread                    g_MacroThread;
static std::atomic<unsigned long long> g_CancelGeneration{ 0 };
static std::atomic<bool>              g_MacroRunning{ false };

static const ULONG_PTR MACRO_INPUT_EXTRA_INFO = (ULONG_PTR)0xC0DE4D41ULL;

// =============================================================================
//  MEMORY READER — Dota 2 HP + Mana
// =============================================================================

static constexpr uintptr_t OFF_HP = 0x2D0;
static constexpr uintptr_t OFF_MAX_HP = 0x2D4;
static constexpr uintptr_t OFF_MANA = 0x2D8; // estimated — adjust in CE
static constexpr uintptr_t OFF_MAX_MANA = 0x2DC;

static const std::vector<uintptr_t> CHAIN_OFFSETS = { 0x0 };
static constexpr uintptr_t CHAIN_BASE = 0x05A73D88;

static HANDLE    g_DotaProcess = nullptr;
static uintptr_t g_ClientBase = 0;
static uintptr_t g_HeroObjAddr = 0;
static int       g_HeroHP = 0;
static int       g_HeroMaxHP = 0;
static int       g_HeroMana = 0;
static int       g_HeroMaxMana = 0;
static bool      g_MemReadOk = false;

static std::thread       g_MemThread;
static std::atomic<bool> g_MemThreadStop{ false };

// =============================================================================
//  CONFIG I/O
// =============================================================================

static void SaveConfig()
{
    std::ofstream f(kConfigPath);
    if (!f) return;
    f << "heroLevel=" << g_Cfg.heroLevel << "\n";
    f << "quasLevel=" << g_Cfg.quasLevel << "\n";
    f << "wexLevel=" << g_Cfg.wexLevel << "\n";
    f << "exortLevel=" << g_Cfg.exortLevel << "\n";
    f << "stopBind=" << g_StopBind.load() << "\n";
    f << "showFavs=" << (int)g_Cfg.showFavorites << "\n";
    f << "compact=" << (int)g_Cfg.compactMode << "\n";
    f << "uiScale=" << g_Cfg.uiScale << "\n";
    f << "macroDelay=" << g_Cfg.macroDelay << "\n";
    f << "alwaysOnTop=" << (int)g_Cfg.alwaysOnTop << "\n";
    f << "theme=" << g_Cfg.themeIndex << "\n";

    // Persist macro binds
    auto saveVec = [&](const std::vector<Macro>& v, const char* prefix) {
        for (size_t i = 0; i < v.size(); ++i)
            f << prefix << i << "=" << v[i].bind
            << " fav=" << (int)v[i].favorite << "\n";
        };
    saveVec(g_Procast, "pc");
    saveVec(g_Combos, "cb");
}

static void LoadConfig()
{
    std::ifstream f(kConfigPath);
    if (!f) return;
    std::string line;
    while (std::getline(f, line)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        std::string val = line.substr(eq + 1);
        auto iv = [&] { return std::stoi(val); };
        auto fv = [&] { return std::stof(val); };

        if (key == "heroLevel")   g_Cfg.heroLevel = iv();
        else if (key == "quasLevel")  g_Cfg.quasLevel = iv();
        else if (key == "wexLevel")   g_Cfg.wexLevel = iv();
        else if (key == "exortLevel") g_Cfg.exortLevel = iv();
        else if (key == "stopBind")   g_StopBind.store(iv());
        else if (key == "showFavs")   g_Cfg.showFavorites = (bool)iv();
        else if (key == "compact")    g_Cfg.compactMode = (bool)iv();
        else if (key == "uiScale")    g_Cfg.uiScale = fv();
        else if (key == "macroDelay") g_Cfg.macroDelay = fv();
        else if (key == "alwaysOnTop")g_Cfg.alwaysOnTop = (bool)iv();
        else if (key == "theme")      g_Cfg.themeIndex = iv();
        else {
            // Parse bind/fav lines: "pc0=12 fav=1"
            auto parseMacroLine = [&](std::vector<Macro>& v, const char* pfx) {
                size_t pfxLen = strlen(pfx);
                if (key.size() > pfxLen && key.substr(0, pfxLen) == pfx) {
                    size_t idx = (size_t)std::stoi(key.substr(pfxLen));
                    if (idx < v.size()) {
                        // parse "bind fav=x"
                        std::istringstream ss(val);
                        int bind = 0; ss >> bind; v[idx].bind = bind;
                        std::string token;
                        while (ss >> token) {
                            if (token.rfind("fav=", 0) == 0)
                                v[idx].favorite = (bool)std::stoi(token.substr(4));
                        }
                    }
                }
                };
            parseMacroLine(g_Procast, "pc");
            parseMacroLine(g_Combos, "cb");
        }
    }
}

// =============================================================================
//  MEMORY HELPERS
// =============================================================================

static DWORD FindProcessByName(const wchar_t* name)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe = {}; pe.dwSize = sizeof(pe);
    DWORD pid = 0;
    if (Process32FirstW(snap, &pe)) {
        do { if (_wcsicmp(pe.szExeFile, name) == 0) { pid = pe.th32ProcessID; break; } } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return pid;
}

static uintptr_t GetModuleBase(DWORD pid, const wchar_t* modName)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    MODULEENTRY32W me = {}; me.dwSize = sizeof(me);
    uintptr_t base = 0;
    if (Module32FirstW(snap, &me)) {
        do { if (_wcsicmp(me.szModule, modName) == 0) { base = (uintptr_t)me.modBaseAddr; break; } } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    return base;
}

template<typename T>
static bool RPM(HANDLE proc, uintptr_t addr, T& out)
{
    SIZE_T read = 0;
    return ReadProcessMemory(proc, (LPCVOID)addr, &out, sizeof(T), &read) && read == sizeof(T);
}

static bool ResolvePointerChain(HANDLE proc, uintptr_t base,
    const std::vector<uintptr_t>& offsets, uintptr_t& result)
{
    uintptr_t cur = base;
    for (size_t i = 0; i + 1 < offsets.size(); ++i) {
        uintptr_t ptr = 0;
        if (!RPM(proc, cur + offsets[i], ptr) || ptr == 0) return false;
        cur = ptr;
    }
    result = cur + offsets.back();
    return true;
}

static bool IsValidHeroObject(HANDLE proc, uintptr_t addr)
{
    int hp = 0, maxHp = 0;
    if (!RPM(proc, addr + OFF_HP, hp))    return false;
    if (!RPM(proc, addr + OFF_MAX_HP, maxHp)) return false;
    return (maxHp >= 100 && maxHp <= 10000) && (hp >= 0 && hp <= maxHp);
}

static uintptr_t ScanForHeroObject(HANDLE proc, int knownHp = 0)
{
    SYSTEM_INFO si = {}; GetSystemInfo(&si);
    uintptr_t addr = (uintptr_t)si.lpMinimumApplicationAddress;
    const uintptr_t end = (uintptr_t)si.lpMaximumApplicationAddress;
    while (addr < end) {
        MEMORY_BASIC_INFORMATION mbi = {};
        if (!VirtualQueryEx(proc, (LPCVOID)addr, &mbi, sizeof(mbi))) { addr += 0x1000; continue; }
        if (mbi.State == MEM_COMMIT
            && (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE))
            && !(mbi.Protect & PAGE_GUARD) && mbi.RegionSize >= 0x400)
        {
            constexpr SIZE_T CHUNK = 0x10000;
            std::vector<BYTE> buf;
            SIZE_T offset = 0;
            while (offset < mbi.RegionSize) {
                SIZE_T toRead = std::min(CHUNK, mbi.RegionSize - offset);
                buf.resize(toRead);
                SIZE_T bytesRead = 0;
                uintptr_t chunkAddr = addr + offset;
                if (ReadProcessMemory(proc, (LPCVOID)chunkAddr, buf.data(), toRead, &bytesRead)
                    && bytesRead > OFF_MAX_HP + 4) {
                    for (SIZE_T i = 0;i + OFF_MAX_HP + 4 <= bytesRead;i += 8) {
                        int hp = 0, maxHp = 0;
                        memcpy(&hp, buf.data() + i + OFF_HP, 4);
                        memcpy(&maxHp, buf.data() + i + OFF_MAX_HP, 4);
                        if (maxHp >= 100 && maxHp <= 10000 && hp >= 0 && hp <= maxHp) {
                            if (knownHp == 0 || hp == knownHp) {
                                if (IsValidHeroObject(proc, chunkAddr + i))
                                    return chunkAddr + i;
                            }
                        }
                    }
                }
                offset += toRead;
            }
        }
        addr += mbi.RegionSize;
    }
    return 0;
}

static bool IsDotaAlive()
{
    if (!g_DotaProcess) return false;
    DWORD code = 0;
    return GetExitCodeProcess(g_DotaProcess, &code) && code == STILL_ACTIVE;
}

static void MemReaderWorker()
{
    while (!g_MemThreadStop.load())
    {
        if (!g_DotaProcess || !IsDotaAlive()) {
            if (g_DotaProcess) { CloseHandle(g_DotaProcess); g_DotaProcess = nullptr; }
            g_ClientBase = 0; g_HeroObjAddr = 0; g_MemReadOk = false;
            DWORD pid = FindProcessByName(L"dota2.exe");
            if (!pid) { Sleep(3000); continue; }
            g_DotaProcess = OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, FALSE, pid);
            if (!g_DotaProcess) { Sleep(3000); continue; }
            if (!CHAIN_OFFSETS.empty()) g_ClientBase = GetModuleBase(pid, L"client.dll");
        }

        bool heroAddrValid = false;
        if (g_HeroObjAddr != 0) {
            heroAddrValid = IsValidHeroObject(g_DotaProcess, g_HeroObjAddr);
            if (!heroAddrValid) g_HeroObjAddr = 0;
        }
        if (!heroAddrValid && !CHAIN_OFFSETS.empty() && g_ClientBase != 0) {
            uintptr_t heroAddr = 0;
            std::vector<uintptr_t> chain = CHAIN_OFFSETS;
            chain.insert(chain.begin(), CHAIN_BASE);
            if (ResolvePointerChain(g_DotaProcess, g_ClientBase, chain, heroAddr))
                if (IsValidHeroObject(g_DotaProcess, heroAddr))
                {
                    g_HeroObjAddr = heroAddr; heroAddrValid = true;
                }
        }
        if (!heroAddrValid) {
            uintptr_t found = ScanForHeroObject(g_DotaProcess, g_HeroHP > 0 ? g_HeroHP : 0);
            if (found) { g_HeroObjAddr = found; heroAddrValid = true; }
        }
        if (heroAddrValid) {
            int hp = 0, maxHp = 0, mana = 0, maxMana = 0;
            bool ok = RPM(g_DotaProcess, g_HeroObjAddr + OFF_HP, hp)
                && RPM(g_DotaProcess, g_HeroObjAddr + OFF_MAX_HP, maxHp);
            RPM(g_DotaProcess, g_HeroObjAddr + OFF_MANA, mana);
            RPM(g_DotaProcess, g_HeroObjAddr + OFF_MAX_MANA, maxMana);
            if (ok && maxHp > 0 && hp >= 0 && hp <= maxHp) {
                g_HeroHP = hp; g_HeroMaxHP = maxHp;
                if (maxMana > 0 && mana >= 0 && mana <= maxMana) { g_HeroMana = mana; g_HeroMaxMana = maxMana; }
                g_MemReadOk = true;
            }
            else { g_HeroObjAddr = 0; g_MemReadOk = false; }
            Sleep(150);
        }
        else { g_MemReadOk = false; Sleep(1000); }
    }
    if (g_DotaProcess) { CloseHandle(g_DotaProcess); g_DotaProcess = nullptr; }
}

static void StartMemReader() { g_MemThread = std::thread(MemReaderWorker); }
static void StopMemReader()
{
    g_MemThreadStop.store(true);
    if (g_MemThread.joinable()) g_MemThread.join();
}

// =============================================================================
//  KEY UTILITIES
// =============================================================================

static bool IsExtendedKey(int vk)
{
    switch (vk) {
    case VK_RMENU:case VK_RCONTROL:case VK_INSERT:case VK_DELETE:
    case VK_HOME:case VK_END:case VK_PRIOR:case VK_NEXT:
    case VK_LEFT:case VK_RIGHT:case VK_UP:case VK_DOWN:
    case VK_NUMLOCK:case VK_DIVIDE:case VK_LWIN:case VK_RWIN:
    case VK_APPS:case VK_VOLUME_MUTE:case VK_VOLUME_DOWN:case VK_VOLUME_UP:
        return true;
    }
    return false;
}

static std::string Utf16ToUtf8(const WCHAR* s)
{
    if (!s || !*s) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), len, nullptr, nullptr);
    out.pop_back();
    return out;
}

static std::string GetKeyName(int vk)
{
    if (vk == 0) return "None";
    switch (vk) {
    case VK_LBUTTON: return "LMouse"; case VK_RBUTTON: return "RMouse";
    case VK_MBUTTON: return "MMouse"; case VK_XBUTTON1:return "X1";
    case VK_XBUTTON2:return "X2";     case VK_LSHIFT:  return "LShift";
    case VK_RSHIFT:  return "RShift"; case VK_LCONTROL:return "LCtrl";
    case VK_RCONTROL:return "RCtrl";  case VK_LMENU:   return "LAlt";
    case VK_RMENU:   return "RAlt";   case VK_LWIN:    return "LWin";
    case VK_RWIN:    return "RWin";   case VK_APPS:    return "Menu";
    case VK_SPACE:   return "Space";  case VK_ESCAPE:  return "Esc";
    case VK_TAB:     return "Tab";    case VK_CAPITAL: return "Caps";
    case VK_BACK:    return "Back";   case VK_RETURN:  return "Enter";
    case VK_INSERT:  return "Ins";    case VK_DELETE:  return "Del";
    case VK_HOME:    return "Home";   case VK_END:     return "End";
    case VK_PRIOR:   return "PgUp";   case VK_NEXT:    return "PgDn";
    case VK_LEFT:    return "Left";   case VK_RIGHT:   return "Right";
    case VK_UP:      return "Up";     case VK_DOWN:    return "Down";
    case VK_NUMLOCK: return "NumLock";case VK_DIVIDE:  return "Num/";
    case VK_MULTIPLY:return "Num*";   case VK_ADD:     return "Num+";
    case VK_SUBTRACT:return "Num-";   case VK_DECIMAL: return "Num.";
    case VK_OEM_1:   return ";";      case VK_OEM_PLUS:return "=";
    case VK_OEM_COMMA:return ",";     case VK_OEM_MINUS:return "-";
    case VK_OEM_PERIOD:return ".";    case VK_OEM_2:   return "/";
    case VK_OEM_3:   return "`";      case VK_OEM_4:   return "[";
    case VK_OEM_5:   return "\\";     case VK_OEM_6:   return "]";
    case VK_OEM_7:   return "'";
    }
    if (vk >= 'A' && vk <= 'Z') return std::string(1, (char)vk);
    if (vk >= '0' && vk <= '9') return std::string(1, (char)vk);
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9)
        return "Num" + std::to_string(vk - VK_NUMPAD0);
    if (vk >= VK_F1 && vk <= VK_F24)
        return "F" + std::to_string(vk - VK_F1 + 1);
    UINT scan = MapVirtualKeyW((UINT)vk, MAPVK_VK_TO_VSC);
    if (scan) {
        LONG lp = (LONG)(scan << 16);
        if (IsExtendedKey(vk)) lp |= (1L << 24);
        WCHAR buf[64] = {};
        if (GetKeyNameTextW(lp, buf, 64) > 0) return Utf16ToUtf8(buf);
    }
    char buf[32]; sprintf_s(buf, sizeof(buf), "VK 0x%02X", (unsigned)(vk & 0xFF));
    return buf;
}

static std::vector<BYTE> ParseKeys(const char* s)
{
    std::vector<BYTE> v;
    if (!s) return v;
    for (; *s; ++s) {
        char c = *s;
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        switch (c) {
        case 'Q': v.push_back((BYTE)'Q'); break;
        case 'W': v.push_back((BYTE)'W'); break;
        case 'E': v.push_back((BYTE)'E'); break;
        case 'R': v.push_back((BYTE)'R'); break;
        case 'D': v.push_back((BYTE)'D'); break;
        case 'F': v.push_back((BYTE)'F'); break;
        case 'Z': v.push_back((BYTE)'Z'); break;
        case 'X': v.push_back((BYTE)'X'); break;
        case 'P': v.push_back(0xFF); break; // 500ms
        case 'O': v.push_back(0xFE); break; // 100ms
        case 'I': v.push_back(0xFD); break; //  50ms
        }
    }
    return v;
}

static Macro MakeMacro(const char* label, const char* seq, int minLv = 1, int maxLv = 30)
{
    Macro m;
    m.label = label ? label : ""; m.sequence = seq ? seq : "";
    m.keys = ParseKeys(seq); m.minLevel = minLv; m.maxLevel = maxLv;
    return m;
}

// =============================================================================
//  SPELL DETECTION — Derive current spell from orb combo
// =============================================================================

static SpellId DetectSpell(int q, int w, int e)
{
    // Sum of levels in each: dominant orb wins ties
    // Classic table: qqq=coldsnap, www=emp, eee=sunstrike, etc.
    if (q >= w && q >= e && q > 0 && w == 0 && e == 0) return SpellId::ColdSnap;
    if (w >= q && w >= e && w > 0 && q == 0 && e == 0) return SpellId::EMP;
    if (e >= q && e >= w && e > 0 && q == 0 && w == 0) return SpellId::SunStrike;
    if (q > 0 && w > 0 && e == 0) return q >= w ? SpellId::Tornado : SpellId::GhostWalk;
    if (q > 0 && e > 0 && w == 0) return q >= e ? SpellId::IceWall : SpellId::ForgeSpirit;
    if (w > 0 && e > 0 && q == 0) return w >= e ? SpellId::Alacrity : SpellId::ChaosMeteor;
    if (q > 0 && w > 0 && e > 0)  return SpellId::DeafeningBlast; // balanced = deafening blast
    return SpellId::None;
}

// =============================================================================
//  MACRO INIT
// =============================================================================

static void InitMacros()
{
    g_Procast.reserve(12);
    g_Combos.reserve(24);

    g_Procast.push_back(MakeMacro("Procast 1  [Torn+Met]",
        "W W Q R D P P P E E W R D Q W E R D E E E R D Q Q E R D Q Q Q R D W W W R D Z X E E W R D Q W E R D E E E R D"));
    g_Procast.push_back(MakeMacro("Procast 2",
        "W W Q R D P P P P P W W W R D E E W R D Q W E R D Z W W W R D E E W R D Q W E R D"));
    g_Procast.push_back(MakeMacro("Procast 3  [SS+Met]",
        "W W Q R D P P P P P E E E R D E E W R D Q W E R D Z E E E R D E E W R D Q W E R D"));
    g_Procast.push_back(MakeMacro("Procast 4  [Mass Fight]",
        "W W Q R D W W W R D P P P P P E E W R D Q W E R D Z W W W R D E E W R D Q W E R D"));
    g_Procast.push_back(MakeMacro("Procast 5  [Solo Kill]",
        "W W Q R D P P P P P E E E R D E E W R D Q W E R D Q Q Q R D"));
    g_Procast.push_back(MakeMacro("Procast 6  [Teamfight]",
        "W W Q R D W W W R D P P P P P E E W R D Q W E R D Z W W W R D E E W R D Q W E R D"));
    g_Procast.push_back(MakeMacro("Best 1",
        "W W Q R D P P P P P E E W R D P P W W W R D Q W E R D"));
    g_Procast.push_back(MakeMacro("Tornado", "W W Q R D"));
    g_Procast.push_back(MakeMacro("EMP", "W W W R D"));
    g_Procast.push_back(MakeMacro("Cold Snap", "Q Q Q R D"));
    g_Procast.push_back(MakeMacro("Sun Strike", "E E E R D"));
    g_Procast.push_back(MakeMacro("Meteor", "E E W R D"));

    g_Combos.push_back(MakeMacro("Torn+Met+Harass", "W W Q R D P P P E E W R D P P P Q Q Q R D", 1, 6));
    g_Combos.push_back(MakeMacro("Torn+Met+Invis", "W W Q R D P P P E E W R D P P P Q Q W R D", 1, 6));
    g_Combos.push_back(MakeMacro("Torn+Met+EMP+CS", "W W Q R D P P P E E W R D P P P W W W R D P P P Q Q Q R D", 4, 6));
    g_Combos.push_back(MakeMacro("Torn+Met+Wall+CS", "W W Q R D P P P E E W R D P P P Q Q E R D P P P Q Q Q R D", 7, 9));
    g_Combos.push_back(MakeMacro("Torn+Met+EMP", "W W Q R D P P P E E W R D P P P W W W R D", 7, 9));
    g_Combos.push_back(MakeMacro("Torn+Met+CS (1.5s)", "W W Q R D P P P E E W R D P P O Q Q Q R D", 7, 9));
    g_Combos.push_back(MakeMacro("Torn+Met+CS (1.4s)", "W W Q R D P P O O O O E E W R D P P Q Q Q R D", 10, 12));
    g_Combos.push_back(MakeMacro("Torn+Met+SS+CS (1.7s)", "W W Q R D P P P E E W R D P P P E E E R D P P P O O Q Q Q R D", 10, 12));
    g_Combos.push_back(MakeMacro("EMP+Torn+Met", "W W W R D P P P P P P P W W Q R D P P O O O O E E W R D", 10, 12));
    g_Combos.push_back(MakeMacro("Torn+Met+DB+CS", "W W Q R D P P P E E W R D P O O Q W E R D Q Q Q R D", 13, 16));
    g_Combos.push_back(MakeMacro("EMP+Torn+Met (13-16)", "W W W R D P P P P P P W W Q R D P P P E E W R D", 13, 16));
    g_Combos.push_back(MakeMacro("SS+Torn+Met", "E E E R D W W Q R D P P P E E W R D", 13, 16));
    g_Combos.push_back(MakeMacro("Torn+Met+DB+CS (17-19)", "W W Q R D P P P E E W R D P I Q W E R D Q Q Q R D", 17, 19));
    g_Combos.push_back(MakeMacro("EMP+Torn+Met+DB", "W W W R D P P P P P O O O W W Q R D P P P E E W R D P I Q W E R D", 17, 19));
    g_Combos.push_back(MakeMacro("Full Procast", "W W Q R D P P P O O E E W R D O O O O I Q W E R D Q Q Q R D", 20, 30));
    g_Combos.push_back(MakeMacro("EMP+Full", "W W W R D P P P P P W W Q R D P P P O O E E W R D O O O O I Q W E R D Q Q Q R D", 20, 30));
    g_Combos.push_back(MakeMacro("Full+Refresh", "W W Q R D P P P O O E E W R D O O O O I Q W E R D Q Q Q R D Z W W Q R D P P P O O E E W R D O O O O I Q Q Q R D", 20, 30));
}

// =============================================================================
//  MACRO EXECUTION
// =============================================================================

static void CancelMacroExecution()
{
    g_CancelGeneration.fetch_add(1);
    {
        std::lock_guard<std::mutex> lk(g_MacroMutex);
        std::queue<QueuedMacro> empty; g_MacroQueue.swap(empty);
    }
    g_MacroCv.notify_all();
    g_MacroRunning.store(false);
}

static bool IsStopKeyDown()
{
    int sk = g_StopBind.load();
    return sk != 0 && (GetAsyncKeyState(sk) & 0x8000) != 0;
}

static void SendSequence(const std::vector<BYTE>& keys, unsigned long long gen, float delayMs)
{
    int delay = (int)delayMs;
    for (BYTE vk : keys) {
        if (gen != g_CancelGeneration.load()) return;
        if (IsStopKeyDown()) { CancelMacroExecution(); return; }
        if (vk == 0xFF) { for (int i = 0;i < 10;++i) { if (IsStopKeyDown() || gen != g_CancelGeneration.load())return;Sleep(50); }continue; }
        if (vk == 0xFE) { for (int i = 0;i < 2; ++i) { if (IsStopKeyDown() || gen != g_CancelGeneration.load())return;Sleep(50); }continue; }
        if (vk == 0xFD) { if (IsStopKeyDown() || gen != g_CancelGeneration.load())return; Sleep(50); continue; }
        INPUT input = {};
        input.type = INPUT_KEYBOARD;
        input.ki.wVk = vk;
        input.ki.wScan = (WORD)MapVirtualKeyW((UINT)vk, MAPVK_VK_TO_VSC);
        input.ki.dwExtraInfo = MACRO_INPUT_EXTRA_INFO;
        if (IsExtendedKey((int)vk)) input.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
        SendInput(1, &input, sizeof(INPUT)); Sleep(delay);
        input.ki.dwFlags |= KEYEVENTF_KEYUP;
        SendInput(1, &input, sizeof(INPUT)); Sleep(delay);
    }
}

static void MacroWorker()
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    while (true) {
        QueuedMacro macro;
        {
            std::unique_lock<std::mutex> lk(g_MacroMutex);
            g_MacroCv.wait(lk, [] {return g_StopMacroThread || !g_MacroQueue.empty();});
            if (g_StopMacroThread && g_MacroQueue.empty()) break;
            macro = std::move(g_MacroQueue.front()); g_MacroQueue.pop();
        }
        g_MacroRunning.store(true);
        SendSequence(macro.keys, macro.generation, macro.delayMs);
        g_MacroRunning.store(false);
    }
}

static void StartMacroThread() { g_MacroThread = std::thread(MacroWorker); }
static void StopMacroThread()
{
    g_CancelGeneration.fetch_add(1);
    {
        std::lock_guard<std::mutex> lk(g_MacroMutex);
        g_StopMacroThread = true;
        std::queue<QueuedMacro> empty; g_MacroQueue.swap(empty);
    }
    g_MacroCv.notify_all();
    if (g_MacroThread.joinable()) g_MacroThread.join();
}

static void QueueMacro(const Macro& m)
{
    {
        std::lock_guard<std::mutex> lk(g_MacroMutex);
        if (!g_StopMacroThread)
            g_MacroQueue.push({ m.keys,g_CancelGeneration.load(),g_Cfg.macroDelay });
    }
    g_MacroCv.notify_one();
}

// =============================================================================
//  BINDING HELPERS
// =============================================================================

static void ClearDuplicateBinds(int vk, Macro* except)
{
    if (!vk) return;
    if (g_StopBind.load() == vk) g_StopBind.store(0);
    for (auto& m : g_Procast) if (&m != except && m.bind == vk) m.bind = 0;
    for (auto& m : g_Combos)  if (&m != except && m.bind == vk) m.bind = 0;
}

static Macro* FindBoundMacro(int vk)
{
    if (!vk) return nullptr;
    for (auto& m : g_Procast) if (m.bind == vk) return &m;
    for (auto& m : g_Combos)  if (m.bind == vk) return &m;
    return nullptr;
}

static void CancelBinding()
{
    if (g_BindingMacro) g_BindingMacro->binding = false;
    g_BindingMacro = nullptr; g_BindingStop = false;
}

static bool ShouldSuppressKey(int vk)
{
    if (vk == VK_RSHIFT) return true;
    if (g_BindingMacro || g_BindingStop) return true;
    return vk == g_StopBind.load() || FindBoundMacro(vk) != nullptr;
}

// =============================================================================
//  LOW LEVEL KEYBOARD HOOK
// =============================================================================

static LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam)
{
    if (nCode == HC_ACTION) {
        KBDLLHOOKSTRUCT* p = (KBDLLHOOKSTRUCT*)lParam;
        int vk = (int)p->vkCode;
        if (vk > 0 && vk < 256) {
            if (p->dwExtraInfo == MACRO_INPUT_EXTRA_INFO)
                return CallNextHookEx(g_KeyboardHook, nCode, wParam, lParam);
            if (p->flags & LLKHF_INJECTED)
                return CallNextHookEx(g_KeyboardHook, nCode, wParam, lParam);
            bool keyUp = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
            if (keyUp) {
                bool sup = g_SuppressUp[vk];
                g_SuppressUp[vk] = false; g_PhysicalDown[vk] = false;
                if (sup) return 1;
                return CallNextHookEx(g_KeyboardHook, nCode, wParam, lParam);
            }
            if (g_PhysicalDown[vk]) {
                if (ShouldSuppressKey(vk)) { g_SuppressUp[vk] = true; return 1; }
                return CallNextHookEx(g_KeyboardHook, nCode, wParam, lParam);
            }
            g_PhysicalDown[vk] = true;
            bool suppress = false;
            if (vk == VK_RSHIFT) { g_ToggleRequested.store(true); CancelBinding(); suppress = true; }
            else if (g_BindingStop) {
                if (vk == VK_ESCAPE) g_BindingStop = false;
                else { ClearDuplicateBinds(vk, nullptr); g_StopBind.store(vk); g_BindingStop = false; }
                suppress = true;
            }
            else if (g_BindingMacro) {
                if (vk == VK_ESCAPE) { g_BindingMacro->binding = false; g_BindingMacro = nullptr; }
                else { ClearDuplicateBinds(vk, g_BindingMacro); g_BindingMacro->bind = vk; g_BindingMacro->binding = false; g_BindingMacro = nullptr; }
                suppress = true;
            }
            else if (vk == g_StopBind.load()) { CancelMacroExecution(); suppress = true; }
            else { Macro* m = FindBoundMacro(vk); if (m) { CancelMacroExecution();QueueMacro(*m);m->execCount++;suppress = true; } }
            if (suppress) { g_SuppressUp[vk] = true; return 1; }
        }
    }
    return CallNextHookEx(g_KeyboardHook, nCode, wParam, lParam);
}

// =============================================================================
//  D3D11 SETUP
// =============================================================================

static void CreateRenderTarget()
{
    ID3D11Texture2D* pBB = nullptr;
    g_pSwapChain->GetBuffer(0, IID_PPV_ARGS(&pBB));
    if (pBB) { g_pd3dDevice->CreateRenderTargetView(pBB, nullptr, &g_mainRenderTargetView); pBB->Release(); }
}
static void CleanupRenderTarget()
{
    if (g_mainRenderTargetView) { g_mainRenderTargetView->Release(); g_mainRenderTargetView = nullptr; }
}
static bool CreateDeviceD3D(HWND hwnd)
{
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2; sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60; sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd; sd.SampleDesc.Count = 1; sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    D3D_FEATURE_LEVEL fl; const D3D_FEATURE_LEVEL fla[] = { D3D_FEATURE_LEVEL_11_0,D3D_FEATURE_LEVEL_10_0 };
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, fla, 2, D3D11_SDK_VERSION, &sd, &g_pSwapChain, &g_pd3dDevice, &fl, &g_pd3dDeviceContext);
    if (hr != S_OK) {
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, fla, 2, D3D11_SDK_VERSION, &sd, &g_pSwapChain, &g_pd3dDevice, &fl, &g_pd3dDeviceContext);
        if (hr != S_OK) return false;
    }
    CreateRenderTarget(); return true;
}
static void CleanupDeviceD3D()
{
    CleanupRenderTarget();
    if (g_pSwapChain) { g_pSwapChain->Release();        g_pSwapChain = nullptr; }
    if (g_pd3dDeviceContext) { g_pd3dDeviceContext->Release(); g_pd3dDeviceContext = nullptr; }
    if (g_pd3dDevice) { g_pd3dDevice->Release();        g_pd3dDevice = nullptr; }
}

// =============================================================================
//  IMGUI THEME APPLICATION
// =============================================================================

static void ApplyInvokerTheme(int idx)
{
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowPadding = ImVec2(6, 5);
    s.WindowRounding = 4.0f;
    s.WindowBorderSize = 1.0f;
    s.FramePadding = ImVec2(5, 3);
    s.FrameRounding = 4.0f;
    s.FrameBorderSize = 0.0f;
    s.ItemSpacing = ImVec2(5, 3);
    s.ItemInnerSpacing = ImVec2(4, 3);
    s.CellPadding = ImVec2(3, 2);
    s.ScrollbarSize = 9.0f;
    s.ScrollbarRounding = 3.0f;
    s.GrabMinSize = 8.0f;
    s.GrabRounding = 3.0f;
    s.TabRounding = 4.0f;
    s.ChildBorderSize = 1.0f;
    s.PopupBorderSize = 1.0f;
    s.PopupRounding = 4.0f;
    s.TabBorderSize = 0.0f;
    s.ButtonTextAlign = ImVec2(0.5f, 0.5f);

    auto& c = s.Colors;
    if (idx == 0) { // Invoker Dark — default
        c[ImGuiCol_WindowBg] = ImVec4(0.06f, 0.06f, 0.07f, 0.97f);
        c[ImGuiCol_ChildBg] = ImVec4(0.09f, 0.09f, 0.10f, 1.00f);
        c[ImGuiCol_PopupBg] = ImVec4(0.09f, 0.09f, 0.10f, 0.98f);
        c[ImGuiCol_Border] = ImVec4(0.18f, 0.18f, 0.22f, 1.00f);
        c[ImGuiCol_FrameBg] = ImVec4(0.12f, 0.12f, 0.14f, 1.00f);
        c[ImGuiCol_FrameBgHovered] = ImVec4(0.18f, 0.18f, 0.22f, 1.00f);
        c[ImGuiCol_FrameBgActive] = ImVec4(0.22f, 0.22f, 0.26f, 1.00f);
        c[ImGuiCol_TitleBg] = ImVec4(0.08f, 0.08f, 0.09f, 1.00f);
        c[ImGuiCol_TitleBgActive] = ImVec4(0.08f, 0.08f, 0.09f, 1.00f);
        c[ImGuiCol_MenuBarBg] = ImVec4(0.08f, 0.08f, 0.09f, 1.00f);
        c[ImGuiCol_ScrollbarBg] = ImVec4(0.05f, 0.05f, 0.06f, 1.00f);
        c[ImGuiCol_ScrollbarGrab] = ImVec4(0.30f, 0.30f, 0.34f, 1.00f);
        c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.40f, 0.40f, 0.44f, 1.00f);
        c[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.50f, 0.50f, 0.54f, 1.00f);
        c[ImGuiCol_CheckMark] = ImVec4(0.72f, 0.50f, 0.12f, 1.00f);
        c[ImGuiCol_SliderGrab] = ImVec4(0.72f, 0.50f, 0.12f, 1.00f);
        c[ImGuiCol_SliderGrabActive] = ImVec4(0.90f, 0.65f, 0.20f, 1.00f);
        c[ImGuiCol_Button] = ImVec4(0.18f, 0.18f, 0.20f, 1.00f);
        c[ImGuiCol_ButtonHovered] = ImVec4(0.26f, 0.22f, 0.12f, 1.00f);
        c[ImGuiCol_ButtonActive] = ImVec4(0.72f, 0.50f, 0.12f, 1.00f);
        c[ImGuiCol_Header] = ImVec4(0.20f, 0.17f, 0.10f, 1.00f);
        c[ImGuiCol_HeaderHovered] = ImVec4(0.28f, 0.22f, 0.12f, 1.00f);
        c[ImGuiCol_HeaderActive] = ImVec4(0.72f, 0.50f, 0.12f, 1.00f);
        c[ImGuiCol_Separator] = ImVec4(0.20f, 0.20f, 0.24f, 1.00f);
        c[ImGuiCol_Tab] = ImVec4(0.12f, 0.12f, 0.14f, 1.00f);
        c[ImGuiCol_TabHovered] = ImVec4(0.28f, 0.22f, 0.12f, 1.00f);
        c[ImGuiCol_TabActive] = ImVec4(0.50f, 0.35f, 0.10f, 1.00f);
        c[ImGuiCol_TabUnfocused] = ImVec4(0.10f, 0.10f, 0.12f, 1.00f);
        c[ImGuiCol_TabUnfocusedActive] = ImVec4(0.30f, 0.22f, 0.08f, 1.00f);
        c[ImGuiCol_Text] = ImVec4(0.90f, 0.86f, 0.74f, 1.00f);
        c[ImGuiCol_TextDisabled] = ImVec4(0.45f, 0.45f, 0.50f, 1.00f);
        c[ImGuiCol_PlotHistogram] = ImVec4(0.72f, 0.50f, 0.12f, 1.00f);
        c[ImGuiCol_PlotHistogramHovered] = ImVec4(0.90f, 0.65f, 0.20f, 1.00f);
    }
    else if (idx == 1) { // Compact Gray
        ImGui::StyleColorsLight();
        c[ImGuiCol_WindowBg] = ImVec4(0.88f, 0.88f, 0.90f, 1.00f);
        c[ImGuiCol_Button] = ImVec4(0.70f, 0.70f, 0.72f, 1.00f);
        c[ImGuiCol_ButtonHovered] = ImVec4(0.60f, 0.60f, 0.62f, 1.00f);
    }
    else { // Neon
        ImGui::StyleColorsDark();
        c[ImGuiCol_WindowBg] = ImVec4(0.02f, 0.04f, 0.06f, 0.97f);
        c[ImGuiCol_Button] = ImVec4(0.00f, 0.20f, 0.25f, 1.00f);
        c[ImGuiCol_ButtonHovered] = ImVec4(0.00f, 0.35f, 0.40f, 1.00f);
        c[ImGuiCol_ButtonActive] = ImVec4(0.00f, 0.55f, 0.65f, 1.00f);
        c[ImGuiCol_CheckMark] = ImVec4(0.00f, 0.90f, 1.00f, 1.00f);
        c[ImGuiCol_SliderGrab] = ImVec4(0.00f, 0.80f, 1.00f, 1.00f);
        c[ImGuiCol_Header] = ImVec4(0.00f, 0.25f, 0.30f, 1.00f);
        c[ImGuiCol_HeaderHovered] = ImVec4(0.00f, 0.40f, 0.50f, 1.00f);
        c[ImGuiCol_Tab] = ImVec4(0.00f, 0.15f, 0.20f, 1.00f);
        c[ImGuiCol_TabActive] = ImVec4(0.00f, 0.40f, 0.50f, 1.00f);
        c[ImGuiCol_TabHovered] = ImVec4(0.00f, 0.30f, 0.38f, 1.00f);
        c[ImGuiCol_Text] = ImVec4(0.00f, 0.95f, 1.00f, 1.00f);
        c[ImGuiCol_TextDisabled] = ImVec4(0.00f, 0.50f, 0.55f, 1.00f);
        c[ImGuiCol_Border] = ImVec4(0.00f, 0.40f, 0.50f, 1.00f);
        c[ImGuiCol_PlotHistogram] = ImVec4(0.00f, 0.90f, 1.00f, 1.00f);
        c[ImGuiCol_PlotHistogramHovered] = ImVec4(0.50f, 1.00f, 1.00f, 1.00f);
    }
}

// =============================================================================
//  CUSTOM DRAW HELPERS
// =============================================================================

// Draw a glowing circle orb
static void DrawOrb(ImDrawList* dl, ImVec2 center, float r, ImVec4 col, float glow = 0.5f)
{
    // Glow ring
    ImVec4 gc = col; gc.w = glow * 0.4f;
    dl->AddCircleFilled(center, r * 1.6f, ImGui::ColorConvertFloat4ToU32(gc), 32);
    gc.w = glow * 0.25f;
    dl->AddCircleFilled(center, r * 2.0f, ImGui::ColorConvertFloat4ToU32(gc), 32);
    // Core
    dl->AddCircleFilled(center, r, ImGui::ColorConvertFloat4ToU32(col), 32);
    // Shine
    ImVec4 shine = ImVec4(1, 1, 1, 0.35f);
    dl->AddCircleFilled(ImVec2(center.x - r * 0.25f, center.y - r * 0.25f), r * 0.35f,
        ImGui::ColorConvertFloat4ToU32(shine), 16);
}

// Animated pulsing progress bar
static void DrawGradientBar(ImDrawList* dl, ImVec2 p, float w, float h,
    float frac, ImVec4 colFull, ImVec4 colEmpty, const char* label)
{
    ImU32 bg = ImGui::ColorConvertFloat4ToU32(ImVec4(0.08f, 0.08f, 0.10f, 1));
    ImU32 cFull = ImGui::ColorConvertFloat4ToU32(colFull);
    ImU32 cEmpty = ImGui::ColorConvertFloat4ToU32(colEmpty);
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), bg, 3.0f);
    if (frac > 0.f) {
        float fw = w * frac;
        dl->AddRectFilledMultiColor(p, ImVec2(p.x + fw, p.y + h), cEmpty, cFull, cFull, cEmpty);
    }
    dl->AddRect(p, ImVec2(p.x + w, p.y + h), ImGui::ColorConvertFloat4ToU32(ImVec4(0.3f, 0.3f, 0.3f, 0.8f)), 3.0f);
    if (label && *label) {
        ImVec2 ts = ImGui::CalcTextSize(label);
        dl->AddText(ImVec2(p.x + (w - ts.x) * 0.5f, p.y + (h - ts.y) * 0.5f),
            ImGui::ColorConvertFloat4ToU32(ImVec4(1, 1, 1, 0.9f)), label);
    }
}

// =============================================================================
//  WNDPROC
// =============================================================================

static LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam)) return 0;
    switch (msg) {
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_ERASEBKGND:    return 1;
    case WM_SIZE:
        if (wParam != SIZE_MINIMIZED && g_pd3dDevice && g_pSwapChain) {
            CleanupRenderTarget();
            g_pSwapChain->ResizeBuffers(0, (UINT)LOWORD(lParam), (UINT)HIWORD(lParam), DXGI_FORMAT_UNKNOWN, 0);
            CreateRenderTarget();
        } return 0;
    case WM_SYSCOMMAND: if ((wParam & 0xfff0) == SC_KEYMENU) return 0; break;
    case WM_CLOSE:   DestroyWindow(hWnd); return 0;
    case WM_DESTROY: PostQuitMessage(0);  return 0;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

// =============================================================================
//  DRAG BAR
// =============================================================================

static void RenderDragBar(HWND hwnd, const char* caption)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    float w = ImGui::GetContentRegionAvail().x;

    // Gold gradient bar
    ImU32 c1 = ImGui::ColorConvertFloat4ToU32(ImVec4(0.35f, 0.25f, 0.05f, 1));
    ImU32 c2 = ImGui::ColorConvertFloat4ToU32(ImVec4(0.55f, 0.38f, 0.09f, 1));
    dl->AddRectFilledMultiColor(p, ImVec2(p.x + w, p.y + 20), c1, c2, c2, c1);

    // Running light animation
    float t = fmodf(g_AnimTime * 0.4f, 1.0f);
    float lx = p.x + t * w;
    ImU32 lc = ImGui::ColorConvertFloat4ToU32(ImVec4(1, 0.85f, 0.4f, 0.3f));
    dl->AddRectFilled(ImVec2(lx - 20, p.y), ImVec2(lx + 20, p.y + 20), lc);

    // Macro running indicator
    if (g_MacroRunning.load()) {
        float pulse = 0.5f + 0.5f * sinf(g_AnimTime * 6.0f);
        ImU32 mc = ImGui::ColorConvertFloat4ToU32(ImVec4(0.2f, 0.8f, 0.2f, pulse));
        dl->AddCircleFilled(ImVec2(p.x + w - 10, p.y + 10), 5.0f, mc, 12);
    }

    ImGui::InvisibleButton("##drag", ImVec2(-1, 20));
    if (ImGui::IsItemActive() && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        POINT pt; GetCursorPos(&pt);
        if (!g_Dragging) { g_Dragging = true; g_DragLast = pt; SetCapture(hwnd); }
        else {
            RECT rc; GetWindowRect(hwnd, &rc);
            int dx = pt.x - g_DragLast.x, dy = pt.y - g_DragLast.y;
            if (dx || dy) { SetWindowPos(hwnd, nullptr, rc.left + dx, rc.top + dy, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE); g_DragLast = pt; }
        }
    }
    else if (g_Dragging) { g_Dragging = false; ReleaseCapture(); }
    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);

    dl->AddText(ImVec2(p.x + 6, p.y + 3),
        ImGui::ColorConvertFloat4ToU32(ImVec4(1, 0.92f, 0.70f, 1)), caption);
}

// =============================================================================
//  ORB VISUALIZER — shows Q W E orbs based on slider values
// =============================================================================

static void RenderOrbVisualizer()
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 pos = ImGui::GetCursorScreenPos();
    float avail = ImGui::GetContentRegionAvail().x;

    // Three orbs Q W E
    float orbR = 12.0f;
    float spacing = 10.0f;
    float totalW = 3 * orbR * 2 + 2 * spacing;
    float startX = pos.x + (avail - totalW) * 0.5f;
    float cy = pos.y + orbR + 4;

    // Glow intensity based on level
    auto glowFor = [](int lvl)->float { return 0.3f + 0.7f * (lvl / 7.0f); };

    auto quasAlpha = [](int q)->ImVec4 {
        float a = 0.15f + 0.85f * (q / 7.0f);
        return ImVec4(kQuasColor.x, kQuasColor.y, kQuasColor.z, a);
        };
    auto wexAlpha = [](int w)->ImVec4 {
        float a = 0.15f + 0.85f * (w / 7.0f);
        return ImVec4(kWexColor.x, kWexColor.y, kWexColor.z, a);
        };
    auto exortAlpha = [](int e)->ImVec4 {
        float a = 0.15f + 0.85f * (e / 7.0f);
        return ImVec4(kExortColor.x, kExortColor.y, kExortColor.z, a);
        };

    DrawOrb(dl, ImVec2(startX + orbR, cy), orbR, quasAlpha(g_Cfg.quasLevel), glowFor(g_Cfg.quasLevel));
    DrawOrb(dl, ImVec2(startX + orbR * 3 + spacing, cy), orbR, wexAlpha(g_Cfg.wexLevel), glowFor(g_Cfg.wexLevel));
    DrawOrb(dl, ImVec2(startX + orbR * 5 + spacing * 2, cy), orbR, exortAlpha(g_Cfg.exortLevel), glowFor(g_Cfg.exortLevel));

    // Labels under orbs
    auto addLabel = [&](float cx, const char* lbl, ImVec4 col) {
        ImVec2 ts = ImGui::CalcTextSize(lbl);
        dl->AddText(ImVec2(cx - ts.x * 0.5f, cy + orbR + 3), ImGui::ColorConvertFloat4ToU32(col), lbl);
        };
    addLabel(startX + orbR, "Q", kQuasColor);
    addLabel(startX + orbR * 3 + spacing, "W", kWexColor);
    addLabel(startX + orbR * 5 + spacing * 2, "E", kExortColor);

    // Detected spell line
    SpellId spell = DetectSpell(g_Cfg.quasLevel, g_Cfg.wexLevel, g_Cfg.exortLevel);
    if (spell != SpellId::None) {
        const char* sname = SpellNames[(int)spell];
        ImVec2 ts = ImGui::CalcTextSize(sname);
        dl->AddText(ImVec2(pos.x + (avail - ts.x) * 0.5f, cy + orbR + 16),
            ImGui::ColorConvertFloat4ToU32(ImVec4(0.9f, 0.75f, 0.3f, 0.8f)), sname);
    }

    ImGui::Dummy(ImVec2(avail, orbR * 2 + 28));
}

// =============================================================================
//  HP + MANA BARS
// =============================================================================

static void RenderVitalBars()
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 pos = ImGui::GetCursorScreenPos();
    float w = ImGui::GetContentRegionAvail().x;

    if (g_MemReadOk) {
        float hpFrac = (g_HeroMaxHP > 0) ? (float)g_HeroHP / g_HeroMaxHP : 0.f;
        ImVec4 hpCol;
        if (hpFrac > 0.6f)      hpCol = ImVec4(0.15f, 0.78f, 0.25f, 1);
        else if (hpFrac > 0.3f) hpCol = ImVec4(0.85f, 0.70f, 0.10f, 1);
        else                   hpCol = ImVec4(0.88f, 0.15f, 0.10f, 1);

        // Pulse on low HP
        if (hpFrac < 0.3f) {
            float p = 0.6f + 0.4f * sinf(g_AnimTime * 4.0f);
            hpCol.w = p;
        }

        char hpLbl[32]; sprintf_s(hpLbl, "%d / %d", g_HeroHP, g_HeroMaxHP);
        DrawGradientBar(dl, pos, w, 15, hpFrac, hpCol, ImVec4(hpCol.x * 0.4f, hpCol.y * 0.4f, hpCol.z * 0.4f, 1), hpLbl);
        ImGui::Dummy(ImVec2(w, 15));
        ImGui::Spacing();

        if (g_HeroMaxMana > 0) {
            pos = ImGui::GetCursorScreenPos();
            float manaFrac = (float)g_HeroMana / g_HeroMaxMana;
            char manaLbl[32]; sprintf_s(manaLbl, "%d / %d", g_HeroMana, g_HeroMaxMana);
            DrawGradientBar(dl, pos, w, 12, manaFrac,
                ImVec4(0.20f, 0.45f, 0.92f, 1), ImVec4(0.08f, 0.18f, 0.38f, 1), manaLbl);
            ImGui::Dummy(ImVec2(w, 12));
        }
    }
    else {
        const char* msg = !g_DotaProcess ? "dota2.exe not found" :
            g_HeroObjAddr == 0 ? "Scanning memory..." : "Bad offsets";
        ImGui::TextDisabled("%s", msg);
    }
}

// =============================================================================
//  STOP BIND CONTROL
// =============================================================================

static void RenderStopControl()
{
    int sk = g_StopBind.load();
    std::string txt;
    if (g_BindingStop) txt = "Stop: press key...";
    else if (sk)       txt = "Stop: " + GetKeyName(sk);
    else               txt = "Stop: [Bind]";

    bool wasBinding = g_BindingStop;
    ImGui::PushStyleColor(ImGuiCol_Button,
        g_BindingStop ? ImVec4(0.4f, 0.1f, 0.1f, 1) : ImGui::GetStyle().Colors[ImGuiCol_Button]);
    if (ImGui::Button(txt.c_str(), ImVec2(160, 0))) {
        if (wasBinding) g_BindingStop = false;
        else { CancelBinding(); g_BindingStop = true; }
    }
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Right))
    {
        g_StopBind.store(0); g_BindingStop = false;
    }
    ImGui::SameLine();
    ImGui::TextDisabled("RClick=clear");
}

// =============================================================================
//  MACRO LIST SECTION (with favorites, filtering, exec count)
// =============================================================================

static void RenderMacroList(std::vector<Macro>& macros, bool favOnly = false)
{
    float avail = ImGui::GetContentRegionAvail().x;

    for (auto& m : macros) {
        if (g_Cfg.heroLevel<m.minLevel || g_Cfg.heroLevel>m.maxLevel) continue;
        if (favOnly && !m.favorite) continue;

        ImGui::PushID(&m);

        // Favorite star
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.3f, 0.3f, 0, 0.5f));
        const char* star = m.favorite ? "★" : "☆";
        if (ImGui::SmallButton(star)) { m.favorite = !m.favorite; SaveConfig(); }
        ImGui::PopStyleColor(2);
        ImGui::SameLine();

        // Label (truncate if long)
        std::string lbl = m.label;
        if (lbl.size() > 28) lbl = lbl.substr(0, 26) + "..";
        ImGui::AlignTextToFramePadding();

        // Highlight if running
        if (g_MacroRunning.load())
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.3f, 1.0f, 0.4f, 1));
        ImGui::TextUnformatted(lbl.c_str());
        if (g_MacroRunning.load())
            ImGui::PopStyleColor();

        // Exec count tooltip
        if (m.execCount > 0 && ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Executed: %d times\n%s", m.execCount, m.sequence.c_str());
        }

        // Bind button — right aligned
        float btnW = 80;
        ImGui::SameLine(avail - btnW);
        std::string btn = m.binding ? "Press..." : (m.bind ? GetKeyName(m.bind) : "[Bind]");
        ImVec4 btnCol = m.binding ? ImVec4(0.4f, 0.1f, 0.1f, 1) : ImGui::GetStyle().Colors[ImGuiCol_Button];
        ImGui::PushStyleColor(ImGuiCol_Button, btnCol);
        if (ImGui::Button(btn.c_str(), ImVec2(btnW, 0))) {
            if (m.binding) CancelBinding();
            else { CancelBinding(); m.binding = true; g_BindingMacro = &m; }
        }
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Right))
        {
            m.bind = 0; if (g_BindingMacro == &m) CancelBinding();
        }

        // Sequence preview on hover over label area
        ImGui::SameLine(0, 4);
        ImGui::Dummy(ImVec2(0, 0));

        ImGui::PopID();
    }
}

// =============================================================================
//  SETTINGS TAB
// =============================================================================

static void RenderSettings(HWND hwnd)
{
    ImGui::Text("Invoker Stats");
    ImGui::Separator();
    bool changed = false;
    changed |= ImGui::SliderInt("Hero Level", &g_Cfg.heroLevel, 1, 30);
    changed |= ImGui::SliderInt("Quas", &g_Cfg.quasLevel, 0, 7);
    changed |= ImGui::SliderInt("Wex", &g_Cfg.wexLevel, 0, 7);
    changed |= ImGui::SliderInt("Exort", &g_Cfg.exortLevel, 0, 7);

    if (ImGui::Button("Reset to 7/7/7", ImVec2(-1, 0)))
    {
        g_Cfg.heroLevel = 25; g_Cfg.quasLevel = 7; g_Cfg.wexLevel = 7; g_Cfg.exortLevel = 7; changed = true;
    }

    float liftTime = 0.85f + 0.3f * g_Cfg.quasLevel;
    ImGui::TextDisabled("Tornado lift: %.2fs  |  Meteor: 1.30s", liftTime);

    ImGui::Spacing(); ImGui::Separator();
    ImGui::Text("Appearance");
    static const char* themes[] = { "Invoker Dark","Gray Light","Neon Cyan" };
    if (ImGui::Combo("Theme", &g_Cfg.themeIndex, themes, 3)) {
        ApplyInvokerTheme(g_Cfg.themeIndex); changed = true;
    }
    changed |= ImGui::SliderFloat("UI Scale", &g_Cfg.uiScale, 0.8f, 1.4f, "%.2f");

    ImGui::Spacing(); ImGui::Separator();
    ImGui::Text("Timing");
    changed |= ImGui::SliderFloat("Key Delay (ms)", &g_Cfg.macroDelay, 10.f, 60.f, "%.0fms");
    ImGui::TextDisabled("Lower = faster combos, higher = safer");

    ImGui::Spacing(); ImGui::Separator();
    ImGui::Text("Display");
    changed |= ImGui::Checkbox("Show only Favorites by default", &g_Cfg.showFavorites);
    changed |= ImGui::Checkbox("Compact mode", &g_Cfg.compactMode);
    if (ImGui::Checkbox("Always on Top", &g_Cfg.alwaysOnTop)) {
        SetWindowPos(hwnd, g_Cfg.alwaysOnTop ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        changed = true;
    }

    ImGui::Spacing(); ImGui::Separator();
    ImGui::Text("Stop key"); ImGui::SameLine(); RenderStopControl();

    ImGui::Spacing();
    if (ImGui::Button("Save Config", ImVec2(-1, 0))) SaveConfig();
    if (changed) SaveConfig();

    // Debug section
    if (ImGui::CollapsingHeader("Memory Debug")) {
        if (g_MemReadOk)
            ImGui::TextDisabled("Hero obj: 0x%llX  HP off: 0x%llX",
                (unsigned long long)g_HeroObjAddr, (unsigned long long)OFF_HP);
        else
            ImGui::TextDisabled("Not reading memory");
    }
}

// =============================================================================
//  MAIN FRAME RENDER
// =============================================================================

static void RenderFrame(HWND hwnd)
{
    // Update animation clock
    auto now = std::chrono::steady_clock::now();
    static auto epoch = now;
    g_AnimTime = std::chrono::duration<float>(now - epoch).count();

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();

    // Apply UI scale
    ImGui::GetIO().FontGlobalScale = g_Cfg.uiScale;

    int maxH = GetSystemMetrics(SM_CYVIRTUALSCREEN) - 40;
    if (maxH < 200) maxH = 200;

    int windowH = g_MenuCollapsed ? kCollapsedHeight : g_TargetH;
    if (!g_MenuCollapsed) { if (windowH > maxH)windowH = maxH; if (windowH < 180)windowH = 180; }

    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2((float)kMenuWidth, (float)windowH), ImGuiCond_Always);

    ImGuiWindowFlags wflags =
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoScrollbar;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::Begin("##MacroMenu", nullptr, wflags);
    ImGui::PopStyleVar();

    RenderDragBar(hwnd,
        g_MenuCollapsed
        ? "  INVOKER MACROS | RShift: open"
        : "  INVOKER MACROS | RShift: collapse");

    if (!g_MenuCollapsed)
    {
        ImGui::SetCursorPosX(6); ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 4);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6, 4));
        ImGui::BeginChild("##content", ImVec2(-1, -1), false);

        // -- Orb Visualizer --
        RenderOrbVisualizer();

        // -- HP/Mana Bars --
        RenderVitalBars();
        ImGui::Spacing();
        ImGui::Separator();

        // -- Tabs --
        static const char* tabNames[] = { "Procast","Combos","Favorites","Settings" };
        if (ImGui::BeginTabBar("##tabs"))
        {
            for (int t = 0;t < 4;++t) {
                if (ImGui::BeginTabItem(tabNames[t])) {
                    g_ActiveTab = t;
                    if (t == 0)      RenderMacroList(g_Procast, false);
                    else if (t == 1) {
                        // Level range filter indicator
                        ImGui::TextDisabled("Level %d combos:", g_Cfg.heroLevel);
                        ImGui::Spacing();
                        RenderMacroList(g_Combos, false);
                    }
                    else if (t == 2) {
                        int favCnt = 0;
                        for (auto& m : g_Procast) if (m.favorite)favCnt++;
                        for (auto& m : g_Combos)  if (m.favorite)favCnt++;
                        if (favCnt == 0) ImGui::TextDisabled("Star macros to add them here.");
                        else { RenderMacroList(g_Procast, true); RenderMacroList(g_Combos, true); }
                    }
                    else           RenderSettings(hwnd);
                    ImGui::EndTabItem();
                }
            }
            ImGui::EndTabBar();
        }

        float h = ImGui::GetCursorPosY() + ImGui::GetStyle().WindowPadding.y * 2 + 30;
        g_TargetH = (int)(h + 0.5f);
        if (g_TargetH > maxH) g_TargetH = maxH;
        if (g_TargetH < 200)  g_TargetH = 200;

        ImGui::EndChild();
        ImGui::PopStyleVar();
    }

    ImGui::End();

    g_TargetW = kMenuWidth;
    const int targetH = g_MenuCollapsed ? kCollapsedHeight : g_TargetH;

    ImGui::Render();
    if (!g_pd3dDeviceContext || !g_pSwapChain || !g_mainRenderTargetView) return;

    float clear[4] = { 0.04f,0.04f,0.05f,1.0f };
    g_pd3dDeviceContext->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);
    g_pd3dDeviceContext->ClearRenderTargetView(g_mainRenderTargetView, clear);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    g_pSwapChain->Present(1, 0);

    RECT rc;
    if (GetWindowRect(hwnd, &rc)) {
        int cw = rc.right - rc.left, ch = rc.bottom - rc.top;
        if (cw<g_TargetW - 1 || cw>g_TargetW + 1 || ch<targetH - 1 || ch>targetH + 1)
            SetWindowPos(hwnd, nullptr, 0, 0, g_TargetW, targetH, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

// =============================================================================
//  WINMAIN
// =============================================================================

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, LPWSTR, int)
{
    ImGui_ImplWin32_EnableDpiAwareness();

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc); wc.style = CS_CLASSDC;
    wc.lpfnWndProc = WndProc; wc.hInstance = hInstance;
    wc.lpszClassName = L"ImGuiMacroMenuClass";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassExW(&wc);

    int screenW = GetSystemMetrics(SM_CXSCREEN);
    int x = (screenW > 400) ? (screenW - 400) : 20, y = 40;

    HWND hwnd = CreateWindowExW(
        WS_EX_APPWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
        wc.lpszClassName, L"Invoker Macros", WS_POPUP,
        x, y, kMenuWidth, g_TargetH, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) return 1;

    SetWindowPos(hwnd, HWND_TOPMOST, x, y, kMenuWidth, g_TargetH, SWP_NOACTIVATE);

    if (!CreateDeviceD3D(hwnd))
    {
        CleanupDeviceD3D(); UnregisterClassW(wc.lpszClassName, wc.hInstance); return 1;
    }

    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableKeyboard;

    const char* fontPath = "C:\\Windows\\Fonts\\segoeui.ttf";
    if (GetFileAttributesA(fontPath) != INVALID_FILE_ATTRIBUTES) {
        ImFontConfig cfg; cfg.OversampleH = 2; cfg.OversampleV = 1; cfg.PixelSnapH = true;
        io.Fonts->AddFontFromFileTTF(fontPath, 14.5f, &cfg, io.Fonts->GetGlyphRangesCyrillic());
    }
    else {
        const char* fallback = "C:\\Windows\\Fonts\\arial.ttf";
        if (GetFileAttributesA(fallback) != INVALID_FILE_ATTRIBUTES) {
            ImFontConfig cfg; cfg.OversampleH = 2; cfg.OversampleV = 1;
            io.Fonts->AddFontFromFileTTF(fallback, 14.5f, &cfg, io.Fonts->GetGlyphRangesCyrillic());
        }
        else io.Fonts->AddFontDefault();
    }

    ImGui::StyleColorsDark();
    InitMacros();
    LoadConfig(); // Load before ApplyTheme so theme index is set
    ApplyInvokerTheme(g_Cfg.themeIndex);

    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);

    StartMacroThread();
    StartMemReader();

    g_KeyboardHook = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyboardProc,
        GetModuleHandleW(nullptr), 0);
    if (!g_KeyboardHook) {
        MessageBoxW(nullptr, L"Cannot install keyboard hook.", L"Error", MB_OK | MB_ICONERROR);
        StopMemReader(); StopMacroThread();
        ImGui_ImplDX11_Shutdown(); ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext(); CleanupDeviceD3D();
        DestroyWindow(hwnd); UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 1;
    }

    g_MenuCollapsed = false;
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    UpdateWindow(hwnd);

    MSG msg = {};
    while (msg.message != WM_QUIT) {
        if (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg); DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) break;
            continue;
        }
        if (g_ToggleRequested.exchange(false)) {
            g_MenuCollapsed = !g_MenuCollapsed;
            if (g_Dragging) { ReleaseCapture(); g_Dragging = false; }
            CancelBinding();
            SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, kMenuWidth,
                g_MenuCollapsed ? kCollapsedHeight : g_TargetH, SWP_NOMOVE | SWP_NOACTIVATE);
        }
        RenderFrame(hwnd);
    }

    SaveConfig();
    if (g_KeyboardHook) UnhookWindowsHookEx(g_KeyboardHook);
    StopMemReader(); StopMacroThread();
    ImGui_ImplDX11_Shutdown(); ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext(); CleanupDeviceD3D();
    DestroyWindow(hwnd); UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return (int)msg.wParam;
}