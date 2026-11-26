
#define _WIN32_WINNT 0x0A00
#define WIN32_LEAN_AND_MEAN
#define UNICODE
#define _UNICODE
#define IDC_DIAG       1008
#include <windows.h>
#include <tlhelp32.h>
#include <commctrl.h>
#include <psapi.h>
#include <atomic>
#include <thread>
#include <vector>
#include <string>
#include <cmath>
#include <chrono>
#include <algorithm>

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "psapi.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

// ------------------------------- offsets -------------------------------
static const struct Offsets {
    uintptr_t FakeDataModel = 0x8e16368;
    uintptr_t RealDataModel = 0x1f8;

    uintptr_t Instance_ClassDescriptor = 0x18;
    uintptr_t Instance_NameContainer   = 0x68;
    uintptr_t Instance_Name            = 0x0;
    uintptr_t Instance_Parent          = 0x60;
    uintptr_t Instance_Children        = 0x70;
    uintptr_t CD_Name                  = 0x8;

    uintptr_t DM_Workspace  = 0x168;
    uintptr_t DM_Players    = 0x0;
    uintptr_t Players_LocalPlayer = 0x118;
    uintptr_t Player_Character    = 0x2a0;

    uintptr_t Part_Primitive     = 0x178;
    uintptr_t Primitive_Position = 0xd4;
    uintptr_t Primitive_Velocity = 0xe0;
    uintptr_t Primitive_Size     = 0x1c4;
    uintptr_t Primitive_Owner    = 0x220;
    uintptr_t Part_Transparency  = 0x118;

    uintptr_t Humanoid_Health   = 0x184;
    uintptr_t Humanoid_RootPart = 0x460;
} O;
// -----------------------------------------------------------------------

#define IDC_ENABLE     1001
#define IDC_KEY        1002
#define IDC_START      1003
#define IDC_STOP       1004
#define IDC_DEFAULTS   1005
#define IDC_EXIT       1006
#define IDC_FOCUSONLY  1007
#define IDC_STATE      1010
#define IDC_DIST       1011
#define IDC_TTCA       1012
#define IDC_PARRIES    1013
#define IDC_HINT       1014
#define IDC_TRK_LEAD   1020
#define IDC_TRK_CPA    1021
#define IDC_TRK_DIST   1022
#define IDC_TRK_MAX    1023
#define IDC_TRK_CD     1024
#define IDC_VAL_LEAD   1030
#define IDC_VAL_CPA    1031
#define IDC_VAL_DIST   1032
#define IDC_VAL_MAX    1033
#define IDC_VAL_CD     1034

#define HOTKEY_TOGGLE  1
#define WM_APP_CLOSED  (WM_APP + 1)

enum { ST_IDLE = 0, ST_SEARCH, ST_ATTACHED, ST_TARGET, ST_DISABLED, ST_UNFOCUSED, ST_DEAD, ST_ERR };

static struct Shared {
    std::atomic<bool>  quit{ false };
    std::atomic<bool>  enabled{ false };
    std::atomic<bool>  focusOnly{ true };
    std::atomic<int>   leadMs{ 115 };
    std::atomic<int>   cpaX10{ 50 };
    std::atomic<int>   distFire{ 16 };
    std::atomic<int>   maxDist{ 90 };
    std::atomic<int>   cooldownMs{ 220 };
    std::atomic<WORD>  key{ 'F' };
    std::atomic<int>   state{ ST_IDLE };
    std::atomic<float> lastDist{ 0.0f };
    std::atomic<float> lastTtca{ -1.0f };
    std::atomic<int>   parries{ 0 };
    std::atomic<bool>  attached{ false };
    std::atomic<int> lastErr{ 0 };
} S;

static HWND    g_hwnd = nullptr;
static HFONT   g_font = nullptr, g_fontBold = nullptr;
static bool    g_capturing = false;
static bool    g_running = false;
static std::thread g_thread;

struct Vec3 { float x, y, z; };
static inline Vec3  sub(Vec3 a, Vec3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
static inline float dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline float len(Vec3 a)         { return std::sqrt(dot(a, a)); }
static inline bool  sane(Vec3 v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) &&
           std::fabs(v.x) < 8192 && std::fabs(v.y) < 8192 && std::fabs(v.z) < 8192;
}

struct Mem {
    HANDLE h = nullptr; DWORD pid = 0; uintptr_t base = 0;

