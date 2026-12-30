// Fallen Remain 1.1.2 - SKSE plugin for Skyrim AE 1.7.104. Author: shazarburnt.
//
// Defeated enemies vanish. Three separate reasons, all handled here:
//
//  1. The engine tidies them away. Read from SkyrimSE.exe 1.7.104, ID 41312: with 20 or more actors around the player,
//     the dead beyond iRemoveExcessDeadCount (15) are removed one every 10 s; with 25 or more it can drop to
//     iRemoveExcessDeadComplexCount (3) every 2.5 s, all at once. Followers and spawned creatures count as actors.
//     A removed one keeps everything it carried, switched off for good (in-game form flag 8 + disabled).
//     -> both counts are raised (INI).
//  2. A quest script switched its boss off for a trick (teleport, illusion), the boss was beaten in that very moment, the
//     quest closed, and nobody switched him back on. Sigdis Gauldurson in Geirmund's Hall is one.
//     -> a defeated actor in the player's surroundings that is switched off while carrying an item of a running quest is
//        switched back on, where it fell.
//  3. It fell through the ground.
//     -> defeated actors near the player are watched; one that ends up under the land (outside) or below everything in the
//        cell (inside) is put back where it fell.
//
//  4. (1.1.0) A lair dragon never comes back. Dragon Stalking Fix moves a dead dragon's bones into WIDeadBodyCleanupCell. The
//     engine brings a creature back only when the cell its body lies in is loaded again (ID 19084 -> 19286 -> 37292), and
//     nobody ever enters that cell, so the lair stays empty for good although its own clock (ID 37730) ran out long ago.
//     -> once that clock has run out and the player is elsewhere, the dragon gets the game's own ObjectReference.Reset():
//        alive, fresh loot, back at its lair.
//     (1.1.1) Often the engine has already woken it, inside the hidden cell: alive, but nowhere anybody can meet it. Those are
//     (1.1.2) The game only knows such a dragon while the ground around its lair is loaded, so waiting until the player was away
//     never worked: it is sent home as soon as it turns up, unless the player already stands at the lair.
//     sent home as well. If Reset leaves one where it is, it is moved to the spot it was placed at.
//
// Nothing is written to the save except the repaired actor itself, and no plugin slot is used.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <format>
#include <fstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {
    int g_keep = 200;
    bool g_quest = true, g_fall = true, g_notify = true, g_lairs = true;
    std::atomic<bool> g_ready{ false }, g_queued{ false };

    void ReadIni() {
        std::ifstream f("Data/SKSE/Plugins/FallenRemain.ini");
        std::string line;
        while (std::getline(f, line)) {
            const auto eq = line.find('=');
            if (eq == std::string::npos || line[0] == ';') continue;
            auto key = line.substr(0, eq);
            std::erase_if(key, [](char c) { return c == ' ' || c == '\t'; });
            int v = 0;
            try { v = std::stoi(line.substr(eq + 1)); } catch (...) { continue; }
            if (key == "iKeep") g_keep = std::clamp(v, 0, 1000);
            else if (key == "bReturnQuestCarriers") g_quest = v != 0;
            else if (key == "bReturnFallen") g_fall = v != 0;
            else if (key == "bReturnLairDragons") g_lairs = v != 0;
            else if (key == "bMessages") g_notify = v != 0;
        }
    }

    void RaiseCounts() {
        auto* col = RE::GameSettingCollection::GetSingleton();
        if (!col || g_keep <= 0) return;
        for (const char* n : { "iRemoveExcessDeadCount", "iRemoveExcessDeadComplexCount" }) {
            auto* s = col->GetSetting(n);
            if (!s) {
                SKSE::log::warn("{} not found", n);
                continue;
            }
            if (s->data.i < g_keep) {
                SKSE::log::info("{} {} -> {}", n, s->data.i, g_keep);
                s->data.i = g_keep;
            }
        }
    }

    // the item of a running quest this actor still carries, or nullptr
    const char* QuestItem(RE::Actor* a, RE::TESQuest*& quest) {
        auto* inv = a->GetInventoryChanges(true);
        if (!inv || !inv->entryList) return nullptr;
        for (auto* e : *inv->entryList) {
            if (!e || !e->object || !e->extraLists) continue;
            for (auto* x : *e->extraLists) {
                auto* arr = x ? x->GetByType<RE::ExtraAliasInstanceArray>() : nullptr;
                if (!arr) continue;
                for (auto* d : arr->aliases) {
                    if (d && d->quest && d->quest->IsRunning() && !d->quest->IsCompleted()) {
                        quest = d->quest;
                        return e->object->GetName();
                    }
                }
            }
        }
        return nullptr;
    }

    std::unordered_map<RE::FormID, int> g_seenOff;  // consecutive checks a quest carrier was found switched off

    void ReturnQuestCarriers() {
        auto* tes = RE::TES::GetSingleton();
        if (!tes) return;
        std::vector<RE::NiPointer<RE::TESObjectREFR>> off;
        tes->ForEachReference([&](RE::TESObjectREFR* r) {
            if (r && r->GetFormType() == RE::FormType::ActorCharacter && r->IsDisabled() && !r->IsMarkedForDeletion()) off.emplace_back(r);
            return RE::BSContainer::ForEachResult::kContinue;
        });
        std::unordered_map<RE::FormID, int> now;
        for (auto& r : off) {
            auto* a = r->As<RE::Actor>();
            if (!a || a->IsPlayerRef() || !a->IsDead()) continue;
            constexpr std::uint32_t kStartsDead = 1u << 9;
            if (a->GetFormFlags() & kStartsDead) continue;                 // placed dead and hidden on purpose
            if (a->extraList.HasType<RE::ExtraEnableStateParent>()) continue;  // the level switches it
            RE::TESQuest* q = nullptr;
            const char* item = QuestItem(a, q);
            if (!item) continue;
            const int n = g_seenOff.contains(a->GetFormID()) ? g_seenOff[a->GetFormID()] + 1 : 1;
            now[a->GetFormID()] = n;
            if (n < 2) continue;
            if (n > 5) continue;  // something keeps switching it off: leave it alone
            const auto p = a->GetPosition();
            a->inGameFormFlags.reset(static_cast<RE::TESForm::InGameFormFlag>(8));
            if (auto* g = a->extraList.GetByType<RE::ExtraGhost>()) g->ghost = false;
            a->Enable(false);
            SKSE::log::info("{} [{:08X}] was switched off while carrying \"{}\" ({}, {}). Switched back on at {:.0f}, {:.0f}, {:.0f}: {}", a->GetName(), a->GetFormID(), item,
                q->GetFormEditorID(), q->GetName(), p.x, p.y, p.z, a->IsDisabled() ? "FAILED" : "done");
            if (g_notify) RE::SendHUDMessage::ShowHUDMessage(std::format("{} lies where he fell. The quest item is still there.", a->GetName()).c_str());
        }
        g_seenOff = std::move(now);
    }

    // the engine's own ObjectReference.MoveTo
    void MoveTo(RE::TESObjectREFR* a, RE::TESObjectCELL* cell, RE::TESWorldSpace* ws, const RE::NiPoint3& pos, const RE::NiPoint3& rot) {
        using func_t = void (*)(RE::TESObjectREFR*, const RE::ObjectRefHandle&, RE::TESObjectCELL*, RE::TESWorldSpace*, const RE::NiPoint3&, const RE::NiPoint3&);
        static REL::Relocation<func_t> func{ RELOCATION_ID(56227, 56626) };
        func(a, RE::ObjectRefHandle{}, cell, ws, pos, rot);
    }

    struct Track {
        RE::NiPoint3 alive{};  // last place seen alive
        RE::NiPoint3 fell{};
        bool dead = false;
        int moved = 0;
        RE::TESObjectCELL* cell = nullptr;
    };
    std::unordered_map<RE::FormID, Track> g_track;
    RE::TESObjectCELL* g_cell = nullptr;
    float g_floor = 0.0f;

    void WatchFallen() {
        auto* pl = RE::ProcessLists::GetSingleton();
        auto* tes = RE::TES::GetSingleton();
        auto* player = RE::PlayerCharacter::GetSingleton();
        auto* pc = player ? player->GetParentCell() : nullptr;
        if (!pl || !tes || !pc) return;
        const bool inside = pc->IsInteriorCell();
        if (pc != g_cell) {
            if (inside || (g_cell && g_cell->IsInteriorCell())) g_track.clear();
            g_cell = pc;
            g_floor = 1e9f;
            if (inside) {
                pc->ForEachReference([&](RE::TESObjectREFR* r) {
                    if (r && r->GetFormType() == RE::FormType::Reference && !r->IsDisabled()) g_floor = std::min(g_floor, r->GetPositionZ());
                    return RE::BSContainer::ForEachResult::kContinue;
                });
            }
        }
        if (g_track.size() > 2000) g_track.clear();
        for (auto& h : pl->highActorHandles) {
            auto ap = h.get();
            auto* a = ap.get();
            if (!a || a->IsPlayerRef() || a->IsDisabled() || !a->Is3DLoaded()) continue;
            auto& t = g_track[a->GetFormID()];
            const auto pos = a->GetPosition();
            if (!a->IsDead()) {
                t.dead = false;
                if (!a->AsActorState()->IsFlying()) t.alive = pos;
                continue;
            }
            if (!t.dead) {
                t.dead = true;
                // flying or never seen alive: where it is now
                t.fell = t.alive.x != 0.0f && t.alive.GetDistance(pos) < 700.0f ? t.alive : pos;
                continue;
            }
            bool lost = false;
            if (inside) {
                lost = g_floor < 1e8f && pos.z < g_floor - 400.0f && t.fell.z > g_floor - 100.0f;
            } else {
                float land = 0.0f, landThen = 0.0f;
                lost = pos.z < t.fell.z - 300.0f && tes->GetLandHeight(pos, land) && pos.z < land - 300.0f && tes->GetLandHeight(t.fell, landThen) && t.fell.z > landThen - 100.0f;
            }
            if (!lost || t.moved >= 3) continue;
            ++t.moved;
            auto to = t.fell;
            to.z += 40.0f;
            MoveTo(a, inside ? pc : nullptr, a->GetWorldspace(), to, a->GetAngle());
            SKSE::log::info("{} [{:08X}] fell through at {:.0f}, {:.0f}, {:.0f}. Put back to {:.0f}, {:.0f}, {:.0f}", a->GetName(), a->GetFormID(), pos.x, pos.y, pos.z, to.x, to.y, to.z);
        }
    }

    // ---- lair dragons ---------------------------------------------------------------------------------------------------
    constexpr RE::FormID kCleanupCell = 0x1037E7, kLairKeyword = 0x130E0, kBossType = 0x130F7, kDragonKeyword = 0x35D59, kKilledFaction = 0x35D62;

    struct Lair {
        RE::BGSLocation* loc;
        RE::FormID dragon;
        int tries = 0;
        int waiting = 0;  // checks since Reset was asked for, 0 = not asked
        bool told = false;
        int known = -1;  // was it in memory at the last look
    };
    std::vector<Lair> g_lairList;

    void FindLairs() {
        g_lairList.clear();
        auto* dh = RE::TESDataHandler::GetSingleton();
        for (auto* l : dh->GetFormArray<RE::BGSLocation>()) {
            if (!l || !l->HasKeywordID(kLairKeyword)) continue;
            for (auto& r : l->specialRefs)
                if (r.type && r.type->GetFormID() == kBossType && r.refData.refID) g_lairList.push_back({ l, r.refData.refID });
        }
        SKSE::log::info("{} dragon lairs", g_lairList.size());
    }

    // a function of the dragon's own script, run by the game's script engine
    template <class... Args>
    bool Call(RE::Actor* a, const char* fn, Args... args) {
        auto* svm = RE::SkyrimVM::GetSingleton();
        RE::BSScript::IVirtualMachine* vm = svm ? svm->GetVMRuntimeData().impl.get() : nullptr;
        auto* policy = vm ? vm->GetObjectHandlePolicy() : nullptr;
        if (!policy) return false;
        const auto h = policy->GetHandleForObject(static_cast<RE::VMTypeID>(a->GetFormType()), a);
        RE::BSTSmartPointer<RE::BSScript::Object> obj;
        if (h == policy->EmptyHandle() || !vm->FindBoundObject(h, "dragonActorSCRIPT", obj) || !obj) return false;
        RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> none;
        return vm->DispatchMethodCall1(obj, fn, RE::MakeFunctionArguments(std::move(args)...), none);
    }

    void ReturnLairDragons() {
        auto* cal = RE::Calendar::GetSingleton();
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!cal || !cal->gameDaysPassed) return;
        const auto now = static_cast<std::uint32_t>(cal->gameDaysPassed->value * 24.0f);
        using due_t = bool (*)(RE::Actor*, std::uint32_t, bool);
        static REL::Relocation<due_t> due{ REL::ID(37730) };  // the engine's own "has this creature's clock run out"
        for (auto& l : g_lairList) {
            auto* a = RE::TESForm::LookupByID<RE::Actor>(l.dragon);
            auto* cell = a ? a->GetParentCell() : nullptr;
            const bool parked = cell && cell->GetFormID() == kCleanupCell;
            if (l.known != (a ? 1 : 0)) {  // first look, and each time it comes into or leaves the game's memory
                l.known = a ? 1 : 0;
                SKSE::log::info("{}: dragon [{:08X}] {}, cell {:08X}{}{}", l.loc->GetName(), l.dragon, !a ? "not in memory" : a->IsDead() ? "dead" : "alive", cell ? cell->GetFormID() : 0,
                    parked ? " (hidden cell)" : "", a && a->IsDisabled() ? ", switched off" : "");
            }
            if (!a || a->IsMarkedForDeletion()) continue;
            if (l.waiting) {
                ++l.waiting;
                if (!a->IsDead() && !parked) {
                    // alive again: its script still thinks it is bones
                    const bool state = Call(a, "GotoState", RE::BSFixedString("alive"));
                    if (auto* g = a->extraList.GetByType<RE::ExtraGhost>()) g->ghost = false;
                    if (auto* f = RE::TESForm::LookupByID<RE::TESFaction>(kKilledFaction); f && a->IsInFaction(f)) a->RemoveFromFaction(f);
                    const auto p = a->GetPosition();
                    SKSE::log::info("{}: the dragon [{:08X}] is back at {:.0f}, {:.0f}, {:.0f} (cell {:08X}, script {})", l.loc->GetName(), l.dragon, p.x, p.y, p.z, cell ? cell->GetFormID() : 0, state ? "ready" : "NOT reached");
                    l.waiting = 0;
                } else if (l.waiting == 8 && parked && !a->IsDead()) {
                    // Reset left it in the hidden cell: put it where it was placed
                    auto& d = a->GetActorRuntimeData();
                    auto* ws = d.editorLocForm ? d.editorLocForm->As<RE::TESWorldSpace>() : nullptr;
                    auto* ec = d.editorLocForm ? d.editorLocForm->As<RE::TESObjectCELL>() : nullptr;
                    if (ws || ec) {
                        MoveTo(a, ec, ws, d.editorLocCoord, { 0.0f, 0.0f, d.editorLocRot });
                        SKSE::log::info("{}: the dragon [{:08X}] was still in the hidden cell, moved to {:.0f}, {:.0f}, {:.0f}", l.loc->GetName(), l.dragon, d.editorLocCoord.x, d.editorLocCoord.y, d.editorLocCoord.z);
                    }
                } else if (l.waiting > 20) {
                    SKSE::log::warn("{}: the dragon [{:08X}] did not come back (dead: {}, in the hidden cell: {}), try {}", l.loc->GetName(), l.dragon, a->IsDead(), parked, l.tries);
                    l.waiting = 0;
                }
                continue;
            }
            if (!parked || l.tries >= 3 || !a->GetRace() || !a->GetRace()->HasKeywordID(kDragonKeyword)) continue;
            const bool awake = !a->IsDead();
            if (!awake && !due(a, now, true)) {
                if (!l.told) SKSE::log::info("{}: the dragon [{:08X}] lies in the hidden cell, its clock is still running", l.loc->GetName(), l.dragon);
                l.told = true;
                continue;
            }
            // never in front of the player's eyes: 3500 units (50 m) from the place it was put at
            const auto& home = a->GetActorRuntimeData().editorLocCoord;
            const bool unknown = home.x == 0.0f && home.y == 0.0f;
            if (l.loc->loadedCount > 0 && (unknown || player->GetPosition().GetDistance(home) < 3500.0f)) continue;
            ++l.tries;
            if (Call(a, "Reset", static_cast<RE::TESObjectREFR*>(nullptr))) {
                l.waiting = 1;
                SKSE::log::info("{}: the dragon [{:08X}] {}. Sending it home", l.loc->GetName(), l.dragon, awake ? "is alive but stuck in the hidden cell" : "lies in the hidden cell and its clock has run out");
            } else {
                SKSE::log::warn("{}: the dragon [{:08X}] could not be reset (no dragon script on it)", l.loc->GetName(), l.dragon);
            }
            return;  // one at a time
        }
    }

    void Tick() {
        static int n = 0;
        auto* player = RE::PlayerCharacter::GetSingleton();
        auto* ui = RE::UI::GetSingleton();
        if (!player || !player->Is3DLoaded() || !ui || ui->GameIsPaused() || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)) return;
        ++n;
        if (g_fall) WatchFallen();
        // 1.0.1: the walk over everything around the player waits until the player has been on the same ground for 5 s.
        // Crossing ground quickly, the game's loading threads are filling and emptying exactly those cells.
        static RE::TESObjectCELL* here = nullptr;
        static int settled = 0;
        auto* cell = player->GetParentCell();
        settled = cell && cell == here ? settled + 1 : 0;
        here = cell;
        if (g_quest && settled >= 5 && n % 4 == 0) ReturnQuestCarriers();
        if (g_lairs) ReturnLairDragons();
        if (n % 60 == 0) RaiseCounts();  // in case a script lowered them
    }

    void OnMessage(SKSE::MessagingInterface::Message* m) {
        if (!m) return;
        if (m->type == SKSE::MessagingInterface::kDataLoaded) {
            ReadIni();
            RaiseCounts();
            FindLairs();
        }
        if (m->type == SKSE::MessagingInterface::kPreLoadGame) g_ready = false;
        if (m->type == SKSE::MessagingInterface::kPostLoadGame || m->type == SKSE::MessagingInterface::kNewGame) {
            g_track.clear();
            g_seenOff.clear();
            g_cell = nullptr;
            for (auto& l : g_lairList) l = { l.loc, l.dragon };
            RaiseCounts();
            g_ready = true;
        }
    }
}

SKSEPluginLoad(const SKSE::LoadInterface* skse) {
    SKSE::Init(skse);
    SKSE::log::info("Fallen Remain 1.1.2 loaded.");
    SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
    std::thread([]() {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            if (!g_ready || g_queued) continue;
            if (auto* t = SKSE::GetTaskInterface()) {
                g_queued = true;
                t->AddTask([]() {
                    g_queued = false;
                    if (g_ready) Tick();
                });
            }
        }
    }).detach();
    return true;
}
