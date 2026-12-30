// Open City Keeper 1.2.0 - SKSE plugin for Skyrim AE 1.7.104. Author: shazarburnt.
//
// Open Cities Skyrim keeps two copies of each big city: the open one, part of Tamriel, where everybody lives and every quest
// happens, and the old closed one, used only while a civil war battle is on. The two are joined by "OCS AI Doors": rocks and such,
// meant for characters who strayed. The player can use them too, and then stands in the empty copy: same streets, same graves,
// but the person a quest is waiting with is in the other one.
//
// This plugin notices that and brings the player (and followers) to the very same spot in the open city.
// It leaves the closed city alone during a battle: Open Cities switches the doors with a war marker off then.
//
// It also writes down followers who appear and vanish over and over (12 times a second in one crash of 28 Dec 2026): who, where,
// and what they were doing. Nothing is changed about them.
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <Windows.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {
    constexpr const char* kOCS = "open cities skyrim.esp";
    constexpr RE::FormID kTamriel = 0x3C;
    std::atomic<bool> g_ready{ false }, g_queued{ false };
    int g_rest = 0, g_there = 0, g_moves = 0, g_cowl = 0;

    // closed city -> an AI Door in it that is switched off during a battle, and its other end in the open city
    struct City {
        RE::FormID world, doorIn, doorOut;  // plain ids: Skyrim.esm below 0x1000000, else 0xF000000 | id in Open Cities
    };
    constexpr RE::FormID O = 0xF000000;
    constexpr City kCities[]{
        { 0x16BB4, 0x6B685, O | 0x000DCB },       // Riften
        { 0x1691D, O | 0x039CFE, O | 0x016BBB },  // Windhelm
        { 0x16D71, O | 0x04133A, O | 0x003407 },  // Markarth
        { 0x1A26F, O | 0x03B27E, O | 0x00681A },  // Whiterun
        { 0x37EDF, O | 0x011526, O | 0x011527 },  // Solitude
    };

    RE::TESObjectREFR* Find(RE::FormID id) {
        auto* dh = RE::TESDataHandler::GetSingleton();
        return (id & O) == O ? dh->LookupForm<RE::TESObjectREFR>(id & 0xFFFFFF, kOCS) : RE::TESForm::LookupByID<RE::TESObjectREFR>(id);
    }

    // the engine's own ObjectReference.MoveTo
    void MoveTo(RE::TESObjectREFR* a, RE::TESObjectREFR* target, const RE::NiPoint3& pos, const RE::NiPoint3& rot) {
        using func_t = void (*)(RE::TESObjectREFR*, const RE::ObjectRefHandle&, RE::TESObjectCELL*, RE::TESWorldSpace*, const RE::NiPoint3&, const RE::NiPoint3&);
        static REL::Relocation<func_t> func{ RELOCATION_ID(56227, 56626) };
        const auto h = target->GetHandle();
        func(a, h, target->GetParentCell(), target->GetWorldspace(), pos, rot);
    }

    // The Gray Cowl of Nocturnal (Creation Club): at stage 90 the Stranger waits in the graveyard of Riften
    void WatchCowl() {
        auto* dh = RE::TESDataHandler::GetSingleton();
        auto* q = dh->LookupForm<RE::TESQuest>(0x80F, "ccbgssse020-graycowl.esl");
        if (!q || !q->IsRunning() || g_cowl >= 3) return;
        static REL::Relocation<bool (*)(RE::TESQuest*, std::uint16_t)> done{ REL::ID(25011) };
        if (!done(q, 90) || done(q, 95) || done(q, 100)) return;
        auto* a = dh->LookupForm<RE::Actor>(0x863, "ccbgssse020-graycowl.esl");
        if (!a) return;
        ++g_cowl;
        const auto p = a->GetPosition();
        const auto* w = a->GetWorldspace();
        SKSE::log::info("Gray Cowl: the Stranger is {} in world {:08X} at {:.0f}, {:.0f}, {:.0f}, dead {}, {:.0f} from the player", a->IsDisabled() ? "switched OFF" : "there", w ? w->GetFormID() : 0, p.x, p.y, p.z, a->IsDead(),
            p.GetDistance(RE::PlayerCharacter::GetSingleton()->GetPosition()));
        if (a->IsDisabled() && !a->IsDead()) {
            a->Enable(false);
            SKSE::log::info("Gray Cowl: switched him on");
        }
    }

    // (1.2.0) The city gate of Markarth. Door mods replace the model Open Cities made for it (two leaves, both swing clear) with a door for
    // dungeons that does not clear the way there. Give the gate its own model back, if a copy lies in meshes/OpenCityKeeper, and let nobody
    // be stopped by a gate that is open: its solid parts are off while it is open, on when it is closed.
    void GateModel() {
        constexpr const char* own = "OpenCityKeeper\\MarkarthGate.nif";
        std::error_code e;
        if (!std::filesystem::exists("Data/meshes/OpenCityKeeper/MarkarthGate.nif", e)) return;
        if (auto* d = RE::TESDataHandler::GetSingleton()->LookupForm<RE::TESObjectDOOR>(0x1A75F, kOCS)) {
            d->SetModel(own);
            SKSE::log::info("Markarth gate: model is {}.", d->GetModel());
        }
    }
    void Gate() {
        static int was = -1, opening = 0;
        auto* g = RE::TESForm::LookupByID<RE::TESObjectREFR>(0x1C389);
        auto* ui = RE::UI::GetSingleton();
        if (!g || g->IsDisabled() || !g->Is3DLoaded() || !ui || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)) {
            was = -1;
            opening = 0;
            return;
        }
        if (ui->GameIsPaused()) return;
        const auto st = RE::BGSOpenCloseForm::GetOpenState(g);
        using S = RE::BGSOpenCloseForm::OPEN_STATE;
        opening = st == S::kOpening ? opening + 1 : 0;
        const int open = st == S::kOpen || opening >= 5;  // it takes 4 seconds; longer means it got stuck on the way
        if (open == was) return;
        was = open;
        g->SetCollision(!open);
        SKSE::log::info("Markarth gate: state {}, {}.", static_cast<int>(st), open ? "open, the way is free" : "closed, solid");
    }

    void Check() {
        if (g_rest > 0) {
            --g_rest;
            return;
        }
        auto* player = RE::PlayerCharacter::GetSingleton();
        auto* ui = RE::UI::GetSingleton();
        if (!player || !player->Is3DLoaded() || !ui || ui->GameIsPaused() || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME) || ui->IsMenuOpen(RE::DialogueMenu::MENU_NAME)) return;
        const auto* cell = player->GetParentCell();
        const auto* world = cell && !cell->IsInteriorCell() ? player->GetWorldspace() : nullptr;
        if (!world) {
            g_there = 0;
            return;
        }
        if (world->GetFormID() == kTamriel) {
            g_there = 0;
            static int n = 0;
            if (++n % 5 == 0) WatchCowl();
            return;
        }
        const City* city = nullptr;
        for (auto& c : kCities)
            if (c.world == world->GetFormID()) city = &c;
        if (!city) {
            g_there = 0;
            return;
        }
        auto *in = Find(city->doorIn), *out = Find(city->doorOut);
        if (!in || !out || in->IsDisabled() || !out->GetWorldspace() || out->GetWorldspace()->GetFormID() != kTamriel) {
            if (g_there != -1) SKSE::log::info("In closed {} ({:08X}): left alone (door {}, {})", world->GetName(), world->GetFormID(), in ? "found" : "missing", in && in->IsDisabled() ? "battle on" : "no way out known");
            g_there = -1;
            return;
        }
        if (g_there < 0) g_there = 0;
        if (player->IsInCombat() || player->IsOnMount()) return;
        if (++g_there < 3) return;
        if (g_moves >= 20) return;
        ++g_moves;
        g_there = 0;
        g_rest = 10;
        auto pos = player->GetPosition();
        const auto rot = player->GetAngle();
        pos.z += 20.0f;
        int with = 0;
        if (auto* lists = RE::ProcessLists::GetSingleton()) {
            std::vector<RE::ActorPtr> mates;
            for (auto& h : lists->highActorHandles)
                if (auto a = h.get(); a && a.get() != player && !a->IsDead() && a->IsPlayerTeammate() && a->GetWorldspace() == world) mates.push_back(a);
            for (auto& a : mates) {
                MoveTo(a.get(), out, pos, a->GetAngle());
                ++with;
            }
        }
        MoveTo(player, out, pos, rot);
        SKSE::log::info("The player was in the closed copy of {} at {:.0f}, {:.0f}, {:.0f}. Brought to the same spot in the open city, with {} followers", world->GetName(), pos.x, pos.y, pos.z, with);
        RE::SendHUDMessage::ShowHUDMessage("Back in the open city");
    }

    // ---- followers that bounce --------------------------------------------------------------------------------------------
    struct Bounce { RE::FormID id = 0; ULONGLONG since = 0; int n = 0, lines = 0; };
    std::mutex g_lock;
    std::vector<Bounce> g_bounce;
    int g_bounceLines = 0;

    class LoadSink : public RE::BSTEventSink<RE::TESObjectLoadedEvent> {
    public:
        RE::BSEventNotifyControl ProcessEvent(const RE::TESObjectLoadedEvent* e, RE::BSTEventSource<RE::TESObjectLoadedEvent>*) override {
            if (!e || !g_ready) return RE::BSEventNotifyControl::kContinue;
            auto* a = RE::TESForm::LookupByID<RE::Actor>(e->formID);
            if (!a || a->IsPlayerRef() || !a->IsPlayerTeammate()) return RE::BSEventNotifyControl::kContinue;
            const std::scoped_lock l(g_lock);
            const auto now = GetTickCount64();
            Bounce* b = nullptr;
            for (auto& x : g_bounce)
                if (x.id == e->formID) b = &x;
            if (!b) b = &g_bounce.emplace_back(Bounce{ e->formID, now });
            if (now - b->since > 3000) {
                if (b->n >= 8) SKSE::log::info("Bounce: {} [{:08X}] {} times in {:.1f} s", a->GetName(), b->id, b->n, (now - b->since) / 1000.0);
                *b = Bounce{ e->formID, now };
            }
            if (++b->n >= 8 && b->lines < 6 && g_bounceLines < 200) {
                ++b->lines, ++g_bounceLines;
                const auto* w = a->GetWorldspace();
                const auto* c = a->GetParentCell();
                const auto* pk = a->GetCurrentPackage();
                const auto* pl = RE::PlayerCharacter::GetSingleton();
                const auto* pc = pl->GetParentCell();
                const auto* pw = pl->GetWorldspace();
                const auto p = a->GetPosition(), q = pl->GetPosition();
                SKSE::log::info("Bounce: {} [{:08X}] {} | world {:08X} cell {:08X} {:.0f}, {:.0f}, {:.0f} | package {:08X} | player world {:08X} cell {:08X} {:.0f}, {:.0f}, {:.0f}", a->GetName(), b->id, e->loaded ? "in" : "out",
                    w ? w->GetFormID() : 0, c ? c->GetFormID() : 0, p.x, p.y, p.z, pk ? pk->GetFormID() : 0, pw ? pw->GetFormID() : 0, pc ? pc->GetFormID() : 0, q.x, q.y, q.z);
            }
            return RE::BSEventNotifyControl::kContinue;
        }
    } g_loads;

    // (1.1.0) Where you arrive. Open Cities brings its own outside doors, with the arrival spots of the original houses. Where a mod has rebuilt
    // the inside, that spot can be in the middle of a room or a wall. Data/SKSE/Plugins/OpenCityKeeper_Doors.txt lists the right ones:
    // plugin|door|x y z rx ry rz
    void Doors() {
        std::ifstream f("Data/SKSE/Plugins/OpenCityKeeper_Doors.txt");
        std::string line;
        int n = 0, all = 0;
        while (std::getline(f, line)) {
            const auto a = line.find('|'), b = line.find('|', a + 1);
            if (line.size() > 1 && line[0] == '-' && a != std::string::npos) {  // -plugin|door : a gate into the closed copy of a city, on top of the open one
                auto* gate = RE::TESDataHandler::GetSingleton()->LookupForm<RE::TESObjectREFR>(static_cast<RE::FormID>(std::strtoul(line.substr(a + 1).c_str(), nullptr, 16)), line.substr(1, a - 1));
                if (gate && !gate->IsDisabled()) {
                    gate->Disable();
                    SKSE::log::info("Gate switched off: {}", line);
                }
                continue;
            }
            if (line.empty() || line[0] == ';' || a == std::string::npos || b == std::string::npos) continue;
            ++all;
            RE::NiPoint3 p, r;
            std::istringstream v(line.substr(b + 1));
            if (!(v >> p.x >> p.y >> p.z >> r.x >> r.y >> r.z)) continue;
            auto* door = RE::TESDataHandler::GetSingleton()->LookupForm<RE::TESObjectREFR>(static_cast<RE::FormID>(std::strtoul(line.substr(a + 1, b - a - 1).c_str(), nullptr, 16)), line.substr(0, a));
            auto* t = door ? door->extraList.GetByType<RE::ExtraTeleport>() : nullptr;
            if (!t || !t->teleportData) {
                SKSE::log::info("Door not ready: {}", line);
                continue;
            }
            t->teleportData->position = p;
            t->teleportData->rotation = r;
            ++n;
        }
        SKSE::log::info("Arrival spots set: {} of {}.", n, all);
    }

    void OnMessage(SKSE::MessagingInterface::Message* m) {
        if (!m) return;
        if (m->type == SKSE::MessagingInterface::kPreLoadGame) g_ready = false;
        if (m->type == SKSE::MessagingInterface::kDataLoaded && !RE::TESDataHandler::GetSingleton()->LookupModByName(kOCS)) SKSE::log::info("Open Cities Skyrim is not here, nothing to do");
        if (m->type == SKSE::MessagingInterface::kDataLoaded && RE::TESDataHandler::GetSingleton()->LookupModByName(kOCS)) GateModel();
        if (m->type == SKSE::MessagingInterface::kDataLoaded) RE::ScriptEventSourceHolder::GetSingleton()->AddEventSink<RE::TESObjectLoadedEvent>(&g_loads);
        if (m->type == SKSE::MessagingInterface::kPostLoadGame || m->type == SKSE::MessagingInterface::kNewGame) {
            g_there = g_moves = g_cowl = 0;
            Doors();
            g_ready = RE::TESDataHandler::GetSingleton()->LookupModByName(kOCS) != nullptr;
        }
    }
}

SKSEPluginLoad(const SKSE::LoadInterface* skse) {
    SKSE::Init(skse);
    SKSE::log::info("Open City Keeper 1.2.0 loaded.");
    SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
    std::thread([]() {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            if (!g_ready || g_queued) continue;
            if (auto* t = SKSE::GetTaskInterface()) {
                g_queued = true;
                t->AddTask([]() {
                    g_queued = false;
                    if (g_ready) {
                        Gate();
                        Check();
                    }
                });
            }
        }
    }).detach();
    return true;
}