    template <class T> bool rd(uintptr_t a, T& o) const {
        SIZE_T g = 0;
        return ReadProcessMemory(h, (LPCVOID)a, &o, sizeof(T), &g) && g == sizeof(T);
    }
    uintptr_t ptr(uintptr_t a) const { uintptr_t v = 0; rd(a, v); return v; }

    std::string name(uintptr_t inst) const {
        struct S_ { char buf[16]; size_t len, cap; } s{};
        if (!rd(inst + O.Instance_NameContainer + O.Instance_Name, s)) return {};
        if (s.len > 120) return {};
        if (s.len > 15) {
            char t[128]{}; SIZE_T g = 0;
            if (!ReadProcessMemory(h, (LPCVOID)s.buf, t, 120, &g)) return {};
            return std::string(t, std::min<size_t>(g, 120));
        }
        return std::string(s.buf, std::min<size_t>(s.len, 15));
    }
    std::string className(uintptr_t inst) const {
        uintptr_t cd = ptr(inst + O.Instance_ClassDescriptor); if (!cd) return {};
        uintptr_t np = ptr(cd + O.CD_Name);                    if (!np) return {};
        char b[64]{}; SIZE_T g = 0; ReadProcessMemory(h, (LPCVOID)np, b, 63, &g); return b;
    }
    std::vector<uintptr_t> children(uintptr_t inst) const {
        uintptr_t b = ptr(inst + O.Instance_Children);
        uintptr_t e = ptr(inst + O.Instance_Children + 8);
        if (!b || e <= b) return {};
        size_t n = std::min<size_t>((e - b) / sizeof(uintptr_t), 8192);
        std::vector<uintptr_t> v(n); SIZE_T g = 0;
        if (!ReadProcessMemory(h, (LPCVOID)b, v.data(), n * sizeof(uintptr_t), &g)) return {};
        v.resize(g / sizeof(uintptr_t)); return v;
    }
    uintptr_t findChild(uintptr_t parent, const wchar_t* want, const char* cls) const {
        for (uintptr_t c : children(parent)) {
            if (!c) continue;
            if (cls && className(c).find(cls) == std::string::npos) continue;
            std::string n = name(c);
            std::wstring w(n.begin(), n.end());
            if (w == want) return c;
        }
        return 0;
    }
};

static void tap(WORD vk) {
    INPUT in[2]{}; in[0].type = INPUT_KEYBOARD; in[0].ki.wVk = vk;
    in[1] = in[0]; in[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, in, sizeof(INPUT));
}

static bool fgIsOurs(DWORD pid) {
    HWND fg = GetForegroundWindow(); if (!fg) return false;
    DWORD p = 0; GetWindowThreadProcessId(fg, &p);
    return p == pid;
}

// ------------------------------ motor ----------------------------------

static bool findRoblox(HANDLE& outH, DWORD& outPid, uintptr_t& outBase, DWORD& outErr) {
    outErr = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) { outErr = GetLastError(); return false; }

    PROCESSENTRY32W pe{ sizeof(pe) };
    bool ok = false;

    for (BOOL r = Process32FirstW(snap, &pe); r; r = Process32NextW(snap, &pe)) {
        std::wstring nm = pe.szExeFile;
        if (nm.find(L"RobloxPlayerBeta") == std::wstring::npos) continue;
        if (nm.find(L"Studio") != std::wstring::npos) continue;

        HANDLE h = OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, FALSE, pe.th32ProcessID);
        if (!h) {
            DWORD e1 = GetLastError();
            h = OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
            if (!h) { outErr = e1 ? e1 : GetLastError(); continue; }
        }

        uintptr_t base = 0;
        HANDLE ms = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pe.th32ProcessID);
        if (ms != INVALID_HANDLE_VALUE) {
            MODULEENTRY32W me{ sizeof(me) };
            if (Module32FirstW(ms, &me)) base = (uintptr_t)me.modBaseAddr;
            CloseHandle(ms);
        }
        if (!base) {
            HMODULE mods[1]{}; DWORD nb = 0;
            if (EnumProcessModules(h, mods, sizeof mods, &nb)) base = (uintptr_t)mods[0];
        }
        if (!base) { outErr = GetLastError(); CloseHandle(h); continue; }

        outH = h; outPid = pe.th32ProcessID; outBase = base;
        ok = true;
        break;
    }
    CloseHandle(snap);
    return ok;
}


