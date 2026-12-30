// Proving Ground 1.0.0 - SKSE plugin for Skyrim AE 1.7.104. Author: shazarburnt.
//
// A test bench for the other plugins of this repository. It plays the situations they are made for inside the real game with the real mod
// list, measures what happens, writes PASS / FAIL lines to ProvingGround.log and closes the game.
//
// It does nothing at all unless a file ProvingGround.run lies in the SKSE log folder. That file is used up by one start of the game.
//   save=<name of the save to load, without .ess>
//   tests=water,gate,doors,closed,console,items,cell,bodies,dragon,stalls
// While it runs nothing can be saved (the game's one save function answers "no"), the sound is off, and the End key stops it at once.
#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <coroutine>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "Items.h"
#undef GetObject

namespace {
    using Clock = std::chrono::steady_clock;
    const auto g_t0 = Clock::now();
    double Now() { return std::chrono::duration<double>(Clock::now() - g_t0).count(); }

    std::map<std::string, std::string> g_run;
    std::atomic<bool> g_loaded{ false }, g_queued{ false }, g_quit{ false };
    std::atomic<double> g_beat{ 0.0 };
    double g_maxGap = 0.0, g_lastTick = 0.0;
    int g_frames = 0, g_pass = 0, g_fail = 0, g_boxes = 0;
    float g_yaw = 0.0f;
    bool g_walk = false, g_low = false;

    template <class... A>
    void Note(std::format_string<A...> f, A&&... a) {
        SKSE::log::info("     {}", std::format(f, std::forward<A>(a)...));
        spdlog::default_logger()->flush();
    }
    void Result(bool ok, const std::string& mod, const std::string& what) {
        (ok ? g_pass : g_fail)++;
        SKSE::log::info("{} | {} | {}", ok ? "PASS" : "FAIL", mod, what);
        spdlog::default_logger()->flush();
    }

    // ---- tests are written as one straight story: co_yield 2.0 = go on in two seconds
    struct Story {
        struct promise_type {
            double until = 0.0;
            Story get_return_object() { return { std::coroutine_handle<promise_type>::from_promise(*this) }; }
            std::suspend_always initial_suspend() noexcept { return {}; }
            std::suspend_always final_suspend() noexcept { return {}; }
            std::suspend_always yield_value(double s) noexcept {
                until = Now() + s;
                return {};
            }
            void return_void() {}
            void unhandled_exception() { SKSE::log::error("a test threw"); }
        };
        std::coroutine_handle<promise_type> h;
    };

    RE::PlayerCharacter* Player() { return RE::PlayerCharacter::GetSingleton(); }
    bool Loading() {
        auto* ui = RE::UI::GetSingleton();
        return !ui || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME) || ui->IsMenuOpen(RE::MainMenu::MENU_NAME);
    }
    bool Settled() {
        auto* p = Player();
        return !Loading() && p && p->Is3DLoaded() && p->GetParentCell() && p->GetParentCell()->IsAttached();
    }
    template <class T>
    T* Form(RE::FormID id, const char* file) { return RE::TESDataHandler::GetSingleton()->LookupForm<T>(id, file); }

    void MoveTo(RE::TESObjectREFR* a, RE::TESObjectCELL* cell, RE::TESWorldSpace* ws, const RE::NiPoint3& pos, float yaw) {
        using func_t = void (*)(RE::TESObjectREFR*, const RE::ObjectRefHandle&, RE::TESObjectCELL*, RE::TESWorldSpace*, const RE::NiPoint3&, const RE::NiPoint3&);
        static REL::Relocation<func_t> func{ RELOCATION_ID(56227, 56626) };
        const RE::ObjectRefHandle none{};
        const RE::NiPoint3 rot{ 0.0f, 0.0f, yaw };
        func(a, none, cell, ws, pos, rot);
    }
    void Face(float yaw) {
        g_yaw = yaw;
        Player()->SetHeading(yaw);
        Player()->SetLooking(0.0f);
    }
    void Walk(bool on) {
        g_walk = on;
        if (auto* c = RE::PlayerControls::GetSingleton()) c->data.autoMove = on;
    }

#define GO(cell, ws, pos, yaw)                                                       \
    {                                                                                \
        MoveTo(Player(), cell, ws, pos, yaw);                                        \
        co_yield 1.5;                                                                \
        for (int i_ = 0; i_ < 180 && !Settled(); ++i_) co_yield 0.5;                 \
        co_yield 2.0;                                                                \
        Face(yaw);                                                                   \
    }
