// Flight Guard 1.4.0 - SKSE plugin for Skyrim AE 1.7.104. Author: shazarburnt.
//
// Five things, each read from SkyrimSE.exe 1.7.104 and from real crash logs:
//
//  1. Ground guard. PlayerRegionState (ID 41264) is told "the player entered cell X" by ID, looks X up and reads the result
//     without checking it. Moving fast, X can already be gone: null pointer, crash at +077945C.
//     -> an empty answer now takes the road the function already has for "that was not a cell".
//     (1.4.0) A test in the running game showed that the same message has a second listener with the same mistake (ID 35100, crash at
//     +05E7FC7). A search through the whole program found four places that look up a cell and never check it: 41264, 35100, 30685, 32154.
//     All four are guarded.
//  2. Physics guard. hkaRagdollInstance::removeFromWorld (ID 64158) looks at the first body only and then takes ALL bodies out
//     of the world (hkpWorld::removeEntityBatch, ID 61307). A body that was never in, or is already out, has broad phase
//     handle 0 = the sentinel node, whose owner is null: crash at +0C09A9E.
//     -> bodies that are not in that world are left out of the batch; everything else is removed as before.
//  3. Freeze recorder. A frozen game writes no crash log. When no frame has run for a while and Windows reports the window as
//     not responding, every thread is stopped for a moment, its registers and stack are copied, and the return addresses are
//     written to SKSE\freeze-<date>.log. Nothing is changed in the game.
//  4. Route guard (1.1.0). The compass (HUDMenu -> ID 40515 -> 25025 -> 25130 -> 40517) works out a route through every door of
//     the world for each marker of each tracked quest, on the main thread, with no time limit (ID 30932: step 30964 until found or
//     nothing is left). The first freeze record showed 17 s in there.
//     (1.2.1) One quest is quick; with dozens of quests tracked at once it is the sum that freezes the game (19 s, twice, with every
//     single search under 1.1.0's limit). So the whole update has a budget too, and what it cost is written down.
//     -> a search gets a time budget. When it is used up the search ends the way the game's own "there is no route" does.
//  5. Item card guard (1.3.0). A trade window keeps pointers to the extra data (charge, wear, name) of each item it shows. A script that
//     dresses the follower while the window is open throws that data away. The next look at the item reads freed memory: crash at +17E8A8
//     (ID 12329 <- 11654 <- 16018 <- item card, ID 51897).
//     -> before a card is drawn its item is checked. Data that is no longer alive is left out, and the window reads its list again.
#include <Windows.h>
#include <Psapi.h>
#include <TlHelp32.h>
#include <dxgi1_4.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "psapi.lib")

namespace {
    bool g_ground = true, g_physics = true, g_recorder = true, g_route = true, g_cards = true;
    int g_routeMs = 300, g_routeAllMs = 700;
    int g_freezeSecs = 10;

    void ReadIni() {
        std::ifstream f("Data/SKSE/Plugins/FlightGuard.ini");
        std::string line;
        while (std::getline(f, line)) {
            const auto eq = line.find('=');
            if (eq == std::string::npos || line[0] == ';') continue;
            auto key = line.substr(0, eq);
            std::erase_if(key, [](char c) { return c == ' ' || c == '\t'; });
            int v = 0;
            try { v = std::stoi(line.substr(eq + 1)); } catch (...) { continue; }
            if (key == "bGroundGuard") g_ground = v != 0;
            else if (key == "bPhysicsGuard") g_physics = v != 0;
            else if (key == "bRouteGuard") g_route = v != 0;
            else if (key == "bItemCardGuard") g_cards = v != 0;
            else if (key == "iRouteMilliseconds") g_routeMs = v < 100 ? 100 : (v > 60000 ? 60000 : v);
            else if (key == "iRouteAllMilliseconds") g_routeAllMs = v < 50 ? 50 : (v > 60000 ? 60000 : v);
            else if (key == "bFreezeRecorder") g_recorder = v != 0;
            else if (key == "iFreezeSeconds") g_freezeSecs = v < 6 ? 6 : (v > 300 ? 300 : v);
        }
    }