static void worker() {
Mem m;
    while (!S.quit) {
        S.state = ST_SEARCH;
        DWORD err = 0;
        if (findRoblox(m.h, m.pid, m.base, err)) break;
        S.lastErr = (int)err;
        S.state = err ? ST_ERR : ST_SEARCH;
        for (int i = 0; i < 30 && !S.quit; ++i) Sleep(10);
    }
    if (!m.h) { S.state = ST_IDLE; return; }
    if (!m.h) { S.state = ST_IDLE; return; }

    S.attached = true;
    uintptr_t lastBall = 0;
    auto lastFire = std::chrono::steady_clock::now() - std::chrono::seconds(5);
    int fails = 0;

    while (!S.quit) {
        Sleep(6);

        const int leadMs  = S.leadMs.load();
        const double lead = leadMs / 1000.0;
        const double cpa  = S.cpaX10.load() / 10.0;
        const int distFire = S.distFire.load();
        const double maxDist = S.maxDist.load();
        const double cooldown = S.cooldownMs.load() / 1000.0;

        uintptr_t dm = m.ptr(m.base + O.FakeDataModel);
        dm = m.ptr(dm + O.RealDataModel);
        if (!dm) { if (++fails > 200) { S.state = ST_DEAD; break; } continue; }

        uintptr_t ws = m.ptr(dm + O.DM_Workspace);
        if (!ws) ws = m.findChild(dm, L"Workspace", "Workspace");
        uintptr_t players = m.findChild(dm, L"Players", "Players");
        if (!ws || !players) { if (++fails > 200) { S.state = ST_DEAD; break; } continue; }
        fails = 0;

        uintptr_t lp = m.ptr(players + O.Players_LocalPlayer);
        if (!lp) continue;
        uintptr_t chr = m.ptr(lp + O.Player_Character);
        if (!chr) continue;

        uintptr_t hrp = m.findChild(chr, L"HumanoidRootPart", nullptr);
        if (!hrp) {
            uintptr_t hum = m.findChild(chr, L"Humanoid", "Humanoid");
            if (hum) hrp = m.ptr(hum + O.Humanoid_RootPart);
        }
        if (!hrp) continue;

        uintptr_t prim = m.ptr(hrp + O.Part_Primitive);
        if (!prim) continue;
        Vec3 me{};
        if (!m.rd(prim + O.Primitive_Position, me) || !sane(me)) continue;

        const bool on = S.enabled.load();
        bool eligible = false, tapped = false;
        float bestDist = 0.0f, bestT = -1.0f;

        for (uintptr_t b : m.children(ws)) {
            if (!b) continue;
            if (m.name(b) != "Ball") continue;
            if (m.className(b).find("Part") == std::string::npos) continue;

            uintptr_t bp = m.ptr(b + O.Part_Primitive);
            if (!bp) continue;
            if (m.ptr(bp + O.Primitive_Owner) == lp) continue;

            float tr = 0.0f;
            if (m.rd(b + O.Part_Transparency, tr) && tr >= 1.0f) continue;

            Vec3 pos{}, vel{};
            if (!m.rd(bp + O.Primitive_Position, pos) || !sane(pos)) continue;
            if (!m.rd(bp + O.Primitive_Velocity, vel) || !sane(vel)) continue;

            Vec3 rel = sub(pos, me);
            float d = len(rel);
            if (d < 0.5f || d > maxDist) continue;

            float vv = dot(vel, vel);
            if (vv < 25.0f) continue;
            if (dot(rel, vel) >= 0) continue;

            double t = -(double)dot(rel, vel) / vv;
            if (t < 0 || t > lead) continue;

            Vec3 cl{ rel.x + vel.x * (float)t, rel.y + vel.y * (float)t, rel.z + vel.z * (float)t };
            if (len(cl) > cpa) continue;

            if (d < bestDist || bestDist == 0.0f) { bestDist = d; bestT = (float)t; }

            if (!on || d > distFire) continue;
            if (S.focusOnly.load() && !fgIsOurs(m.pid)) { S.state = ST_UNFOCUSED; continue; }

            auto now = std::chrono::steady_clock::now();
            if (b == lastBall) continue;
            if (std::chrono::duration<double>(now - lastFire).count() < cooldown) continue;

            tap(S.key.load());
            lastBall = b;
            lastFire = now;
            S.parries.fetch_add(1);
            tapped = true;
            break;
        }

        S.lastDist = bestDist;
        S.lastTtca = bestT;
        if (tapped)            S.state = ST_TARGET;
        else if (!on)          S.state = ST_DISABLED;
        else if (bestDist > 0) S.state = ST_TARGET;
        else                   S.state = ST_ATTACHED;
    }

    S.attached = false;
    S.state = ST_IDLE;
    CloseHandle(m.h);
    PostMessageW(g_hwnd, WM_APP_CLOSED, 0, 0);
}