#define WALK(yaw, sec) \
    {                  \
        Face(yaw);     \
        co_yield 0.2;  \
        Walk(true);    \
        co_yield sec;  \
        Walk(false);   \
        co_yield 0.4;  \
    }

    std::string At(const RE::NiPoint3& p) { return std::format("{:.0f}, {:.0f}, {:.0f}", p.x, p.y, p.z); }
    std::string Model(RE::TESObjectREFR* r) {
        auto* b = r ? r->GetBaseObject() : nullptr;
        auto* m = b ? b->As<RE::TESModel>() : nullptr;
        return std::format("[{:08X}] {}", b ? b->GetFormID() : 0, m && m->GetModel() ? m->GetModel() : "");
    }

    // ---- Water Is Water: what the soap itself reads ---------------------------------------------------------------------------
    RE::TESGlobal* SoapGlobal() {
        for (auto* a : RE::TESDataHandler::GetSingleton()->GetFormArray<RE::AlchemyItem>()) {
            auto* f = a ? a->GetFile(0) : nullptr;
            if (!f || _stricmp(f->fileName, "Keep It Clean.esp") != 0) continue;
            for (auto* e : a->effects)
                for (auto* c = e ? e->conditions.head : nullptr; c; c = c->next)
                    if (c->data.functionData.function.get() == RE::FUNCTION_DATA::FunctionID::kGetGlobalValue)
                        if (auto* g = static_cast<RE::TESGlobal*>(c->data.functionData.params[0]); g && g->GetFormID() >= 0xFF000000) return g;
        }
        return nullptr;
    }
    struct Spot {
        const char* name;
        const char* file;  // of the cell, nullptr = Tamriel
        RE::FormID cell;
        RE::NiPoint3 at;
        float start;
    };
    Story Water() {
        const Spot spots[]{
            { "Blue Palace courtyard fountain", nullptr, 0, { -52925, 101521, -8778 }, 430 },
            { "Hall of Heroes fountain (museum)", "LegacyoftheDragonborn.esm", 0x125EE6, { -6079, -1387, -258 }, 330 },
            { "Temple of Kynareth pool", "Skyrim.esm", 0x165A7, { 224, 256, 32 }, 330 },
            { "Proudspire Manor fountain", "Skyrim.esm", 0x16A06, { -865, -576, 0 }, 300 },
            { "Temple of the Divines fountain", "Skyrim.esm", 0x16A02, { 2258, -126, -384 }, 300 },
            { "Temple of Dibella pool", "Skyrim.esm", 0x3EA9D, { -1872, 2624, -592 }, 480 },
            { "Gildergreen water, Whiterun", nullptr, 0, { 24936, -1520, -2656 }, 600 },
            { "Hot spring", nullptr, 0, { 126258, 4604, -11848 }, 300 },
        };
        auto* soap = SoapGlobal();
        auto* dirt = Form<RE::TESGlobal>(0x86A, "Dirt and Blood - Dynamic Visuals.esp");
        Note("soap condition {}, Dirt and Blood {}", soap ? "found" : "NOT found", dirt ? std::format("water required = {:.0f}", dirt->value) : "not here");
        if (!soap) {
            Result(false, "Water Is Water", "the soaps do not read the plugin's answer");
            co_return;
        }
        auto* tamriel = RE::TESForm::LookupByID<RE::TESWorldSpace>(0x3C);
        for (auto& s : spots) {
            auto* cell = s.file ? Form<RE::TESObjectCELL>(s.cell, s.file) : nullptr;
            if (s.file && !cell) {
                Note("{}: cell not here", s.name);
                continue;
            }
            int near_ = 0, yes = 0, things = 0;
            for (int d = 0; d < 4; ++d) {
                const float a = 0.4f + d * 1.5708f;
                RE::NiPoint3 from = s.at + RE::NiPoint3{ -std::sin(a) * s.start, -std::cos(a) * s.start, 60.0f };
                if (d == 0) GO(cell, cell ? nullptr : tamriel, from, a)
                else GO(cell, cell ? nullptr : tamriel, from, a)
                if (auto* c = RE::PlayerControls::GetSingleton()) c->data.running = false;
                WALK(a, 4.5)
                co_yield 1.8;
                const auto p = Player()->GetPosition();
                if (!d)
                    RE::TES::GetSingleton()->ForEachReferenceInRange(Player(), 700.0f, [&](RE::TESObjectREFR* r) {
                        const auto m = r && !r->IsDisabled() ? Model(r) : std::string();
                        if (m.find("ountain") != std::string::npos || m.find("ater1024") != std::string::npos || m.find("ool") != std::string::npos) {
                            if (++things <= 6) Note("  here: [{:08X}] {} at {}, scale {:.2f}", r->GetFormID(), m, At(r->GetPosition()), r->GetScale());
                        }
                        return RE::BSContainer::ForEachResult::kContinue;
                    });
                const float dist = std::hypot(p.x - s.at.x, p.y - s.at.y);
                const bool ok = soap->value == 1.0f && (!dirt || dirt->value == 0.0f);
                const bool counts = dist < s.start * 0.93f && std::abs(p.z - s.at.z) < 220.0f;
                if (counts) ++near_, yes += ok;
                Note("{} side {}: walked up to {:.0f} from its middle (height {:+.0f}): washing {}{}", s.name, d, dist, p.z - s.at.z, ok ? "works" : "refused", counts ? "" : "  (did not get there, not counted)");
            }
            Result(near_ > 0 && yes == near_, "Water Is Water", std::format("{}: {} of {} sides", s.name, yes, near_));
        }
        // dry places must stay dry
        struct Dry { const char* name; RE::FormID cell; RE::NiPoint3 at; };
        for (auto& s : { Dry{ "Sleeping Giant Inn", 0x133C6, {} }, Dry{ "Breezehome", 0x165A8, {} }, Dry{ "Whiterun, stables road", 0, { 19000, -8000, -3500 } } }) {
            if (s.cell) {
                Player()->CenterOnCell(RE::TESForm::LookupByID<RE::TESObjectCELL>(s.cell));
                co_yield 2.0;
                for (int i = 0; i < 180 && !Settled(); ++i) co_yield 0.5;
                co_yield 3.0;
            } else {
                float land = 0.0f;
                GO(nullptr, tamriel, s.at, 0.0f)
                if (RE::TES::GetSingleton()->GetLandHeight(Player()->GetPosition(), land)) static_cast<RE::TESObjectREFR*>(Player())->SetPosition(RE::NiPoint3{ s.at.x, s.at.y, land + 30.0f });
                co_yield 3.0;
            }
            Result(soap->value == 0.0f, "Water Is Water", std::format("{} at {}: {}", s.name, At(Player()->GetPosition()), soap->value == 0.0f ? "dry, as it should be" : "called water"));
        }
    }

    // ---- Open City Keeper ---------------------------------------------------------------------------------------------------
    Story Gate() {
        auto* tamriel = RE::TESForm::LookupByID<RE::TESWorldSpace>(0x3C);
        const RE::NiPoint3 mid{ -173272.0f, 5441.0f, -3337.0f };
        const float turn = 4.5f;
        const RE::NiPoint3 fwd{ std::sin(turn), std::cos(turn), 0.0f };
        const auto side = [&](const RE::NiPoint3& p) { return (p.x - mid.x) * fwd.x + (p.y - mid.y) * fwd.y; };
        for (int dir = 0; dir < 2; ++dir) {
            const float s = dir ? 1.0f : -1.0f;  // start on this side of the gate
            const float yaw = dir ? turn + 3.14159f : turn;
            GO(nullptr, tamriel, mid + fwd * (s * 380.0f) + (RE::NiPoint3{ 0, 0, 60 }), yaw)
            auto* gate = RE::TESForm::LookupByID<RE::TESObjectREFR>(0x1C389);
            if (!gate || !gate->Is3DLoaded()) {
                Result(false, "Open City Keeper", "Markarth gate: not loaded");
                co_return;
            }
            if (!dir) {
                const auto m = Model(gate);
                Result(m.find("OpenCityKeeper") != std::string::npos, "Open City Keeper", "Markarth gate is " + m);
                Note("gate at {}, turned {:.2f}, locked {}", At(gate->GetPosition()), gate->GetAngleZ(), gate->IsLocked());
            }
            // closed: must hold
            RE::BGSOpenCloseForm::SetOpenState(gate, false, false);
            co_yield 5.0;
            GO(nullptr, tamriel, mid + fwd * (s * 380.0f) + (RE::NiPoint3{ 0, 0, 60 }), yaw)
            Note("start {}, {:.0f} from the gate", At(Player()->GetPosition()), side(Player()->GetPosition()));
            WALK(yaw, 4.0)
            const float shut = side(Player()->GetPosition());
            Result(shut * s > 0.0f, "Open City Keeper", std::format("Markarth gate shut, from {}: stopped at {:.0f}", dir ? "inside" : "outside", shut));
            // opened the way a player does it
            GO(nullptr, tamriel, mid + fwd * (s * 380.0f) + (RE::NiPoint3{ 0, 0, 60 }), yaw)
            gate->ActivateRef(Player(), 0, nullptr, 1, false);
            co_yield 6.0;
            const auto st = static_cast<int>(RE::BGSOpenCloseForm::GetOpenState(gate));
            WALK(yaw, 4.0)
            const float open = side(Player()->GetPosition());
            Result(open * s < -100.0f, "Open City Keeper", std::format("Markarth gate opened by hand (state {}), from {}: walked from {:.0f} to {:.0f} at {}", st, dir ? "inside" : "outside", s * 380.0f, open, At(Player()->GetPosition())));
            RE::BGSOpenCloseForm::SetOpenState(gate, false, false);
            co_yield 2.0;
        }
    }

    Story Doors() {
        std::ifstream f("Data/SKSE/Plugins/OpenCityKeeper_Doors.txt");
        std::string line;
        std::vector<std::string> lines;
        while (std::getline(f, line))
            if (!line.empty() && line[0] != ';' && line[0] != '-') lines.push_back(line);
        for (auto& l : lines) {
            const auto a = l.find('|'), b = l.find('|', a + 1);
            auto* door = Form<RE::TESObjectREFR>(static_cast<RE::FormID>(std::strtoul(l.substr(a + 1, b - a - 1).c_str(), nullptr, 16)), l.substr(0, a).c_str());
            auto* t = door ? door->extraList.GetByType<RE::ExtraTeleport>() : nullptr;
            auto to = t && t->teleportData ? t->teleportData->linkedDoor.get() : RE::NiPointer<RE::TESObjectREFR>();
            auto* cell = to ? to->GetParentCell() : nullptr;
            if (!cell) {
                Result(false, "Open City Keeper", "arrival " + l.substr(0, b) + ": no inside door found");
                continue;
            }
            const auto pos = t->teleportData->position;
            const float yaw = t->teleportData->rotation.z;
            GO(cell, nullptr, pos, yaw)
            const auto p0 = Player()->GetPosition();
            float best = 0.0f;
            for (int d = 0; d < 4 && best < 90.0f; ++d) {
                const auto p = Player()->GetPosition();
                WALK(yaw + d * 1.5708f, 1.2)
                best = std::max(best, std::hypot(Player()->GetPosition().x - p.x, Player()->GetPosition().y - p.y));
            }
            const float drop = p0.z - pos.z, d = to->GetPosition().GetDistance(pos);
            Result(std::abs(drop) < 80.0f && best >= 90.0f && d < 400.0f, "Open City Keeper", std::format("arrival in {}: floor {:+.0f}, can walk {:.0f}, {:.0f} from the door", cell->GetName(), drop, best, d));
        }
    }

    Story Closed() {
        struct City { const char* name; RE::FormID world; RE::NiPoint3 at; };
        for (auto id : { 0x16D71u, 0x37EDFu, 0x1691Du }) {
            auto* w = RE::TESForm::LookupByID<RE::TESWorldSpace>(id);
            // the city's own centre marker = the middle of its map
            static const std::map<RE::FormID, RE::NiPoint3> at{ { 0x1A26F, { 21500, -7300, -3400 } }, { 0x16BB4, { 173500, -92500, 11200 } }, { 0x1691D, { 134500, 34500, -12300 } }, { 0x16D71, { -174500, 5100, -3000 } }, { 0x37EDF, { -66000, 104500, -8200 } } };
            MoveTo(Player(), nullptr, w, at.at(id), 0.0f);
            co_yield 2.0;
            bool was = false, back = false;
            double t = Now();
            while (Now() - t < 90.0) {
                auto* now = Player()->GetWorldspace();
                if (now && now->GetFormID() == id) was = true;
                if (was && now && now->GetFormID() == 0x3C && Settled()) {
                    back = true;
                    break;
                }
                co_yield 0.25;
            }
            Result(was && back, "Open City Keeper", std::format("closed copy of {}: {} after {:.0f} s", w->GetName(), !was ? "never got in" : back ? "brought back to the open city" : "left in there", Now() - t));
            co_yield 3.0;
        }
    }

    // ---- Console Keeper -------------------------------------------------------------------------------------------------------
    Story Console() {
        auto* log = RE::ConsoleLog::GetSingleton();
        int ok = 0;
        double worst = 0.0, sum = 0.0;
        for (int i = 0; i < 20; ++i) {
            log->buffer = "proving ground: this text got stuck\n";  // the state a lost message leaves behind
            const double t = Now();
            while (!log->buffer.empty() && Now() - t < 5.0) co_yield 0.02;
            const double s = Now() - t;
            if (log->buffer.empty()) ++ok, sum += s, worst = std::max(worst, s);
            co_yield 0.3;
        }
        Result(ok == 20, "Console Keeper", std::format("silent console: {} of 20 times speaking again, {:.2f} s on average, {:.2f} s at worst", ok, ok ? sum / ok : 0.0, worst));
        RE::Console::ExecuteCommand("help \"iron sword\" 4 weap");
        co_yield 2.0;
        Result(std::string(log->lastMessage).size() > 2, "Console Keeper", std::format("help answers: \"{:.80}\"", std::string(log->lastMessage)));
    }

    // ---- Quest Order Keeper: pick up quest items of quests that have not begun ----------------------------------------------------
    Story Items() {
        std::set<RE::TESQuest*> seen;
        int held = 0, pushed = 0, kept = 0, begun = 0, tried = 0;
        for (auto& r : items::kRow) {
            if (tried >= 60) break;
            auto* itf = RE::TESDataHandler::GetSingleton()->LookupForm(r.item, items::kFile[r.itemFile]);
            auto* it = itf && itf->IsBoundObject() ? static_cast<RE::TESBoundObject*>(itf) : nullptr;
            auto* q = Form<RE::TESQuest>(r.quest, items::kFile[r.questFile]);
            if (!it || !q || q->IsCompleted() || q->currentStage != 0 || !it->GetName() || !*it->GetName() || !seen.insert(q).second) continue;
            const auto have = Player()->GetInventoryCounts([&](RE::TESBoundObject& o) { return &o == it; });
            if (have.contains(it)) continue;
            ++tried;
            std::size_t goals = 0;
            for (auto* o : q->objectives) goals += o != nullptr;
            Player()->AddObjectToContainer(it, nullptr, 1, nullptr);
            co_yield 2.0;
            bool lock = false;
            for (auto& [o, d] : Player()->GetInventory([&](RE::TESBoundObject& x) { return &x == it; }))
                if (d.second && d.second->IsQuestObject()) lock = true;
            const auto stage = q->currentStage;
            int skipped = 0;
            for (auto* o : q->objectives)
                if (o && o->index && o->index < stage && o->state == RE::QUEST_OBJECTIVE_STATE::kDormant) ++skipped;
            Note("{} ({}) -> {}: stage {}, {} goals skipped, {}", it->GetName(), items::kFile[r.itemFile], q->GetFullName() && *q->GetFullName() ? q->GetFullName() : q->GetFormEditorID(), stage, skipped, lock ? "cannot be dropped" : "free");
            if (!stage) ++held;
            else if (skipped >= 2) ++pushed;
            else ++begun;
            kept += lock;
            Player()->RemoveItem(it, 1, RE::ITEM_REMOVE_REASON::kRemove, nullptr, nullptr);
            co_yield 0.3;
        }
        Result(tried > 0 && pushed == 0, "Quest Order Keeper", std::format("{} quest items picked up early: {} quests untouched, {} begun properly, {} pushed ahead; {} items locked", tried, held, begun, pushed, kept));
    }

    // ---- Quest Order Keeper: a step held back comes when the quest is there, and until then the item stays ---------------------------
    Story Release() {
        struct Case { std::uint32_t quest, item; std::uint16_t before, stage; };
        const Case cases[]{ { 0x070021B6, 0x07000D62, 30, 200 }, { 0xFE01F89E, 0xFE01F80A, 30, 40 }, { 0xFE042A5E, 0xFE042807, 60, 63 }, { 0x060038DB, 0x0600088F, 2, 3 }, { 0xFE027823, 0xFE027804, 70, 300 } };
        static REL::Relocation<bool (*)(RE::TESQuest*, std::uint16_t)> done{ REL::ID(25011) };
        using ask_t = bool (*)(RE::InventoryEntryData*);
        const auto at = REL::Relocation<std::uintptr_t>(REL::ID(51857), 0x34).address();
        const auto ask = reinterpret_cast<ask_t>(at + 5 + *reinterpret_cast<const std::int32_t*>(at + 1));  // what the drop key asks
        const auto locked = [&](RE::TESBoundObject* o) {
            for (auto& [x, d] : Player()->GetInventory([&](RE::TESBoundObject& y) { return &y == o; }))
                if (d.first > 0 && d.second) return ask(d.second.get());
            return false;
        };
        auto* dagger = RE::TESForm::LookupByID<RE::TESBoundObject>(0x1397E);
        Player()->AddObjectToContainer(dagger, nullptr, 1, nullptr);
        co_yield 1.0;
        Result(!locked(dagger), "Quest Order Keeper", "an iron dagger can be dropped");
        using stage_t = bool (*)(RE::TESQuest*, std::uint16_t);
        static REL::Relocation<stage_t> set{ REL::ID(25004) };
        for (auto& c : cases) {
            auto* q = RE::TESForm::LookupByID<RE::TESQuest>(c.quest);
            auto* f = RE::TESForm::LookupByID(c.item);
            auto* it = f && f->IsBoundObject() ? static_cast<RE::TESBoundObject*>(f) : nullptr;
            if (!q || !it || q->currentStage != 0) {
                Note("{:08X}: not usable for this test", c.quest);
                continue;
            }
            const std::string name = q->GetFullName() && *q->GetFullName() ? q->GetFullName() : q->GetFormEditorID();
            Player()->AddObjectToContainer(it, nullptr, 1, nullptr);
            co_yield 2.5;
            const bool held = !done(q, c.stage), kept = locked(it);
            if (!q->IsRunning()) q->Start();
            co_yield 2.0;
            set(q, c.before);
            const double t = Now();
            while (Now() - t < 20.0 && !done(q, c.stage)) co_yield 0.5;
            const bool came = done(q, c.stage);
            const auto left = Player()->GetInventoryCounts([&](RE::TESBoundObject& o) { return &o == it; });
            Note("{}: running {}, stage {} done {}, stage now {}, still carried {}", name, q->IsRunning(), c.before, done(q, c.before), q->currentStage, left.contains(it) ? left.at(it) : 0);
            Result(held && kept && came, "Quest Order Keeper", std::format("{} / {}: {}, {}, step {} {} {:.1f} s after step {}", name, it->GetName(), held ? "held back" : "NOT held back", kept ? "cannot be dropped" : "CAN be dropped", c.stage, came ? "came" : "did NOT come", Now() - t, c.before));
        }
    }

    // ---- Flight Guard: "you entered cell X" when X is gone ------------------------------------------------------------------------
    Story Cell() {
        auto* src = Player()->AsBGSActorCellEventSource();
        const auto h = Player()->GetHandle();
        Note("next: 200 messages about cells that do not exist. If the log ends here the guard failed.");
        for (int i = 0; i < 200; ++i) {
            RE::BGSActorCellEvent e;
            std::memset(&e, 0, sizeof(e));
            const std::uint32_t raw = h.native_handle();
            std::memcpy(&e, &raw, 4);
            e.cellID = 0xFEFFF000u + i;
            e.flags = RE::BGSActorCellEvent::CellFlag::kEnter;
            src->SendEvent(&e);
            if (i % 20 == 0) co_yield 0.1;
        }
        co_yield 2.0;
        Result(true, "Flight Guard", "200 cells gone while entering them: the game goes on");
    }

    // ---- Fallen Remain -------------------------------------------------------------------------------------------------------------
    Story Bodies() {
        auto* tamriel = RE::TESForm::LookupByID<RE::TESWorldSpace>(0x3C);
        GO(nullptr, tamriel, (RE::NiPoint3{ 19000, -8000, -3500 }), 0.0f)
        float land = 0.0f;
        if (RE::TES::GetSingleton()->GetLandHeight(Player()->GetPosition(), land)) static_cast<RE::TESObjectREFR*>(Player())->SetPosition(RE::NiPoint3{ 19000, -8000, land + 30.0f });
        co_yield 3.0;
        auto* hen = RE::TESForm::LookupByID<RE::TESNPC>(0xA91A0);
        if (!hen) {
            Result(false, "Fallen Remain", "no chicken in this game");
            co_return;
        }
        std::vector<RE::ObjectRefHandle> all;
        const auto count = [&]() {
            int n = 0;
            for (auto& x : all)
                if (auto r = x.get(); r && !r->IsDisabled() && !r->IsMarkedForDeletion()) ++n;
            return n;
        };
        const auto place = [&](int i) {
            if (auto r = Player()->PlaceObjectAtMe(hen, false)) {
                const float a = i * 0.7f, d = 250.0f + i * 12.0f;
                r->SetPosition(Player()->GetPosition() + RE::NiPoint3{ std::sin(a) * d, std::cos(a) * d, 40.0f });
                all.push_back(r->GetHandle());
            }
        };
        for (int i = 0; i < 40; ++i) {
            place(i);
            co_yield 0.15;
        }
        co_yield 4.0;
        for (auto& x : all)
            if (auto r = x.get())
                if (auto* a = r->As<RE::Actor>()) a->KillImmediate();
        co_yield 60.0;
        const int with = count();
        Note("with the plugin: {} of {} bodies after 60 s", with, all.size());
        // one falls through the ground
        if (auto r = all.front().get()) {
            const auto p = r->GetPosition();
            r->SetPosition(p + RE::NiPoint3{ 0, 0, -1500.0f });
            co_yield 8.0;
            const auto q = r->GetPosition();
            Result(q.z > p.z - 300.0f, "Fallen Remain", std::format("body pushed 1500 under the ground: now {:+.0f}", q.z - p.z));
        }
        g_low = true;  // the game's own numbers, held there: does this test measure anything?
        co_yield 60.0;
        const int without = count();
        g_low = false;
        Result(with == static_cast<int>(all.size()) && without < with, "Fallen Remain", std::format("40 defeated: {} stay with the plugin, {} with the game's own numbers", with, without));
        for (auto& x : all)
            if (auto r = x.get()) r->Disable();
    }

    Story Dragon() {
        auto* tamriel = RE::TESForm::LookupByID<RE::TESWorldSpace>(0x3C);
        auto* cal = RE::Calendar::GetSingleton();
        const RE::FormID id = 0x61067;  // Northwind Summit
        const auto state = [&]() {
            auto* a = RE::TESForm::LookupByID<RE::Actor>(id);
            auto* c = a ? a->GetParentCell() : nullptr;
            if (!a) return std::string("not in memory");
            using due_t = bool (*)(RE::Actor*, std::uint32_t, bool);
            static REL::Relocation<due_t> due{ REL::ID(37730) };
            const auto hour = static_cast<std::uint32_t>(cal->gameDaysPassed->value * 24.0f);
            const auto* raw = reinterpret_cast<const std::uint8_t*>(a);
            return std::format("{}, cell {:08X}, {}, marks {:02X}, last seen hour {}, now {}, clock run out: {}", a->IsDead() ? "dead" : "alive", c ? c->GetFormID() : 0, At(a->GetPosition()), raw[0x18],
                *reinterpret_cast<const std::uint32_t*>(raw + 0x264), hour, due(a, hour, true));
        };
        GO(nullptr, tamriel, (RE::NiPoint3{ 126258, 4604, -11700 }), 0.0f)
        co_yield 5.0;
        Note("Northwind Summit before: {}", state());
        auto* a = RE::TESForm::LookupByID<RE::Actor>(id);
        const bool hidden = a && a->GetParentCell() && a->GetParentCell()->GetFormID() == 0x1037E7;
        cal->rawDaysPassed += 60.0f;
        cal->midnightsPassed += 60;
        cal->gameDaysPassed->value += 60.0f;
        co_yield 1.0;
        Note("right after 60 days: {}", state());
        const double t = Now();
        const RE::NiPoint3 lair{ 150888.0f, -53479.0f, 13176.0f };
        co_yield 20.0;
        Note("20 s later: {}", state());
        GO(nullptr, tamriel, (RE::NiPoint3{ 150888.0f, -49000.0f, 13000.0f }), 3.1f)
        float land = 0.0f;
        if (RE::TES::GetSingleton()->GetLandHeight(Player()->GetPosition(), land)) static_cast<RE::TESObjectREFR*>(Player())->SetPosition(RE::NiPoint3{ 150888.0f, -49000.0f, land + 40.0f });
        co_yield 5.0;
        Note("at the lair: {}", state());
        a = RE::TESForm::LookupByID<RE::Actor>(id);
        const float d = a ? a->GetPosition().GetDistance(lair) : 1e9f;
        const bool home = a && !a->IsDead() && !a->IsDisabled() && a->Is3DLoaded();
        co_yield 15.0;
        Note("15 s later: {}", state());
        Result(hidden && home && d < 6000.0f, "Fallen Remain", std::format("dragon of Northwind Summit: {} after {:.0f} s, {:.0f} from its lair{}", home ? "home" : "NOT back", Now() - t, d, hidden ? "" : " (it was not in the hidden cell to begin with)"));
    }

    // ---- a follower's choice of weapon -----------------------------------------------------------------------------------------------
    std::atomic<RE::FormID> g_who{ 0 };
    std::map<RE::FormID, int> g_hits;  // main thread events only
    class HitSink : public RE::BSTEventSink<RE::TESHitEvent> {
    public:
        RE::BSEventNotifyControl ProcessEvent(const RE::TESHitEvent* e, RE::BSTEventSource<RE::TESHitEvent>*) override {
            if (e && g_who && e->cause && e->cause->GetFormID() == g_who) ++g_hits[e->source];
            return RE::BSEventNotifyControl::kContinue;
        }
    } g_hitSink;

    Story Eryniel(int from) {
        const char* kF = "ErynielElfSSE.esp";
        auto* tamriel = RE::TESForm::LookupByID<RE::TESWorldSpace>(0x3C);
        auto* she = Form<RE::Actor>(0x928, kF);
        auto* style = Form<RE::TESCombatStyle>(0x913, kF);
        auto* bow = Form<RE::TESObjectWEAP>(0xA09, kF);
        auto* blade = Form<RE::TESObjectWEAP>(0xA0D, kF);
        auto* foe = RE::TESForm::LookupByID<RE::TESNPC>(from == 2 ? 0x23A8A : 0x55944);
        if (!she || !style || !bow || !blade || !foe) {
            Result(false, "Eryniel", "she is not in this game");
            co_return;
        }
        RE::ScriptEventSourceHolder::GetSingleton()->AddEventSink<RE::TESHitEvent>(&g_hitSink);
        auto& g = style->generalData;
        Note("fighting style in the game now: sword {:.2f}, magic {:.2f}, bow {:.2f}, staff {:.2f}; bow charge {}", g.meleeScoreMult, g.magicScoreMult, g.rangedScoreMult, g.staffScoreMult, bow->amountofEnchantment);
        for (auto& [o, d] : she->GetInventory([](RE::TESBoundObject& x) { return x.IsWeapon(); })) Note("she carries {} x{}{}", o->GetName(), d.first, d.second && d.second->IsWorn() ? " (in hand)" : "");
        for (auto* who : { static_cast<RE::Actor*>(Player()), she })
            for (auto& [o, d] : who->GetInventory([](RE::TESBoundObject& x) { return x.IsAmmo() || x.IsWeapon(); })) {
                auto* f = o->GetFile(0);
                if (d.first > 0 && (who == she || (f && _stricmp(f->fileName, kF) == 0))) Note("{} has {} x{}{}", who == she ? "she" : "the player", o->GetName(), d.first, d.second && d.second->IsWorn() ? " (worn)" : "");
            }
        if (auto* a = Form<RE::TESAmmo>(0x9E4, kF)) she->AddObjectToContainer(a, nullptr, 200, nullptr);
        she->AddObjectToContainer(blade, nullptr, 1, nullptr);
        Note("for this test only: 200 of her arrows and one Snow Rose Blade given to her");
        const auto now = g;
        const float at[3][2]{ { 150.0f, 0 }, { 1400.0f, 0 }, { 1200.0f, 2 } };  // distance, 1 = original numbers, 2 = nothing but the bow
        std::vector<RE::MagicItem*> spells;
        for (int row = from; row < 3; ++row) {
            auto& c = at[row];
            g = now;
            if (c[1] == 1.0f) g.meleeScoreMult = 0.49f, g.magicScoreMult = 8.1f, g.rangedScoreMult = 10.0f, g.staffScoreMult = 7.9f;
            if (c[1] == 2.0f) {
                g.meleeScoreMult = g.magicScoreMult = g.staffScoreMult = 0.0f;
                for (auto& [o, d] : she->GetInventory([&](RE::TESBoundObject& x) { return x.IsWeapon() && &x != bow; })) she->RemoveItem(o, d.first, RE::ITEM_REMOVE_REASON::kRemove, nullptr, nullptr);
            }
            float land = 0.0f;
            GO(nullptr, tamriel, (RE::NiPoint3{ 19000, -8000, -3500 }), 0.0f)
            if (RE::TES::GetSingleton()->GetLandHeight(Player()->GetPosition(), land)) static_cast<RE::TESObjectREFR*>(Player())->SetPosition(RE::NiPoint3{ 19000, -8000, land + 30.0f });
            co_yield 2.0;
            const auto here = Player()->GetPosition();
            MoveTo(she, nullptr, tamriel, here + RE::NiPoint3{ 200, 0, 30 }, 0.0f);
            co_yield 3.0;
            auto r = Player()->PlaceObjectAtMe(foe, false);
            co_yield 1.5;
            auto* e = r ? r->As<RE::Actor>() : nullptr;
            if (!e) continue;
            e->AsActorValueOwner()->SetBaseActorValue(RE::ActorValue::kHealth, 200000.0f);
            static_cast<RE::TESObjectREFR*>(e)->SetPosition(she->GetPosition() + RE::NiPoint3{ 0, c[0], 40.0f });
            for (auto* l = RE::ProcessLists::GetSingleton(); auto& h : l->highActorHandles)  // the other followers watch
                if (auto f = h.get(); f && f.get() != she && f->IsPlayerTeammate()) f->EnableAI(false);
            co_yield 0.5;
            if (c[1] == 2.0f) {
                e->EnableAI(false);  // a target that stands still at bow range
                static_cast<RE::TESObjectREFR*>(e)->SetPosition(she->GetPosition() + RE::NiPoint3{ 0, 1100.0f, 60.0f });
                if (RE::TES::GetSingleton()->GetLandHeight(e->GetPosition(), land)) static_cast<RE::TESObjectREFR*>(e)->SetPosition(RE::NiPoint3{ e->GetPositionX(), e->GetPositionY(), land + 5.0f });
                RE::ActorEquipManager::GetSingleton()->EquipObject(she, bow);
            } else {
                e->StartCombat(she);
            }
            she->StartCombat(e);
            g_hits.clear();
            g_who = she->GetFormID();
            std::map<std::string, int> held;
            int frozen = 0, n = 0;
            float close = 0.0f;
            const double t = Now();
            int fight = 0, hand = 0;
            const double length = c[1] == 2.0f ? 150.0 : 60.0;
            std::map<std::string, int> seen;
            std::set<std::uint16_t> once;
            Note("  the enemy is {}, level {}", e->GetName(), e->GetLevel());
            while (Now() - t < length) {
                co_yield 0.25;
                ++n;
                if (n % 20 == 0 && !she->IsInCombat()) she->StartCombat(e);
                auto* w = she->GetEquippedObject(false);
                auto* l = she->GetEquippedObject(true);
                const auto kind = [](RE::TESForm* f) -> std::string { return !f ? "nothing" : f->As<RE::TESObjectWEAP>() ? f->GetName() : std::string("spell ") + f->GetName(); };
                std::string k = kind(w);
                if (k == "nothing") k = kind(l);
                if (she->AsActorState()->IsWeaponDrawn()) ++held[k];
                if (auto* fx = e->AsMagicTarget()->GetActiveEffectList())
                    for (auto* x : *fx)
                        if (x && x->spell && x->GetCasterActor().get() == she && once.insert(x->usUniqueID).second)
                            ++seen[std::format("{} / {} {:.0f} for {:.0f} s flags {:X}", x->spell->GetName(), x->GetBaseObject() ? x->GetBaseObject()->GetFormEditorID() : "", x->magnitude, x->duration, x->flags.underlying())];
                frozen += e->AsActorValueOwner()->GetActorValue(RE::ActorValue::kParalysis) > 0.0f;
                fight += she->IsInCombat();
                hand += she->GetPosition().GetDistance(e->GetPosition()) < 200.0f;
                close += she->GetPosition().GetDistance(e->GetPosition());
            }
            std::string h, k;
            int all = 0;
            for (auto& [x, y] : held) h += std::format("{} {:.0f} %, ", x, 100.0 * y / n);
            for (auto& [x, y] : g_hits) {
                auto* f = RE::TESForm::LookupByID(x);
                k += std::format("{} x{}, ", f && f->GetName() && *f->GetName() ? f->GetName() : std::format("{:08X}", x), y);
                all += y;
            }
            for (auto& [x, y] : seen) Note("  effect on the enemy x{}: {}", y, x);
            Note("  bow charge left: {:.0f}", she->AsActorValueOwner()->GetActorValue(RE::ActorValue::kRightItemCharge));
            Note("  fighting {:.0f} % of the time, enemy within arm's length {:.0f} %", 100.0 * fight / n, 100.0 * hand / n);
            Note("{} numbers, enemy starts {:.0f} away (on average {:.0f}): in hand {}| hits {}| enemy paralyzed {:.1f} s", c[1] == 1.0f ? "OLD" : c[1] == 2.0f ? "BOW ONLY" : "NEW", c[0], close / std::max(n, 1), h, k, frozen * 0.25);
            if (c[1] == 0.0f && c[0] < 1000.0f) Result(held.contains(blade->GetName()) || held.contains("Eryniel's White Rose Blade") || held.contains("Eryniel's Blood Rose Blade"), "Eryniel", "draws her blade when an enemy is close: " + h);
            if (c[1] == 2.0f) Result(g_hits[bow->GetFormID()] > 0, "Eryniel", std::format("bow from afar: {} hits, enemy paralyzed {:.1f} s", g_hits[bow->GetFormID()], frozen * 0.25));
            if (c[1] == 2.0f && bow->formEnchanting) {  // the enchantment itself, fifty times
                int hit = 0;
                for (int i = 0; i < 50; ++i) {
                    if (auto* m = she->GetMagicCaster(RE::MagicSystem::CastingSource::kInstant)) m->CastSpellImmediate(bow->formEnchanting, false, e, 1.0f, false, 0.0f, she);
                    co_yield 0.3;
                    bool on = false;
                    if (auto* fx = e->AsMagicTarget()->GetActiveEffectList())
                        for (auto* x : *fx)
                            if (x && x->spell == bow->formEnchanting && !x->flags.any(RE::ActiveEffect::Flag::kInactive, RE::ActiveEffect::Flag::kDispelled)) on = true;
                    hit += on;
                    if (auto* fx = e->AsMagicTarget()->GetActiveEffectList())
                        for (auto* x : *fx)
                            if (x && x->spell == bow->formEnchanting) x->Dispel(true);
                    co_yield 0.2;
                }
                Result(hit > 0, "Eryniel", std::format("the bow's paralysis on a {}: {} of 50 took hold", e->GetName(), hit));
            }
            g_who = 0;
            e->KillImmediate();
            co_yield 1.0;
            r->Disable();
        }
        g = now;
    }

    // ---- how long the game stands still ------------------------------------------------------------------------------------------
    Story Stalls() {
        auto* tamriel = RE::TESForm::LookupByID<RE::TESWorldSpace>(0x3C);
        struct Place { const char* name; RE::NiPoint3 at; };
        const Place places[]{ { "Whiterun gate", { 19000, -8000, -3500 } }, { "Riften", { 173500, -92500, 11300 } }, { "Windhelm", { 134500, 34500, -12200 } }, { "Markarth", { -172600, 5600, -3300 } }, { "Solitude", { -66000, 104500, -8100 } },
            { "Hot springs", { 126258, 4604, -11700 } }, { "Falkreath", { -30000, -88000, 800 } }, { "Dawnstar", { 28000, 106000, -13000 } } };
        double worst = 0.0;
        for (auto& p : places) {
            GO(nullptr, tamriel, p.at, 0.0f)
            float land = 0.0f;
            if (RE::TES::GetSingleton()->GetLandHeight(Player()->GetPosition(), land)) static_cast<RE::TESObjectREFR*>(Player())->SetPosition(RE::NiPoint3{ p.at.x, p.at.y, land + 40.0f });
            g_maxGap = 0.0;
            g_frames = 0;
            const double t = Now();
            WALK(0.0f, 10.0)
            WALK(1.6f, 10.0)
            Note("{}: {:.1f} frames a second, longest standstill {:.2f} s", p.name, g_frames / (Now() - t), g_maxGap);
            worst = std::max(worst, g_maxGap);
        }
        Result(worst < 3.0, "Flight Guard", std::format("8 far places in a row: longest standstill outside loading screens {:.2f} s", worst));
    }

    // ---- Pull the Camera Back: the real mouse wheel, the real camera ------------------------------------------------------------------
    void Shot() {
        if (auto* m = RE::MenuControls::GetSingleton(); m && m->screenshotHandler) m->screenshotHandler->screenshotQueued = true;
    }
    RE::ThirdPersonState* Behind() {
        auto* cam = RE::PlayerCamera::GetSingleton();
        auto* s = cam ? cam->currentState.get() : nullptr;
        return s && (s->id == RE::CameraStates::kThirdPerson || s->id == RE::CameraStates::kMount) ? static_cast<RE::ThirdPersonState*>(s) : nullptr;
    }
    void Wheel(bool out) {
        auto* cam = RE::PlayerCamera::GetSingleton();
        auto* c = RE::PlayerControls::GetSingleton();
        auto* u = RE::UserEvents::GetSingleton();
        if (!cam || !c || !u || !cam->currentState) return;
        auto* e = RE::ButtonEvent::Create(RE::INPUT_DEVICE::kMouse, out ? u->zoomOut : u->zoomIn, out ? 9 : 8, 1.0f, 0.0f);
        if (!e) return;
        RE::PlayerInputHandler* h = nullptr;
        if (auto* b = Behind()) h = b;
        else if (cam->currentState->id == RE::CameraStates::kFirstPerson) h = static_cast<RE::FirstPersonState*>(cam->currentState.get());
        if (h) h->ProcessButton(e, &c->data);
        RE::free(e);
    }
    float Far() {
        auto* cam = RE::PlayerCamera::GetSingleton();
        auto* p = Player();
        if (!cam || !cam->cameraRoot || !p) return 0.0f;
        return cam->cameraRoot->world.translate.GetDistance(p->GetPosition() + RE::NiPoint3{ 0, 0, 110.0f });
    }
    std::string Numbers() {
        std::string r;
        for (auto* n : { "fVanityModeMinDist:Camera", "fVanityModeMaxDist:Camera", "fMinCurrentZoom:Camera", "fMouseWheelZoomIncrement:Camera", "fMouseWheelZoomSpeed:Camera", "fVanityModeMaxDistFlyMult:Camera" })
            if (auto* s = RE::INISettingCollection::GetSingleton()->GetSetting(n)) r += std::format("{} {:.4f}, ", std::string_view(n).substr(0, std::string_view(n).find(':')), s->data.f);
        return r;
    }
    float Ini(const char* n) {
        auto* s = RE::INISettingCollection::GetSingleton()->GetSetting(n);
        return s ? s->data.f : -1.0f;
    }
    template <class... A>
    bool Menu(const char* fn, A... a) {
        auto* q = Form<RE::TESQuest>(0x800, "PullTheCameraBack.esp");
        auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
        if (!q || !vm) return false;
        const auto h = vm->GetObjectHandlePolicy()->GetHandleForObject(RE::TESQuest::FORMTYPE, q);
        RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> none;
        return vm->DispatchMethodCall(h, "PTCB_Menu", fn, RE::MakeFunctionArguments(std::move(a)...), none);
    }
    Story Camera() {
        const char* kM = "Pull the Camera Back";
        auto* tamriel = RE::TESForm::LookupByID<RE::TESWorldSpace>(0x3C);
        auto* cam = RE::PlayerCamera::GetSingleton();
        Note("on arrival: {}", Numbers());
        Result(std::abs(Ini("fVanityModeMaxDist:Camera") - 1600.0f) < 2.0f, kM, "its 75 feet are on by themselves after loading a save that never had it");
        // open ground: try places and directions, keep the one where nothing stands behind the character
        Menu("SetBoth", 200.0f, 20.0f);
        RE::NiPoint3 spot{};
        float spotYaw = 0.0f, best = 0.0f;
        for (auto& at : { RE::NiPoint3{ 2000, -14000, -3000 }, RE::NiPoint3{ -10000, -14000, -3000 }, RE::NiPoint3{ 8000, -24000, -3000 }, RE::NiPoint3{ -6000, -2000, -3000 }, RE::NiPoint3{ 12000, 6000, -3000 }, RE::NiPoint3{ -22000, 4000, -3000 } }) {
            GO(nullptr, tamriel, at, 0.0f)
            float land = 0.0f;
            if (!RE::TES::GetSingleton()->GetLandHeight(Player()->GetPosition(), land)) continue;
            const RE::NiPoint3 on{ at.x, at.y, land + 30.0f };
            static_cast<RE::TESObjectREFR*>(Player())->SetPosition(on);
            co_yield 2.0;
            cam->ForceThirdPerson();
            co_yield 1.5;
            for (int k = 0; k < 6; ++k) {
                const float yaw = k * 1.0472f;
                Face(yaw);
                Player()->SetLooking(0.25f);
                if (auto* b = Behind()) b->targetZoomOffset = b->currentZoomOffset = 1.0f;
                co_yield 1.2;
                const float d = Far();
                if (d > best) best = d, spot = on, spotYaw = yaw;
                Note("{} facing {:.1f}: camera gets {:.0f} feet away", At(on), yaw, d / 21.3333f);
                if (d > 4100.0f) break;
            }
            if (best > 4100.0f) break;
        }
        GO(nullptr, tamriel, spot, spotYaw)
        static_cast<RE::TESObjectREFR*>(Player())->SetPosition(spot);
        cam->ForceThirdPerson();
        co_yield 3.0;
        const auto look = [&]() {
            Face(spotYaw);
            Player()->SetLooking(0.25f);
        };
        look();
        RE::Console::ExecuteCommand("tm");  // the pictures without bars and compass
        struct Row { float feet, clicks; };
        for (auto& r : { Row{ 28, 16 }, Row{ 50, 20 }, Row{ 75, 20 }, Row{ 120, 20 }, Row{ 200, 20 }, Row{ 200, 60 }, Row{ 75, 8 } }) {
            const bool sent = Menu("SetBoth", float(r.feet), float(r.clicks));
            look();
            co_yield 2.0;
            auto* b = Behind();
            if (!sent || !b) {
                Result(false, kM, std::format("{} feet: menu reached {}, behind the character {}", r.feet, sent, b != nullptr));
                cam->ForceThirdPerson();
                co_yield 2.0;
                continue;
            }
            // all the way in, stop short of first person
            for (int i = 0; i < 80 && Behind() && b->targetZoomOffset - Ini("fMouseWheelZoomIncrement:Camera") > Ini("fMinCurrentZoom:Camera"); ++i) {
                Wheel(false);
                co_yield 0.05;
            }
            co_yield 2.5;
            const float close = Far();
            int n = 0;
            float step = 0.0f, last = close;
            while (Behind() && b->targetZoomOffset < 1.0f && n < 90) {
                Wheel(true);
                ++n;
                co_yield 0.35;
                step = std::max(step, Far() - last);
                last = Far();
            }
            co_yield 2.5;
            const float far_ = Far();
            Shot();
            co_yield 2.0;
            const float want = r.feet <= 28 ? 600.0f : r.feet * 21.3333f;
            Note("{} feet, {} clicks: close {:.0f}, far {:.0f} ({:.0f} feet), {} clicks out, biggest step {:.0f}; {}", r.feet, r.clicks, close, far_, far_ / 21.3333f, n, step, Numbers());
            Result(std::abs(far_ - want) < want * 0.12f + 60.0f && close < 330.0f && std::abs(n - r.clicks) <= 1.5f, kM, std::format("{:.0f} feet: the wheel goes from {:.0f} to {:.0f} feet in {} clicks", r.feet, close / 21.3333f, far_ / 21.3333f, n));
        }
        // live: all the way back, then the slider moves
        Menu("SetBoth", 75.0f, 20.0f);
        co_yield 1.0;
        for (int i = 0; i < 40; ++i) {
            Wheel(true);
            co_yield 0.05;
        }
        co_yield 3.0;
        const float a = Far();
        Menu("SetFeet", 150.0f);
        co_yield 1.0;
        const float b2 = Far();
        Result(b2 > a * 1.6f, kM, std::format("slider 75 to 150 feet while playing: camera {:.0f} to {:.0f} feet within a second, no wheel", a / 21.3333f, b2 / 21.3333f));
        // first person and back at the widest setting
        Menu("SetBoth", 200.0f, 20.0f);
        co_yield 1.5;
        int in = 0;
        while (Behind() && in < 60) {
            Wheel(false);
            ++in;
            co_yield 0.25;
        }
        co_yield 1.5;
        const bool first = cam->IsInFirstPerson();
        Wheel(true);
        co_yield 3.0;
        const bool third = Behind() != nullptr;
        look();
        Result(first && third, kM, std::format("200 feet: wheel all the way in = first person {} ({} clicks), one click out = third person {} at {:.0f} feet", first, in, third, Far() / 21.3333f));
        if (!third) cam->ForceThirdPerson();
        co_yield 1.0;
        // someone else overwrites the numbers, then a save is loaded
        if (auto* s = RE::INISettingCollection::GetSingleton()->GetSetting("fVanityModeMaxDist:Camera")) s->data.f = 600.0f;
        Menu("OnGameReload");
        co_yield 6.0;
        Result(std::abs(Ini("fVanityModeMaxDist:Camera") - 4266.7f) < 3.0f, kM, "the load event puts the chosen distance back: " + Numbers());
        // indoors
        Player()->CenterOnCell(RE::TESForm::LookupByID<RE::TESObjectCELL>(0x133C6));
        co_yield 2.0;
        for (int i = 0; i < 180 && !Settled(); ++i) co_yield 0.5;
        co_yield 4.0;
        for (int i = 0; i < 40; ++i) {
            Wheel(true);
            co_yield 0.05;
        }
        co_yield 4.0;
        const float room = Far();
        Shot();
        co_yield 2.0;
        Result(room < 1500.0f, kM, std::format("Sleeping Giant Inn at 200 feet: the walls stop the camera at {:.0f} feet", room / 21.3333f));
        // on a horse
        GO(nullptr, tamriel, spot, spotYaw)
        static_cast<RE::TESObjectREFR*>(Player())->SetPosition(spot);
        co_yield 2.0;
        Menu("SetBoth", 75.0f, 20.0f);
        if (auto* base = RE::TESForm::LookupByID<RE::TESNPC>(0x109AB1)) {
            auto h = Player()->PlaceObjectAtMe(base, false);
            co_yield 3.0;
            if (h) h->ActivateRef(Player(), 0, nullptr, 1, false);
            co_yield 8.0;
            const bool up = cam->currentState && cam->currentState->id == RE::CameraStates::kMount;
            if (up) {
                for (int i = 0; i < 40; ++i) {
                    Wheel(true);
                    co_yield 0.05;
                }
                co_yield 4.0;
                Shot();
                co_yield 2.0;
                Result(Far() > 1300.0f, kM, std::format("on a horse at 75 feet: {:.0f} feet", Far() / 21.3333f));
            } else Note("could not get on the horse (camera state {}), horse not tested", cam->currentState ? static_cast<int>(cam->currentState->id) : -1);
        }
    }

    // ---- the run --------------------------------------------------------------------------------------------------------------------
    std::vector<std::pair<std::string, std::function<Story()>>> g_plan;
    Story g_now{};
    std::size_t g_at = 0;

    void Finish(const char* why) {
        if (g_quit.exchange(true)) return;
        SKSE::log::info("{}: {} passed, {} failed, {} message boxes closed, {:.0f} s.", why, g_pass, g_fail, g_boxes, Now());
        spdlog::default_logger()->flush();
        TerminateProcess(GetCurrentProcess(), 0);  // nothing is written on the way out
    }

    void Tick() {
        const double t = Now();
        g_beat = t;
        auto* ui = RE::UI::GetSingleton();
        if (!ui) return;
        if (!Loading() && g_lastTick > 0.0) g_maxGap = std::max(g_maxGap, t - g_lastTick);
        g_lastTick = Loading() ? 0.0 : t;
        ++g_frames;
        if (!g_loaded) {
            static double seen = 0.0;
            static bool asked = false;
            if (ui->IsMenuOpen(RE::MainMenu::MENU_NAME) && seen == 0.0) seen = t;
            if (seen > 0.0 && t - seen > 12.0 && !asked) {
                asked = true;
                SKSE::log::info("Loading {}", g_run["save"]);
                RE::BGSSaveLoadManager::GetSingleton()->Load(g_run["save"].c_str(), false);
            }
            return;
        }
        if (ui->IsMenuOpen(RE::MessageBoxMenu::MENU_NAME)) {
            static double last = 0.0;
            if (t - last > 2.0) {
                last = t;
                ++g_boxes;
                if (auto* q = RE::UIMessageQueue::GetSingleton()) q->AddMessage(RE::MessageBoxMenu::MENU_NAME, RE::UI_MESSAGE_TYPE::kHide, nullptr);
            }
            return;
        }
        if (g_low)
            for (auto [n, v] : { std::pair{ "iRemoveExcessDeadCount", 15 }, std::pair{ "iRemoveExcessDeadComplexCount", 3 } })
                if (auto* s = RE::GameSettingCollection::GetSingleton()->GetSetting(n)) s->data.i = v;
        if (g_walk) {
            Player()->SetHeading(g_yaw);
            if (auto* c = RE::PlayerControls::GetSingleton()) c->data.autoMove = true;
        }
        static bool ready = false;
        if (!ready) {
            static double since = 0.0;
            if (!Settled()) return;
            if (since == 0.0) since = t;
            if (t - since < 20.0) return;  // scripts of the mods get going
            ready = true;
            for (auto* c : RE::TESDataHandler::GetSingleton()->GetFormArray<RE::BGSSoundCategory>())
                if (c) c->SetCategoryVolume(0.0f);
            RE::Console::ExecuteCommand("tgm");
            if (g_run["tests"].find("eryniel") == std::string::npos) RE::Console::ExecuteCommand("tcai");
            if (auto* cam = RE::PlayerCamera::GetSingleton()) cam->ForceFirstPerson();
            RE::SendHUDMessage::ShowHUDMessage("Proving Ground: tests are running. The End key stops them.");
        }
        if (!g_now.h) {
            if (g_at >= g_plan.size()) return Finish("DONE");
            SKSE::log::info("---- {} ----", g_plan[g_at].first);
            spdlog::default_logger()->flush();
            g_now = g_plan[g_at++].second();
        }
        if (t < g_now.h.promise().until) return;
        g_now.h.resume();
        if (g_now.h.done()) {
            Walk(false);
            g_now.h.destroy();
            g_now = {};
        }
    }

    void OnMessage(SKSE::MessagingInterface::Message* m) {
        if (!m) return;
        if (m->type == SKSE::MessagingInterface::kDataLoaded || m->type == SKSE::MessagingInterface::kPostLoad)  // goes on behind other windows
            if (auto* ini = RE::INISettingCollection::GetSingleton())
                if (auto* a = ini->GetSetting("bAlwaysActive:General")) {
                    a->data.b = true;
                    SKSE::log::info("Goes on in the background too.");
                }
        if (m->type == SKSE::MessagingInterface::kDataLoaded)
            for (auto* n : { "bAllowScreenshot:Display", "bAllowScreenShot:Display" })
                if (auto* s = RE::INISettingCollection::GetSingleton()->GetSetting(n)) s->data.b = true;
        if (m->type == SKSE::MessagingInterface::kDataLoaded)
            for (auto* c : RE::TESDataHandler::GetSingleton()->GetFormArray<RE::BGSSoundCategory>())
                if (c) c->SetCategoryVolume(0.0f);  // quiet from the first screen on
        if (m->type == SKSE::MessagingInterface::kPostLoadGame) {
            SKSE::log::info("Save loaded: {}", m->data ? "yes" : "NO");
            g_loaded = true;
        }
    }
}