    // ---- 1. ground guard ------------------------------------------------------------------------------------------------
    template <int N>
    struct GroundGuard {
        static void* thunk(std::uint32_t id) {
            if (auto* form = func(id)) return form;
            static std::atomic<int> n{ 0 };
            if (const int c = ++n; c <= 50) SKSE::log::info("Ground guard: cell {:08X} was asked for and is not there (place {}). Crash avoided ({}).", id, N, c);
            alignas(16) static std::uint8_t notACell[0x800]{};  // form type 0: the caller treats it as "not a cell"; empty all through for the one that then takes it for a land
            return notACell;
        }
        static inline REL::Relocation<decltype(thunk)> func;
    };

    // ---- 2. physics guard -----------------------------------------------------------------------------------------------
    // hkpWorldObject: +10 world, +20 shape, +44 broad phase handle id. hkpWorld: +F8 lock count (while locked, work is queued)
    template <class T>
    T& At(void* p, std::size_t off) { return *reinterpret_cast<T*>(static_cast<std::uint8_t*>(p) + off); }

    struct HkArray {
        void** data;
        std::int32_t size;
        std::int32_t cap;
    };

    std::atomic<int> g_nBody{ 0 }, g_nHandle{ 0 };

    template <int N>
    struct RemoveBatch {
        static void thunk(void* world, void** ents, std::int32_t n) {
            if (world && ents && n > 0 && At<std::int32_t>(world, 0xF8) == 0) {
                int bad = 0;
                for (int i = 0; i < n; ++i) bad += !ents[i] || At<void*>(ents[i], 0x10) != world;
                if (bad) {
                    std::vector<void*> good;
                    good.reserve(n);
                    for (int i = 0; i < n; ++i)
                        if (ents[i] && At<void*>(ents[i], 0x10) == world) good.push_back(ents[i]);
                    if (const int c = ++g_nBody; c <= 100) SKSE::log::info("Physics guard: {} of {} bodies were not in the world they were being taken out of (path {}). Crash avoided ({}).", bad, n, N, c);
                    if (!good.empty()) func(world, good.data(), static_cast<std::int32_t>(good.size()));
                    return;
                }
            }
            func(world, ents, n);
        }
        static inline REL::Relocation<decltype(thunk)> func;
    };

    // second line: a body that says it is in the world, but has no place in the broad phase
    struct BroadPhaseBatch {
        static void thunk(void* bp, HkArray* objs, void* pairsOut) {
            if (objs && objs->data && objs->size > 0) {
                std::vector<void*> good;
                bool bad = false;
                for (int i = 0; i < objs->size; ++i) bad |= !objs->data[i] || At<std::uint32_t>(objs->data[i], 0) == 0;
                if (bad) {
                    good.reserve(objs->size);
                    for (int i = 0; i < objs->size; ++i)
                        if (objs->data[i] && At<std::uint32_t>(objs->data[i], 0) != 0) good.push_back(objs->data[i]);
                    if (const int c = ++g_nHandle; c <= 100) SKSE::log::info("Physics guard: {} of {} bodies had no place in the broad phase. Crash avoided ({}).", objs->size - static_cast<int>(good.size()), objs->size, c);
                    if (good.empty()) return;
                    HkArray a{ good.data(), static_cast<std::int32_t>(good.size()), static_cast<std::int32_t>(good.size() | 0x80000000u) };
                    func(bp, &a, pairsOut);
                    return;
                }
            }
            func(bp, objs, pairsOut);
        }
        static inline REL::Relocation<decltype(thunk)> func;
    };

    bool IsCall(std::uintptr_t a) { return *reinterpret_cast<std::uint8_t*>(a) == 0xE8; }

    template <int N>
    int HookBatch(SKSE::Trampoline& t, std::uint64_t id, std::size_t off) {
        const auto a = REL::ID(id).address() + off;
        if (!IsCall(a)) {
            SKSE::log::warn("Physics guard: {}+{:X} is not the expected call, left alone", id, off);
            return 0;
        }
        RemoveBatch<N>::func = t.write_call<5>(a, RemoveBatch<N>::thunk);
        return 1;
    }

    // ---- 4. route guard -------------------------------------------------------------------------------------------------
    thread_local RE::TESQuest* t_quest = nullptr;
    thread_local ULONGLONG t_until = 0;  // 0 = not inside a guarded search
    thread_local bool t_cut = false;