// ------------------------------ util -----------------------------------
static void keyName(WORD vk, wchar_t* out, size_t n) {
    UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC) << 16;
    if (vk >= VK_F1 && vk <= VK_F24) sc |= 0x1000000;
    if (!GetKeyNameTextW((LONG)sc, out, (int)n)) wsprintfW(out, L"0x%02X", vk);
}

static void fmtValue(int id, int v, wchar_t* buf, size_t n) {
    switch (id) {
    case IDC_TRK_LEAD: wsprintfW(buf, L"%d ms", v); break;
    case IDC_TRK_CPA:  wsprintfW(buf, L"%d.%d", v / 10, v % 10); break;
    case IDC_TRK_CD:   wsprintfW(buf, L"%d ms", v); break;
    default:           wsprintfW(buf, L"%d", v); break;
    }
    (void)n;
}

static void syncRow(int id) {
    wchar_t buf[32];
    int v = 0;
    switch (id) {
    case IDC_TRK_LEAD: v = S.leadMs.load();     break;
    case IDC_TRK_CPA:  v = S.cpaX10.load();     break;
    case IDC_TRK_DIST: v = S.distFire.load();   break;
    case IDC_TRK_MAX:  v = S.maxDist.load();    break;
    case IDC_TRK_CD:   v = S.cooldownMs.load(); break;
    }
    SendDlgItemMessageW(g_hwnd, id, TBM_SETPOS, TRUE, v);
    int vid = 0;
    switch (id) {
    case IDC_TRK_LEAD: vid = IDC_VAL_LEAD; break;
    case IDC_TRK_CPA:  vid = IDC_VAL_CPA;  break;
    case IDC_TRK_DIST: vid = IDC_VAL_DIST; break;
    case IDC_TRK_MAX:  vid = IDC_VAL_MAX;  break;
    case IDC_TRK_CD:   vid = IDC_VAL_CD;   break;
    }
    fmtValue(id, v, buf, 32);
    SetDlgItemTextW(g_hwnd, vid, buf);
}

static void applyTrack(int id, int v) {
    switch (id) {
    case IDC_TRK_LEAD: S.leadMs.store(v);     break;
    case IDC_TRK_CPA:  S.cpaX10.store(v);     break;
    case IDC_TRK_DIST: S.distFire.store(v);   break;
    case IDC_TRK_MAX:  S.maxDist.store(v);    break;
    case IDC_TRK_CD:   S.cooldownMs.store(v); break;
    default: return;
    }
    syncRow(id);
}

static void applyDefaults() {
    S.leadMs.store(115); S.cpaX10.store(50); S.distFire.store(16);
    S.maxDist.store(90); S.cooldownMs.store(220);
    for (int id : { IDC_TRK_LEAD, IDC_TRK_CPA, IDC_TRK_DIST, IDC_TRK_MAX, IDC_TRK_CD }) syncRow(id);
}

static HWND mkChild(const wchar_t* cls, const wchar_t* txt, DWORD style,
                    int x, int y, int w, int h, int id, DWORD ex = 0) {
    HWND hc = CreateWindowExW(ex, cls, txt, WS_CHILD | WS_VISIBLE | style,
                              x, y, w, h, g_hwnd, (HMENU)(INT_PTR)id,
                              (HINSTANCE)GetWindowLongPtrW(g_hwnd, GWLP_HINSTANCE), nullptr);
    if (hc) SendMessageW(hc, WM_SETFONT, (WPARAM)g_font, TRUE);
    return hc;
}

static HWND mkTrack(int id, int y, int minv, int maxv, int init) {
    HWND t = mkChild(TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_NOTICKS, 150, y, 236, 28, id);
    SendMessageW(t, TBM_SETRANGE, TRUE, MAKELPARAM(minv, maxv));
    SendMessageW(t, TBM_SETPOS, TRUE, init);
    return t;
}

