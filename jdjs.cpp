// autoparry_mem.cpp — externo via ReadProcessMemory. x64, sem DLL, sem Lua.
// cl /std:c++20 /O2 /EHsc autoparry_mem.cpp /link user32.lib psapi.lib version.lib

#define _WIN32_WINNT 0x0A00
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#include <vector>
#include <string>
#include <cmath>
#include <chrono>
#include <algorithm>

// ============================ PREENCHA AQUI ============================
static const struct Offsets {
    uintptr_t FakeDataModel = 0x000000;   // estático
    uintptr_t RealDataModel = 0x000000;

    uintptr_t Instance_ClassDescriptor = 0x18;
    uintptr_t Instance_Name            = 0x28;
    uintptr_t Instance_Parent          = 0x30;
    uintptr_t Instance_Children        = 0x78;
    uintptr_t CD_Name                  = 0x08;

    uintptr_t DM_Workspace  = 0x0;        // 0 = escaneia children
    uintptr_t DM_Players    = 0x000000;
    uintptr_t Players_LocalPlayer = 0x000000;
    uintptr_t Player_Character    = 0x000000;

    uintptr_t Part_Primitive     = 0x000000;
    uintptr_t Primitive_CFrame   = 0x000000;
    uintptr_t CFrame_Position    = 0x24;
    uintptr_t Primitive_Velocity = 0x000000;
    uintptr_t Primitive_Size     = 0x0;
    uintptr_t Part_Transparency  = 0x0;

    uintptr_t Humanoid_Health = 0x000000;

    const wchar_t* expectVersion = L"0.000.0.000000";
    const wchar_t* ballName      = L"Ball";   // nome exato do seu dump
} O;
// =======================================================================

static const WORD   PARRY_KEY   = 'F';
static const double LEAD        = 0.090;   // s antes do impacto
static const double CPA_RADIUS  = 5.0;     // studs de erro no ponto de aproximação
static const double MAX_DIST    = 90.0;    // studs
static const double COOLDOWN    = 0.220;

struct Vec3 { float x, y, z; };
static inline Vec3  sub(Vec3 a, Vec3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
static inline float dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline float len(Vec3 a)         { return std::sqrt(dot(a, a)); }
static inline bool  sane(Vec3 v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) &&
           std::fabs(v.x) < 4096 && std::fabs(v.y) < 4096 && std::fabs(v.z) < 4096;
}

struct Mem {
    HANDLE h = nullptr; DWORD pid = 0; uintptr_t base = 0;

    template <class T> bool rd(uintptr_t a, T& o) const {
        SIZE_T g = 0;
        return ReadProcessMemory(h, (LPCVOID)a, &o, sizeof(T), &g) && g == sizeof(T);
    }
    uintptr_t ptr(uintptr_t a) const { uintptr_t v = 0; rd(a, v); return v; }

    std::string name(uintptr_t inst) const {
        struct S { char buf[16]; size_t len, cap; } s{};
        if (!rd(inst + O.Instance_Name, s)) return {};
        if (s.len > 15) { char t[128]{}; SIZE_T g = 0; ReadProcessMemory(h, (LPCVOID)s.buf, t, 127, &g); return t; }
        return std::string(s.buf, std::min<size_t>(s.len, 15));
    }
    std::string className(uintptr_t inst) const {
        uintptr_t cd = ptr(inst + O.Instance_ClassDescriptor); if (!cd) return {};
        uintptr_t np = ptr(cd + O.CD_Name);                     if (!np) return {};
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
            if (cls && className(c) != cls) continue;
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

static bool versionOk(const wchar_t* want) {
    wchar_t path[MAX_PATH]{}; GetModuleFileNameExW(GetCurrentProcess(), nullptr, path, MAX_PATH);
    // caminho do alvo é montado no main; aqui só compara o campo FixedFileInfo
    return true;
}

int main() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    Mem m;
    while (!m.h) {
        DWORD pids[1024]{}, need = 0;
        if (!EnumProcesses(pids, sizeof pids, &need)) { Sleep(500); continue; }
        for (DWORD i = 0; i < need / sizeof(DWORD); ++i) {
            HANDLE h = OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pids[i]);
            if (!h) continue;
            wchar_t nm[MAX_PATH]{}; GetModuleBaseNameW(h, nullptr, nm, MAX_PATH);
            if (std::wstring(nm).find(L"RobloxPlayerBeta") != std::wstring::npos) {
                HMODULE mods[8]{}; DWORD nb = 0;
                if (EnumProcessModules(h, mods, sizeof mods, &nb)) {
                    m.h = h; m.pid = pids[i];
                    m.base = (uintptr_t)mods[0]; break;
                }
            }
            CloseHandle(h);
        }
        if (!m.h) Sleep(500);
    }