    double Ms() {
        static const double f = []() { LARGE_INTEGER q; QueryPerformanceFrequency(&q); return 1000.0 / static_cast<double>(q.QuadPart); }();
        LARGE_INTEGER c;
        QueryPerformanceCounter(&c);
        return static_cast<double>(c.QuadPart) * f;
    }

    struct Cost { RE::FormID id; std::string name; int markers = 0, cut = 0; double ms = 0.0; };
    struct Update {
        double spent = 0.0;
        std::vector<Cost> quests;
    };
    thread_local Update* t_update = nullptr;
    std::atomic<int> g_nRoute{ 0 };

    struct CompassUpdate {  // HUDMenu (51612) -> 40515, all tracked quests
        static void thunk(void* player) {
            Update u;
            t_update = &u;
            const double t0 = Ms();
            func(player);
            const double took = Ms() - t0;
            t_update = nullptr;
            if (took < 200.0 || ++g_nRoute > 60) return;
            int markers = 0, cut = 0;
            for (auto& q : u.quests) markers += q.markers, cut += q.cut;
            SKSE::log::info("Route guard: compass update {:.0f} ms, {} markers of {} quests, {} left without a route", took, markers, u.quests.size(), cut);
            std::sort(u.quests.begin(), u.quests.end(), [](const Cost& a, const Cost& b) { return a.ms > b.ms; });
            for (std::size_t i = 0; i < u.quests.size() && i < (g_nRoute <= 5 ? 60u : 5u); ++i) {
                auto& q = u.quests[i];
                SKSE::log::info("    [{:08X}] {}: {} markers, {:.0f} ms, {} without", q.id, q.name, q.markers, q.ms, q.cut);
            }
        }
        static inline REL::Relocation<decltype(thunk)> func;
    };

    struct QuestTargets {  // 40515 -> 25025: which quest it is
        static void thunk(RE::TESQuest* q, void* a, void* b, std::uint8_t c) {
            t_quest = q;
            func(q, a, b, c);
            t_quest = nullptr;
        }
        static inline REL::Relocation<decltype(thunk)> func;
    };

    struct RouteSearch {  // 30658 -> 30932
        static bool thunk(void* s, void* a, void* b, void* c, std::uint32_t d, float e, void* f, std::uint32_t g) {
            auto* q = t_quest;
            auto* u = t_update;
            if (!q || !u) return func(s, a, b, c, d, e, f, g);
            const double t0 = Ms(), left = g_routeAllMs - u->spent;
            // 1.2.2: with the budget gone a marker still gets 3 ms. Most routes are found in less; before, all of them lost their marker.
            t_until = static_cast<ULONGLONG>(t0 + std::max(3.0, std::min(left, static_cast<double>(g_routeMs)))) + 1;
            t_cut = false;
            const bool ok = func(s, a, b, c, d, e, f, g);
            t_until = 0;
            const double took = Ms() - t0;
            u->spent += took;
            if (u->quests.empty() || u->quests.back().id != q->GetFormID()) u->quests.push_back({ q->GetFormID(), q->GetName() });
            auto& k = u->quests.back();
            ++k.markers;
            k.cut += t_cut;
            k.ms += took;
            return ok;
        }
        static inline REL::Relocation<decltype(thunk)> func;
    };

    struct RouteStep {  // 30932 -> 30964. true = finished; +120 = the node it arrived at, null = no route
        static bool thunk(void* s) {
            if (t_until && Ms() > static_cast<double>(t_until)) {
                t_cut = true;
                At<void*>(s, 0x120) = nullptr;
                return true;
            }
            return func(s);
        }
        static inline REL::Relocation<decltype(thunk)> func;
    };