static void buildUi(HWND h) {
    g_hwnd = h;

    mkChild(L"BUTTON", L"Parry", BS_GROUPBOX, 12, 8, 476, 122, 0);
    mkChild(L"BUTTON", L"Ativar autoparry  (F8)", BS_AUTOCHECKBOX, 26, 30, 300, 22, IDC_ENABLE);
    mkChild(L"BUTTON", L"S\u00f3 com o Roblox em foco", BS_AUTOCHECKBOX, 26, 56, 320, 22, IDC_FOCUSONLY);
    SendDlgItemMessageW(h, IDC_FOCUSONLY, BM_SETCHECK, BST_CHECKED, 0);
    mkChild(L"STATIC", L"Tecla:", SS_LEFT, 26, 86, 46, 20, 0);
    wchar_t kn[32]; keyName(S.key.load(), kn, 32);
    mkChild(L"BUTTON", kn, BS_PUSHBUTTON, 78, 82, 96, 26, IDC_KEY);
    mkChild(L"STATIC", L"clique e pressione a tecla desejada", SS_LEFT, 184, 88, 280, 20, IDC_HINT);

    mkChild(L"BUTTON", L"Ajuste fino", BS_GROUPBOX, 12, 138, 476, 300, 0);
    mkChild(L"BUTTON", L"Diagn\u00f3stico", BS_PUSHBUTTON, 132, 560, 110, 32, IDC_DIAG);
    struct Row { int tid, vid, y, minv, maxv, init; const wchar_t* cap; };
    const Row rows[] = {
        { IDC_TRK_LEAD, IDC_VAL_LEAD, 168, 20, 300, 115, L"Anteced\u00eancia" },
        { IDC_TRK_CPA,  IDC_VAL_CPA,  210, 10, 150,  50, L"Raio de aproxima\u00e7\u00e3o" },
        { IDC_TRK_DIST, IDC_VAL_DIST, 252,  5,  40,  16, L"Dist\u00e2ncia de disparo" },
        { IDC_TRK_MAX,  IDC_VAL_MAX,  294, 20, 200,  90, L"Dist\u00e2ncia m\u00e1xima" },
        { IDC_TRK_CD,   IDC_VAL_CD,   336, 50, 1000, 220, L"Cooldown" },
    };
    for (const Row& r : rows) {
        mkChild(L"STATIC", r.cap, SS_LEFT, 26, r.y + 4, 120, 20, 0);
        mkTrack(r.tid, r.y, r.minv, r.maxv, r.init);
        mkChild(L"STATIC", L"", SS_LEFT, 396, r.y + 4, 84, 20, r.vid);
        syncRow(r.tid);
    }

    mkChild(L"BUTTON", L"Status", BS_GROUPBOX, 12, 446, 476, 108, 0);
    mkChild(L"STATIC", L"Aguardando in\u00edcio.", SS_LEFT, 26, 468, 450, 20, IDC_STATE);
    mkChild(L"STATIC", L"Dist\u00e2ncia: --", SS_LEFT, 26, 492, 210, 20, IDC_DIST);
    mkChild(L"STATIC", L"Tempo at\u00e9 CPA: --", SS_LEFT, 26, 514, 210, 20, IDC_TTCA);
    mkChild(L"STATIC", L"Parries: 0", SS_LEFT, 250, 492, 210, 20, IDC_PARRIES);
    mkChild(L"STATIC", L"F8 liga/desliga \u00b7 F9 fecha", SS_LEFT, 250, 514, 210, 20, 0);

    mkChild(L"BUTTON", L"Iniciar", BS_PUSHBUTTON, 12, 560, 110, 32, IDC_START);
    mkChild(L"BUTTON", L"Parar", BS_PUSHBUTTON, 132, 560, 110, 32, IDC_STOP);
    mkChild(L"BUTTON", L"Padr\u00f5es", BS_PUSHBUTTON, 252, 560, 110, 32, IDC_DEFAULTS);
    mkChild(L"BUTTON", L"Fechar", BS_PUSHBUTTON, 372, 560, 116, 32, IDC_EXIT);
    EnableWindow(GetDlgItem(h, IDC_STOP), FALSE);
}