SKSEPluginLoad(const SKSE::LoadInterface* skse) {
    SKSE::Init(skse);
    const auto dir = SKSE::log::log_directory();
    if (!dir) return true;
    const auto file = *dir / "ProvingGround.run";
    std::error_code e;
    if (!std::filesystem::exists(file, e)) return true;  // an ordinary game: not a single hook
    {
        std::ifstream f(file);
        std::string l;
        while (std::getline(f, l)) {
            while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
            if (const auto q = l.find('='); q != std::string::npos) g_run[l.substr(0, q)] = l.substr(q + 1);
        }
    }
    std::filesystem::rename(file, *dir / "ProvingGround.used", e);
    if (e) {
        SKSE::log::error("the run file could not be used up, so no tests: {}", e.message());
        return true;
    }
    if (REL::Module::get().version() != REL::Version(1, 7, 104, 0) || g_run["save"].empty()) return true;
    // the one function every save goes through: xor eax,eax / ret
    const auto save = REL::ID(35727).address();
    if (*reinterpret_cast<std::uint32_t*>(save) != 0x18244489 && *reinterpret_cast<std::uint32_t*>(save) != 0x24448944) {
        SKSE::log::error("save function not recognised ({:08X}), so no tests", *reinterpret_cast<std::uint32_t*>(save));
        return true;
    }
    const std::uint8_t no[]{ 0x31, 0xC0, 0xC3 };
    REL::safe_write(save, no, sizeof(no));
    SKSE::log::info("Proving Ground 1.0.0. Saving is off for this session. Tests: {}", g_run["tests"]);

    const std::vector<std::pair<std::string, std::function<Story()>>> all{ { "console", Console }, { "gate", Gate }, { "water", Water }, { "doors", Doors }, { "closed", Closed }, { "items", Items }, { "release", Release }, { "cell", Cell }, { "bodies", Bodies },
        { "dragon", Dragon }, { "eryniel", []() { return Eryniel(0); } }, { "bow", []() { return Eryniel(2); } }, { "stalls", Stalls }, { "camera", Camera } };
    std::string word;
    for (const char ch : g_run["tests"] + ",") {
        if (ch != ',') {
            word += ch;
            continue;
        }
        for (auto& t : all)
            if (t.first == word) g_plan.push_back(t);
        word.clear();
    }

    SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
    std::thread([]() {
        double limit = 40.0 * 60.0;
        if (const int m = std::atoi(g_run["minutes"].c_str()); m > 0) limit = m * 60.0;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
            if (GetAsyncKeyState(VK_END) & 0x8000) {
                DWORD pid = 0;
                GetWindowThreadProcessId(GetForegroundWindow(), &pid);
                if (pid == GetCurrentProcessId()) Finish("STOPPED by hand");
            }
            if (Now() > limit) Finish("TIME IS UP");
            if (g_beat > 0.0 && Now() - g_beat > 180.0) Finish("FROZEN for 180 s");
            if (g_queued) continue;
            if (auto* t = SKSE::GetTaskInterface()) {
                g_queued = true;
                t->AddTask([]() {
                    g_queued = false;
                    Tick();
                });
            }
        }
    }).detach();
    return true;
}