    void InstallRoute(SKSE::Trampoline& t) {
        const auto h = REL::ID(51612).address() + 0x162F;
        const auto q = REL::ID(40515).address() + 0x2D3, a = REL::ID(30658).address() + 0x350, b = REL::ID(30932).address() + 0x393;
        const auto to = [](std::uintptr_t c) { return c + 5 + *reinterpret_cast<std::int32_t*>(c + 1); };
        if (!IsCall(h) || to(h) != REL::ID(40515).address() || !IsCall(q) || !IsCall(a) || !IsCall(b) || to(q) != REL::ID(25025).address() || to(a) != REL::ID(30932).address() || to(b) != REL::ID(30964).address()) {
            SKSE::log::warn("Route guard: the code is not what it should be, left alone");
            return;
        }
        CompassUpdate::func = t.write_call<5>(h, CompassUpdate::thunk);
        QuestTargets::func = t.write_call<5>(q, QuestTargets::thunk);
        RouteSearch::func = t.write_call<5>(a, RouteSearch::thunk);
        RouteStep::func = t.write_call<5>(b, RouteStep::thunk);
        SKSE::log::info("Route guard on ({} ms for one marker, {} ms for all).", g_routeMs, g_routeAllMs);
    }

    // ---- 5. item card guard ------------------------------------------------------------------------------------------------
    // a living extra data list starts with the address of its own class; the player always has one to compare with
    bool Dead(const RE::ExtraDataList* x, std::uintptr_t cls) {
        __try {
            return *reinterpret_cast<const std::uintptr_t*>(x) != cls;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return true;
        }
    }
    void RefreshWindow() {
        SKSE::GetTaskInterface()->AddUITask([]() {
            auto* ui = RE::UI::GetSingleton();
            if (!ui || !ui->IsMenuOpen(RE::ContainerMenu::MENU_NAME)) return;
            auto* player = RE::PlayerCharacter::GetSingleton();
            RE::SendUIMessage::SendInventoryUpdateMessage(player, nullptr);
            auto other = RE::TESObjectREFR::LookupByHandle(RE::ContainerMenu::GetTargetRefHandle());
            if (other) RE::SendUIMessage::SendInventoryUpdateMessage(other.get(), nullptr);
        });
    }
    template <int N>
    struct ItemCardGuard {
        static std::uint64_t thunk(void* card, RE::InventoryEntryData* e, std::uint32_t flag) {
            static int told = 0;
            if (e && e->extraLists) {
                auto* player = RE::PlayerCharacter::GetSingleton();
                const auto cls = *reinterpret_cast<const std::uintptr_t*>(&player->extraList);
                bool dead = false;
                for (auto* x : *e->extraLists)
                    if (x && Dead(x, cls)) dead = true;
                if (dead) {
                    if (told++ < 100) SKSE::log::info("Item card: the extra data of {} was already gone. Left out, list read again.", e->object ? e->object->GetName() : "an item");
                    e->extraLists = nullptr;  // the few bytes of the list head stay behind; what it pointed to is not ours any more
                    RefreshWindow();
                }
            }
            return func(card, e, flag);
        }
        static inline REL::Relocation<decltype(thunk)> func;
    };
    template <int N>
    int HookCard(SKSE::Trampoline& t, std::uint64_t id, std::ptrdiff_t off) {
        const auto a = REL::ID(id).address() + off;
        if (!IsCall(a)) return 0;
        ItemCardGuard<N>::func = t.write_call<5>(a, ItemCardGuard<N>::thunk);
        return 1;
    }
    void InstallCards(SKSE::Trampoline& t) {
        int n = 0;
        n += HookCard<1>(t, 50949, 0x80);
        n += HookCard<2>(t, 51130, 0xB2);  // trade and inventory; Description Framework listens here too, both work in a row
        n += HookCard<3>(t, 51218, 0x35);
        n += HookCard<4>(t, 51458, 0x87);
        n += HookCard<5>(t, 51569, 0x7A);
        n += HookCard<6>(t, 51852, 0x7A);
        SKSE::log::info("Item card guard on ({} of 6 places).", n);
    }

    template <int N>
    int HookGround(SKSE::Trampoline& t, std::uint64_t id, std::ptrdiff_t off) {
        const auto a = REL::ID(id).address() + off;
        const auto to = a + 5 + *reinterpret_cast<const std::int32_t*>(a + 1);
        // call LookupFormByID, and within the next bytes: cmp byte ptr [rax+1Ah], 3Ch
        const auto* c = reinterpret_cast<const std::uint8_t*>(a + 5);
        bool cell = false;
        for (int i = 0; i < 6; ++i) cell |= c[i] == 0x80 && c[i + 1] == 0x78 && c[i + 2] == 0x1A && c[i + 3] == 0x3C;
        if (!IsCall(a) || to != REL::ID(14617).address() || !cell) {
            SKSE::log::warn("Ground guard: {}+{:X} is not the expected call, left alone", id, off);
            return 0;
        }
        GroundGuard<N>::func = t.write_call<5>(a, GroundGuard<N>::thunk);
        return 1;
    }