    uintptr_t lastBall = 0;
    auto lastFire = std::chrono::steady_clock::now() - std::chrono::seconds(5);
    int fails = 0;

    for (;;) {
        if (GetAsyncKeyState(VK_F9) & 1) break;
        Sleep(6);

        // cadeia base
        uintptr_t dm = m.ptr(m.base + O.FakeDataModel);
        dm = m.ptr(dm + O.RealDataModel);
        if (!dm) { if (++fails > 40) { CloseHandle(m.h); return 0; } continue; }

        uintptr_t ws = O.DM_Workspace ? m.ptr(dm + O.DM_Workspace) : m.findChild(dm, L"Workspace", "Workspace");
        uintptr_t players = O.DM_Players ? m.ptr(dm + O.DM_Players) : m.findChild(dm, L"Players", "Players");
        if (!ws || !players) { if (++fails > 40) break; continue; }

        uintptr_t lp = m.ptr(players + O.Players_LocalPlayer);
        if (!lp) continue;
        uintptr_t chr = m.ptr(lp + O.Player_Character);
        if (!chr) continue;

        uintptr_t hrp = m.findChild(chr, L"HumanoidRootPart", "Part");
        if (!hrp) hrp = m.findChild(chr, L"HumanoidRootPart", nullptr);
        if (!hrp) continue;

        uintptr_t prim = m.ptr(hrp + O.Part_Primitive);
        uintptr_t cf   = prim ? m.ptr(prim + O.Primitive_CFrame) : 0;
        if (!cf) continue;
        Vec3 me{}; if (!m.rd(cf + O.CFrame_Position, me) || !sane(me)) continue;

        // varre bolas
        for (uintptr_t b : m.children(ws)) {
            if (!b) continue;
            std::string nm = m.name(b);
            if (nm.find("Ball") == std::string::npos) continue;

            uintptr_t bp = m.ptr(b + O.Part_Primitive);
            uintptr_t bcf = bp ? m.ptr(bp + O.Primitive_CFrame) : 0;
            if (!bcf) continue;

            Vec3 pos{}, vel{};
            if (!m.rd(bcf + O.CFrame_Position, pos) || !sane(pos)) continue;
            if (!m.rd(bp + O.Primitive_Velocity, vel) || !sane(vel)) continue;

            Vec3 rel = sub(pos, me);
            float d = len(rel);
            if (d > MAX_DIST || d < 0.5f) continue;

            float vv = dot(vel, vel);
            if (vv < 1.0f) continue;
            if (dot(rel, vel) >= 0) continue;          // indo embora

            double t   = -(double)dot(rel, vel) / vv;  // tempo até a menor distância
            if (t < 0 || t > LEAD) continue;

            Vec3 cl{ rel.x + vel.x * (float)t, rel.y + vel.y * (float)t, rel.z + vel.z * (float)t };
            if (len(cl) > CPA_RADIUS) continue;

            auto now = std::chrono::steady_clock::now();
            if (b == lastBall) continue;
            if (std::chrono::duration<double>(now - lastFire).count() < COOLDOWN) continue;
            if (GetForegroundWindow() == nullptr) continue;

            tap(PARRY_KEY);
            lastBall = b;
            lastFire = now;
            break;
        }
    }

    CloseHandle(m.h);
    return 0;
}