static void refreshStatus() {
    static const wchar_t* txt[] = {
        L"Parado.",
        L"Procurando RobloxPlayerBeta...",
        L"Conectado. Nenhuma bola a caminho.",
        L"Bola na janela de parry.",
        L"Desligado (F8 para ativar).",
        L"Janela do Roblox n\u00e3o est\u00e1 em foco.",
        L"Processo perdido \u2014 cliente atualizou?",
        L"Processo perdido \u2014 cliente atualizou?",
        L"Falha ao abrir o Roblox \u2014 rode como administrador."
    };
    int st = S.state.load();
    wchar_t stx[96];
    if (st == ST_ERR) wsprintfW(stx, L"Falha ao abrir o Roblox (Win32 %d) \u2014 rode como admin.", S.lastErr.load());
    else              lstrcpynW(stx, (st >= 0 && st <= ST_ERR) ? txt[st] : L"-", 96);
    SetDlgItemTextW(g_hwnd, IDC_STATE, stx);
    SetDlgItemTextW(g_hwnd, IDC_STATE, (st >= 0 && st <= ST_DEAD) ? txt[st] : L"-");

    wchar_t buf[64];
    float d = S.lastDist.load(), t = S.lastTtca.load();
    if (d > 0.0f) wsprintfW(buf, L"Dist\u00e2ncia: %.1f studs", d);
    else          wsprintfW(buf, L"Dist\u00e2ncia: --");
    SetDlgItemTextW(g_hwnd, IDC_DIST, buf);

    if (t >= 0.0f) wsprintfW(buf, L"Tempo at\u00e9 CPA: %.0f ms", t * 1000.0f);
    else           wsprintfW(buf, L"Tempo at\u00e9 CPA: --");
    SetDlgItemTextW(g_hwnd, IDC_TTCA, buf);

    wsprintfW(buf, L"Parries: %d", S.parries.load());
    SetDlgItemTextW(g_hwnd, IDC_PARRIES, buf);
}

static void startWorker() {
    if (g_running) return;
    S.quit = false;
    g_running = true;
    g_thread = std::thread(worker);
    EnableWindow(GetDlgItem(g_hwnd, IDC_START), FALSE);
    EnableWindow(GetDlgItem(g_hwnd, IDC_STOP), TRUE);
}

static void stopWorker() {
    if (!g_running) return;
    S.quit = true;
    if (g_thread.joinable()) g_thread.join();
    g_running = false;
    EnableWindow(GetDlgItem(g_hwnd, IDC_START), TRUE);
    EnableWindow(GetDlgItem(g_hwnd, IDC_STOP), FALSE);
}