    void Install() {
        auto& t = SKSE::GetTrampoline();
        if (g_ground) {
            int n = HookGround<1>(t, 41264, 0x44);
            n += HookGround<2>(t, 35100, 0x10);
            n += HookGround<3>(t, 30685, 0x29);
            n += HookGround<4>(t, 32154, 0x2E);
            SKSE::log::info("Ground guard on ({} of 4 places).", n);
        }
        if (g_physics) {
            int n = 0;
            n += HookBatch<1>(t, 64158, 0x77);
            n += HookBatch<2>(t, 61320, 0xB2);
            n += HookBatch<3>(t, 61425, 0x142);
            n += HookBatch<4>(t, 62204, 0x25C);
            n += HookBatch<5>(t, 77837, 0x516);
            n += HookBatch<6>(t, 77911, 0x11A);
            n += HookBatch<7>(t, 77912, 0x137);
            REL::Relocation<std::uintptr_t> vt{ RE::VTABLE_hkp3AxisSweep[0] };
            BroadPhaseBatch::func = vt.write_vfunc(9, BroadPhaseBatch::thunk);
            SKSE::log::info("Physics guard on ({} of 7 places, broad phase).", n);
        }
        if (g_route) InstallRoute(t);
        if (g_cards) InstallCards(t);
    }

    // ---- 3. freeze recorder ---------------------------------------------------------------------------------------------
    struct Seen {
        ULONGLONG tick;
        float x, y, z;
        std::uint32_t cell;
        bool flying, inside;
        float speed;
    };
    constexpr int kSeen = 16;
    Seen g_seen[kSeen]{};
    std::atomic<int> g_seenN{ 0 };
    std::atomic<ULONGLONG> g_beat{ 0 };
    std::atomic<bool> g_loading{ false }, g_inGame{ false };
    DWORD g_mainTid = 0;

    constexpr std::size_t kBuf = 8u << 20;
    char* g_buf = nullptr;
    std::size_t g_len = 0;

    void Put(const char* fmt, ...) {
        if (g_len + 1024 > kBuf) return;
        va_list ap;
        va_start(ap, fmt);
        const int n = _vsnprintf_s(g_buf + g_len, 1023, _TRUNCATE, fmt, ap);
        va_end(ap);
        g_len += n > 0 ? n : std::strlen(g_buf + g_len);
    }

    struct Mod {
        std::uintptr_t base, end;
        char name[64];
    };
    std::vector<Mod> g_mods;

    void ListModules() {
        static HMODULE h[2048];
        DWORD need = 0;
        const HANDLE me = GetCurrentProcess();
        if (!K32EnumProcessModules(me, h, sizeof(h), &need)) return;
        g_mods.clear();
        for (DWORD i = 0; i < need / sizeof(HMODULE) && i < 2048; ++i) {
            MODULEINFO mi{};
            Mod m{};
            if (!K32GetModuleInformation(me, h[i], &mi, sizeof(mi))) continue;
            K32GetModuleBaseNameA(me, h[i], m.name, sizeof(m.name));
            m.base = reinterpret_cast<std::uintptr_t>(mi.lpBaseOfDll);
            m.end = m.base + mi.SizeOfImage;
            g_mods.push_back(m);
        }
    }

    const Mod* Find(std::uintptr_t a) {
        for (auto& m : g_mods)
            if (a >= m.base && a < m.end) return &m;
        return nullptr;
    }

