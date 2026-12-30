// Fallen Remain 1.0.0 - SKSE plugin for Skyrim AE 1.7.104. Author: shazarburnt.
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
    bool g_quest = true, g_fall = true, g_notify = true;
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

    void Tick() {
        static int n = 0;
        auto* player = RE::PlayerCharacter::GetSingleton();
        auto* ui = RE::UI::GetSingleton();
        if (!player || !player->Is3DLoaded() || !ui || ui->GameIsPaused() || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)) return;
        ++n;
        if (g_fall) WatchFallen();
        if (g_quest && n % 4 == 0) ReturnQuestCarriers();
        if (n % 60 == 0) RaiseCounts();  // in case a script lowered them
    }

    void OnMessage(SKSE::MessagingInterface::Message* m) {
        if (!m) return;
        if (m->type == SKSE::MessagingInterface::kDataLoaded) {
            ReadIni();
            RaiseCounts();
        }
        if (m->type == SKSE::MessagingInterface::kPreLoadGame) g_ready = false;
        if (m->type == SKSE::MessagingInterface::kPostLoadGame || m->type == SKSE::MessagingInterface::kNewGame) {
            g_track.clear();
            g_seenOff.clear();
            g_cell = nullptr;
            RaiseCounts();
            g_ready = true;
        }
    }
}

SKSEPluginLoad(const SKSE::LoadInterface* skse) {
    SKSE::Init(skse);
    SKSE::log::info("Fallen Remain 1.0.0 loaded.");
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