static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE:
        buildUi(h);
        SetTimer(h, 1, 60, nullptr);
        RegisterHotKey(h, HOTKEY_TOGGLE, 0, VK_F8);
        RegisterHotKey(h, HOTKEY_TOGGLE + 1, 0, VK_F9);
        return 0;

    case WM_TIMER:
        refreshStatus();
        return 0;

    case WM_HOTKEY:
        if (wp == HOTKEY_TOGGLE) {
            bool now = !S.enabled.load();
            S.enabled = now;
            SendDlgItemMessageW(h, IDC_ENABLE, BM_SETCHECK, now ? BST_CHECKED : BST_UNCHECKED, 0);
        } else if (wp == HOTKEY_TOGGLE + 1) {
            PostMessageW(h, WM_CLOSE, 0, 0);
        }
        return 0;

    case WM_HSCROLL: {
        HWND t = (HWND)lp;
        int id = GetDlgCtrlID(t);
        if (id >= IDC_TRK_LEAD && id <= IDC_TRK_CD)
            applyTrack(id, (int)SendMessageW(t, TBM_GETPOS, 0, 0));
        return 0;
    }

    case WM_COMMAND: {
        int id = LOWORD(wp);
        switch (id) {
        case IDC_ENABLE:
            S.enabled = (SendDlgItemMessageW(h, IDC_ENABLE, BM_GETCHECK, 0, 0) == BST_CHECKED);
            break;
        case IDC_FOCUSONLY:
            S.focusOnly = (SendDlgItemMessageW(h, IDC_FOCUSONLY, BM_GETCHECK, 0, 0) == BST_CHECKED);
            break;
        case IDC_KEY:
            g_capturing = true;
            SetDlgItemTextW(h, IDC_KEY, L"...");
            SetDlgItemTextW(h, IDC_HINT, L"pressione a tecla (Esc cancela)");
            SetFocus(h);
            break;
        case IDC_START: startWorker(); break;
        case IDC_STOP:  stopWorker();  break;
        case IDC_DEFAULTS: applyDefaults(); break;
        case IDC_EXIT:  PostMessageW(h, WM_CLOSE, 0, 0); break;
        case IDC_DIAG: {
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            std::wstring log = L"Candidatos encontrados:\r\n\r\n";
            int n = 0;
            if (snap != INVALID_HANDLE_VALUE) {
                PROCESSENTRY32W pe{ sizeof(pe) };
                for (BOOL r = Process32FirstW(snap, &pe); r; r = Process32NextW(snap, &pe)) {
                    if (std::wstring(pe.szExeFile).find(L"Roblox") == std::wstring::npos) continue;
                    HANDLE t = OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, FALSE, pe.th32ProcessID);
                    DWORD e = t ? 0 : GetLastError();
                    if (!t) { CloseHandle(t); }
                    wchar_t line[256];
                    wsprintfW(line, L"%-32s pid=%lu  %s%s",
                              pe.szExeFile, pe.th32ProcessID,
                              t ? L"ABRIU OK" : L"negado: ",
                              t ? L"" : std::to_wstring(e).c_str());
                    if (t) CloseHandle(t);
                    log += line; log += L"\r\n"; ++n;
                }
                CloseHandle(snap);
            }
            if (!n) log += L"nenhum processo com \"Roblox\" no nome.\r\n";
            MessageBoxW(h, log.c_str(), L"Diagn\u00f3stico", MB_OK | MB_ICONINFORMATION);
            return 0;
        }
        }
        return 0;
    }

    case WM_KEYDOWN:
        if (g_capturing) {
            g_capturing = false;
            if (wp != VK_ESCAPE) {
                WORD vk = (WORD)wp;
                S.key = vk;
                wchar_t kn[32]; keyName(vk, kn, 32);
                SetDlgItemTextW(h, IDC_KEY, kn);
                SetDlgItemTextW(h, IDC_HINT, L"clique e pressione a tecla desejada");
            } else {
                wchar_t kn[32]; keyName(S.key.load(), kn, 32);
                SetDlgItemTextW(h, IDC_KEY, kn);
                SetDlgItemTextW(h, IDC_HINT, L"clique e pressione a tecla desejada");
            }
        }
        return 0;

    case WM_APP_CLOSED:
        if (g_thread.joinable()) g_thread.join();
        g_running = false;
        EnableWindow(GetDlgItem(h, IDC_START), TRUE);
        EnableWindow(GetDlgItem(h, IDC_STOP), FALSE);
        return 0;

    case WM_CLOSE:
        KillTimer(h, 1);
        UnregisterHotKey(h, HOTKEY_TOGGLE);
        UnregisterHotKey(h, HOTKEY_TOGGLE + 1);
        S.quit = true;
        if (g_thread.joinable()) g_thread.join();
        DestroyWindow(h);
        return 0;

    case WM_DESTROY:
        if (g_font)     DeleteObject(g_font);
        if (g_fontBold) DeleteObject(g_fontBold);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPSTR, int nCmdShow) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_BAR_CLASSES | ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);

    g_font = CreateFontW(-15, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                         OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                         DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");

    WNDCLASSEXW wc{ sizeof(wc) };
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"Gu";
    wc.hIcon = LoadIconW(nullptr, MAKEINTRESOURCEW(32512));
    RegisterClassExW(&wc);

    RECT rc{ 0, 0, 500, 604 };
    AdjustWindowRectEx(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0);
    HWND h = CreateWindowExW(0, L"Gu", L"Blade \u2014 Optimizer",
                             WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX & ~WS_THICKFRAME,
                             CW_USEDEFAULT, CW_USEDEFAULT,
                             rc.right - rc.left, rc.bottom - rc.top,
                             nullptr, nullptr, hInst, nullptr);
    if (!h) return 1;

    ShowWindow(h, SW_SHOW);
    UpdateWindow(h);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && g_capturing) {
            SendMessageW(h, WM_KEYDOWN, msg.wParam, msg.lParam);
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return (int)msg.wParam;
    // -lgdi32 -lcomctl32 -mwindows
}