    bool Read(std::uintptr_t a, void* out, std::size_t n) {
        SIZE_T got = 0;
        return a > 0x10000 && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(a), out, n, &got) && got == n;
    }

    // is a the address right after a call instruction?
    bool AfterCall(std::uintptr_t a) {
        std::uint8_t b[7];
        if (!Read(a - 7, b, 7)) return false;
        return b[2] == 0xE8 || (b[5] == 0xFF && (b[6] & 0x38) == 0x10) || (b[4] == 0xFF && (b[5] & 0x38) == 0x10) || (b[1] == 0xFF && (b[2] & 0x38) == 0x10) ||
               (b[0] == 0xFF && (b[1] & 0x38) == 0x10);
    }

    constexpr std::size_t kStack = 48 * 1024;
    alignas(16) std::uint8_t g_stack[kStack];
    std::vector<DWORD> g_tids;

    void OneThread(DWORD tid) {
        const HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
        if (!th) return;
        alignas(16) CONTEXT c{};
        c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        std::size_t n = 0;
        bool ok = false;
        // between Suspend and Resume: system calls and plain copies only, no allocation, no locks
        if (SuspendThread(th) != static_cast<DWORD>(-1)) {
            if (GetThreadContext(th, &c)) {
                ok = true;
                MEMORY_BASIC_INFORMATION mb{};
                if (VirtualQuery(reinterpret_cast<void*>(c.Rsp), &mb, sizeof(mb)) && mb.State == MEM_COMMIT) {
                    const auto top = reinterpret_cast<std::uintptr_t>(mb.BaseAddress) + mb.RegionSize;
                    n = top - c.Rsp;
                    if (n > kStack) n = kStack;
                    SIZE_T got = 0;
                    ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(c.Rsp), g_stack, n, &got);
                    n = got;
                }
            }
            ResumeThread(th);
        }
        CloseHandle(th);
        if (!ok) return;

        const Mod* m = Find(c.Rip);
        Put("\nTHREAD %lu%s  at %s+%llX\n", tid, tid == g_mainTid ? " (MAIN)" : "", m ? m->name : "?", m ? c.Rip - m->base : c.Rip);
        const struct { const char* n; DWORD64 v; } regs[]{ { "rax", c.Rax }, { "rbx", c.Rbx }, { "rcx", c.Rcx }, { "rdx", c.Rdx }, { "rsi", c.Rsi }, { "rdi", c.Rdi }, { "rbp", c.Rbp }, { "r8", c.R8 },
            { "r9", c.R9 }, { "r12", c.R12 }, { "r13", c.R13 }, { "r14", c.R14 }, { "r15", c.R15 } };
        // a lock holds the ID of the thread that owns it in its first four bytes
        auto lock = [&](const char* what, std::uintptr_t v) {
            std::uint32_t d[2];
            if ((v & 3) || !Read(v, d, 8) || !d[0]) return;
            for (DWORD t : g_tids)
                if (t == d[0]) {
                    const Mod* lm = Find(v);
                    Put("   %s -> LOCK %s%s%llX owned by thread %lu%s, count %X\n", what, lm ? lm->name : "", lm ? "+" : "", lm ? v - lm->base : v, t, t == tid ? " (itself)" : (t == g_mainTid ? " (MAIN)" : ""), d[1]);
                    return;
                }
        };
        for (auto& r : regs) lock(r.n, r.v);
        int shown = 0, game = 0;
        for (std::size_t i = 0; i + 8 <= n && shown < 70; i += 8) {
            std::uintptr_t v;
            std::memcpy(&v, g_stack + i, 8);
            const Mod* f = Find(v);
            if (f) {
                if (!AfterCall(v)) continue;
                const bool sky = _stricmp(f->name, "SkyrimSE.exe") == 0;
                game += sky;
                if (!sky && shown > 40 && !game) break;
                Put("   [%05zX] %s+%llX\n", i, f->name, v - f->base);
                ++shown;
            } else if (i < 0x400) {
                char w[16];
                _snprintf_s(w, sizeof(w), _TRUNCATE, "[%05zX]", i);
                lock(w, v);
            }
        }
    }

    double g_vramUsed = 0, g_vramBudget = 0;

    void Record(const wchar_t* path, int pass, double stalled) {
        g_len = 0;
        SYSTEMTIME st;
        GetLocalTime(&st);
        Put("%sPASS %d  %04d-%02d-%02d %02d:%02d:%02d  no frame for %.1f s\n", pass > 1 ? "\n\n==========\n" : "Flight Guard 1.4.0 freeze record\n", pass, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, stalled);
        PROCESS_MEMORY_COUNTERS_EX pm{};
        pm.cb = sizeof(pm);
        K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof(pm));
        FILETIME a, b, k, u;
        GetProcessTimes(GetCurrentProcess(), &a, &b, &k, &u);
        const double cpu = ((static_cast<std::uint64_t>(k.dwHighDateTime) << 32 | k.dwLowDateTime) + (static_cast<std::uint64_t>(u.dwHighDateTime) << 32 | u.dwLowDateTime)) / 1e7;
        Put("Memory %.1f GB, processor time %.1f s, video memory before the freeze %.2f of %.2f GB, loading screen: %s\n", pm.PrivateUsage / 1073741824.0, cpu, g_vramUsed, g_vramBudget, g_loading ? "yes" : "no");
        if (pass == 1) {
            Put("Last seconds before the freeze:\n");
            const int e = g_seenN;
            for (int i = e > kSeen ? e - kSeen : 0; i < e; ++i) {
                const auto& s = g_seen[i % kSeen];
                Put("   -%.0f s  %.0f, %.0f, %.0f  cell %08X%s  %.0f units/s%s\n", (GetTickCount64() - s.tick) / 1000.0, s.x, s.y, s.z, s.cell, s.inside ? " (inside)" : "", s.speed, s.flying ? "  in the air" : "");
            }
        }
        ListModules();
        const auto exe = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
        Put("Skyrim base %llX\n", exe);
        g_tids.clear();
        const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            THREADENTRY32 te{};
            te.dwSize = sizeof(te);
            for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
                if (te.th32OwnerProcessID == GetCurrentProcessId() && te.th32ThreadID != GetCurrentThreadId() && g_tids.size() < g_tids.capacity()) g_tids.push_back(te.th32ThreadID);
            CloseHandle(snap);
        }
        OneThread(g_mainTid);
        for (DWORD t : g_tids)
            if (t != g_mainTid) OneThread(t);
        const HANDLE f = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            DWORD w = 0;
            WriteFile(f, g_buf, static_cast<DWORD>(g_len), &w, nullptr);
            CloseHandle(f);
        }
    }

    HWND GameWindow() {
        HWND found = nullptr;
        EnumWindows([](HWND h, LPARAM p) -> BOOL {
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            wchar_t cls[64]{};
            GetClassNameW(h, cls, 63);
            if (pid == GetCurrentProcessId() && std::wcscmp(cls, L"Skyrim Special Edition") == 0) {
                *reinterpret_cast<HWND*>(p) = h;
                return FALSE;
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&found));
        return found;
    }

    // main thread, about once a second
    void Beat() {
        g_beat = GetTickCount64();
        g_mainTid = GetCurrentThreadId();
        auto* p = RE::PlayerCharacter::GetSingleton();
        if (!p) return;
        const int n = g_seenN;
        auto& s = g_seen[n % kSeen];
        const auto pos = p->GetPosition();
        auto* c = p->GetParentCell();
        const Seen* last = n > 0 ? &g_seen[(n - 1) % kSeen] : nullptr;
        const ULONGLONG now = GetTickCount64();
        float speed = 0.0f;
        if (last && now > last->tick) {
            const float dx = pos.x - last->x, dy = pos.y - last->y, dz = pos.z - last->z;
            speed = std::sqrt(dx * dx + dy * dy + dz * dz) * 1000.0f / static_cast<float>(now - last->tick);
        }
        s = { now, pos.x, pos.y, pos.z, c ? c->GetFormID() : 0u, p->IsInMidair(), c && c->IsInteriorCell(), speed };
        g_seenN = n + 1;
    }

    void Watch(std::wstring dir) {
        g_buf = static_cast<char*>(VirtualAlloc(nullptr, kBuf, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!g_buf) return;
        g_mods.reserve(2048);
        g_tids.reserve(4096);
        IDXGIAdapter3* ad = nullptr;
        IDXGIFactory1* fac = nullptr;
        if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&fac)))) {
            IDXGIAdapter1* a1 = nullptr;
            if (SUCCEEDED(fac->EnumAdapters1(0, &a1))) {
                a1->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&ad));
                a1->Release();
            }
        }
        HWND wnd = nullptr;
        static std::atomic<bool> queued{ false };
        int passes = 0;
        wchar_t path[600]{};
        ULONGLONG frozenAt = 0;
        for (int n = 0;; ++n) {
            Sleep(1000);
            if (!g_inGame) continue;
            const ULONGLONG beat = g_beat;
            const double stalled = beat ? (GetTickCount64() - beat) / 1000.0 : 0.0;
            if (stalled < 3.0) {
                if (passes) {
                    SKSE::log::info("The game came back after {:.0f} s.", (beat - frozenAt) / 1000.0);
                    passes = 0;
                }
                if (!queued) {
                    if (auto* t = SKSE::GetTaskInterface()) {
                        queued = true;
                        t->AddTask([]() {
                            queued = false;
                            Beat();
                        });
                    }
                }
                if (ad && n % 5 == 0) {
                    DXGI_QUERY_VIDEO_MEMORY_INFO vi{};
                    if (SUCCEEDED(ad->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vi))) {
                        g_vramUsed = vi.CurrentUsage / 1073741824.0;
                        g_vramBudget = vi.Budget / 1073741824.0;
                    }
                }
                continue;
            }
            const double limit = g_loading ? 90.0 : static_cast<double>(g_freezeSecs);
            if (!wnd || !IsWindow(wnd)) wnd = GameWindow();
            if (!wnd) continue;
            // 1.2.1: Windows calls a window "not responding" late (four stalls of 28 Dec 2026 were first seen at their very end, after
            // 19 s). With the game in front, 8 s without a frame is enough, and a look every 3 s shows what the time goes into.
            const bool front = GetForegroundWindow() == wnd, hung = IsHungAppWindow(wnd);
            if (passes >= 5 || stalled < (front && !g_loading ? 8.0 : limit) + passes * 3.0) continue;
            if (!front && !hung) continue;  // paused in the background
            SKSE::log::info("No frame for {:.1f} s, window in front: {}, not responding: {}, loading: {}", stalled, front, hung, g_loading.load());
            if (!passes) {
                frozenAt = beat;
                SYSTEMTIME st;
                GetLocalTime(&st);
                _snwprintf_s(path, _TRUNCATE, L"%s\\freeze-%04d-%02d-%02d-%02d-%02d-%02d.log", dir.c_str(), st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
            }
            Record(path, ++passes, stalled);
        }
    }

    class MenuSink : public RE::BSTEventSink<RE::MenuOpenCloseEvent> {
    public:
        RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* e, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override {
            if (e && e->menuName == RE::LoadingMenu::MENU_NAME) {
                g_beat = GetTickCount64();  // 1.3.1: the clock starts anew; before, every loading screen over 10 s was written down as a freeze when it closed
                g_loading = e->opening;
            }
            return RE::BSEventNotifyControl::kContinue;
        }
        static MenuSink* Get() {
            static MenuSink s;
            return &s;
        }
    };

    void OnMessage(SKSE::MessagingInterface::Message* m) {
        if (!m) return;
        if (m->type == SKSE::MessagingInterface::kDataLoaded && g_recorder) {
            if (auto* ui = RE::UI::GetSingleton()) ui->AddEventSink<RE::MenuOpenCloseEvent>(MenuSink::Get());
            if (auto dir = SKSE::log::log_directory()) {
                std::thread(Watch, dir->wstring()).detach();
                SKSE::log::info("Freeze recorder on ({} s).", g_freezeSecs);
            }
        }
        if (m->type == SKSE::MessagingInterface::kPostLoadGame || m->type == SKSE::MessagingInterface::kNewGame) {
            g_beat = GetTickCount64();
            g_inGame = true;
        }
    }
}

SKSEPluginLoad(const SKSE::LoadInterface* skse) {
    SKSE::Init(skse);
    SKSE::log::info("Flight Guard 1.4.0 loaded.");
    if (REL::Module::get().version() != REL::Version(1, 7, 104, 0)) {
        SKSE::log::warn("Made for Skyrim 1.7.104 only. Doing nothing.");
        return true;
    }
    ReadIni();
    SKSE::AllocTrampoline(14 * 24 + 64);
    Install();
    SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
    return true;
}
