// Quest Order Keeper 1.4.0 - SKSE plugin for Skyrim AE 1.7.104. Author: shazarburnt.
//
// Skyrim's "current stage" of a quest is the HIGHEST stage ever done, not the latest one (TESQuest::SetStage, ID 25004, only ever
// raises it). Many quest objects answer only while the current stage is exactly one number. Pick up a quest item, or reach a
// place, before its quest asks for it, and a late stage is done early: from then on the current stage is too high, those objects
// stay silent, and the quest stops although the player did what the marker says.
//   Example: "A Dying Wish" (Bittercup). The Ironwood Fruit sets stage 80. The bowls at the altar want exactly 5.
//
// This plugin listens for the same things those scripts listen for (used, walked into, killed). If the script stayed silent only
// because a later stage was done early, it sets the stage the script would have set. It acts only when ALL of this is true:
//   - the quest runs, the stage the script waits for is done, the stage it would set is not, and the current stage is higher;
//   - an open objective of that quest points at that very thing, or carries the number of the stage waited for;
//   - all of it is still true 1.5 s later, so the game's own way always goes first.
// (1.1.0) "A Dying Wish" gets its altar back: while the quest waits for a bowl, used bowls are drained (the blood has an animation for
// that), the bowls and the quest marker are switched on, and a press of Activate at a bowl counts even if the game sends nothing.
// (1.2.0) ... and its way home. "Return to the mainland with the ingredient" ends at a hidden marker placed on the Dawnstar ferryman of
// Dawnguard's ferry quest. Without that ferryman (ferry overhauls bring their own) the marker is never made and the step cannot end.
// (1.3.0) The guard at the front door. Scripts on items push their quest when the item is picked up, read or put on, no matter if the
// quest has begun. Such a push is held back when the quest has not begun and the push would skip two or more of its objectives (three
// or more for reading and wearing: reading is often the proper start). It is given as soon as the quest has reached the step before,
// if the item is still carried. Held pushes are kept in the SKSE co-save. Quests of the five base game files are never touched: they
// are built for early finds.
// (1.4.0) Quest items stay with you. An item that is held back, and an item of a quest with an open goal, cannot be dropped and is not
// offered in shops, the way the game treats its own quest items. An item held back also cannot be eaten, and is left out at the alchemy
// and enchanting tables. Chests and followers still take it. It is free again when its quest is finished.
// It also writes down every stage that is done out of order, for any quest. No plugin slot, nothing of its own in the save.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <unordered_map>
#include <vector>

#include "Items.h"
#undef GetObject  // the Windows headers rename it

namespace RE {
    struct TESTriggerEnterEvent {  // only named in CommonLib: the trigger and the one who walked in
        NiPointer<TESObjectREFR> a, b;
    };
}

namespace {
    using Clock = std::chrono::steady_clock;
    enum class What { kUse, kEnter, kDeath };

    // shared scripts that compare the current stage with "==" : name, property with the stage waited for, property with the stage to set
    struct Rule {
        const char *script, *look, *set;
        What what;
    };
    constexpr Rule kRules[]{
        { "NEAliasSetStageOnActivateScript", "StageToLookFor", "StageToSet", What::kUse },
        { "AliasAdvanceStage", "StageToLookFor", "StageToSet", What::kUse },
        { "ccBGSSSE001_SetStageOnActivate", "StageToLookFor", "StageToSet", What::kUse },
        { "ccBGSSSE010_SetStageOnActivate", "StageRequired", "StageToSet", What::kUse },
        { "defaultSetStageOnCloseBook", "preReqStage", "StageToSet", What::kUse },
        { "NEAliasSetStageTriggerScript", "CheckForStage", "StageToSet", What::kEnter },
        { "defaultAliasOnDeathScript", "PrerequisiteStage", "StageToSetOnDeath", What::kDeath },
    };

    struct Job {
        RE::FormID quest;
        std::uint32_t alias;
        std::uint16_t look, set;
        const char* script;
        Clock::time_point due;
    };
    std::mutex g_lock;
    std::vector<Job> g_jobs;
    std::set<std::uint64_t> g_told;
    std::atomic<bool> g_ready{ false }, g_queued{ false };

    bool Done(RE::TESQuest* q, std::uint16_t s) {
        static REL::Relocation<bool (*)(RE::TESQuest*, std::uint16_t)> f{ REL::ID(25011) };
        return f(q, s);
    }
    bool SetStage(RE::TESQuest* q, std::uint16_t s) {  // what the console's setstage runs
        static REL::Relocation<bool (*)(RE::TESQuest*, std::uint16_t)> f{ REL::ID(25004) };
        return f(q, s);
    }

    std::string Name(RE::TESQuest* q) {
        const char* n = q->GetFullName();
        if (!n || !*n) n = q->GetFormEditorID();
        return std::format("[{:08X}] {}", q->GetFormID(), n ? n : "");
    }

    // is an open objective of this quest waiting for this alias, or for this stage?
    bool Wanted(RE::TESQuest* q, std::uint32_t alias, std::uint16_t look) {
        for (auto* b : q->objectives) {  // the state the compass itself goes by (ID 25130)
            if (!b || b->state != RE::QUEST_OBJECTIVE_STATE::kDisplayed) continue;
            if (b->index == look) return true;
            for (std::uint32_t i = 0; b->targets && i < b->numTargets; ++i)
                if (b->targets[i] && b->targets[i]->alias == alias) return true;
        }
        return false;
    }

    bool Stuck(RE::TESQuest* q, std::uint32_t alias, std::uint16_t look, std::uint16_t set) {
        return q->IsRunning() && !q->IsCompleted() && q->currentStage > look && Done(q, look) && !Done(q, set) && Wanted(q, alias, look);
    }

    bool ReadInt(RE::BSTSmartPointer<RE::BSScript::Object>& obj, const char* name, std::int32_t& out) {
        const auto* v = obj->GetProperty(name);  // the value itself, no call into the script engine
        if (!v || !v->IsInt()) return false;
        out = v->GetSInt();
        return out >= 0 && out <= 0xFFFF;
    }

    // ---- "A Dying Wish", the altar at the Roadside Ruins -----------------------------------------------------------------
    constexpr const char* kAltarFile = "ccKRTSSE001_Altar.esl";
    struct Bowl {
        RE::FormID use, blood;  // the invisible thing one uses, the blood in the bowl
        std::uint16_t stage;
        const char* name;
    };
    constexpr Bowl kBowls[]{ { 0x813, 0xF06, 10, "Power" }, { 0x814, 0xF05, 20, "Fortune" }, { 0x812, 0xF08, 30, "Nothing" } };
    std::atomic<std::int64_t> g_press{ 0 };  // when Activate was pressed
    std::atomic<int> g_used{ -1 };           // the bowl the game says was used
    int g_near = 0;
    bool g_ready2 = false;
    std::string g_last;

    std::int64_t Now() { return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count(); }

    RE::TESObjectREFR* AltarRef(RE::FormID id) { return RE::TESDataHandler::GetSingleton()->LookupForm<RE::TESObjectREFR>(id, kAltarFile); }

    template <class... Args>
    bool Call(RE::TESQuest* q, const char* script, const char* fn, Args... args) {
        auto* svm = RE::SkyrimVM::GetSingleton();
        RE::BSScript::IVirtualMachine* vm = svm ? svm->GetVMRuntimeData().impl.get() : nullptr;
        auto* policy = vm ? vm->GetObjectHandlePolicy() : nullptr;
        if (!policy) return false;
        const auto h = policy->GetHandleForObject(static_cast<RE::VMTypeID>(RE::TESQuest::FORMTYPE), q);
        RE::BSTSmartPointer<RE::BSScript::Object> obj;
        if (h == policy->EmptyHandle() || !vm->FindBoundObject(h, script, obj) || !obj) return false;
        RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> none;
        return vm->DispatchMethodCall1(obj, fn, RE::MakeFunctionArguments(std::move(args)...), none);
    }

    bool AltarWaits(RE::TESQuest* q) { return q && q->IsRunning() && !q->IsCompleted() && Done(q, 5) && !Done(q, 10) && !Done(q, 20) && !Done(q, 30) && !Done(q, 6) && !Done(q, 7); }

    // the bowl closest to where one looks, -1 = none within 12 degrees and reach
    int Aimed(RE::PlayerCharacter* player) {
        auto* cam = RE::PlayerCamera::GetSingleton();
        const auto* root = cam ? cam->cameraRoot.get() : nullptr;
        const auto pitch = player->data.angle.x, yaw = player->data.angle.z;
        const RE::NiPoint3 eye = player->GetPosition() + RE::NiPoint3{ 0.0f, 0.0f, 110.0f };
        const RE::NiPoint3 body{ std::sin(yaw) * std::cos(pitch), std::cos(yaw) * std::cos(pitch), -std::sin(pitch) };
        int best = -1;
        float cosBest = 0.978f;
        for (int pass = 0; pass < 2 && best < 0; ++pass) {
            if (!pass && !root) continue;
            const auto from = pass ? eye : root->world.translate;
            const auto dir = pass ? body : root->world.rotate.GetVectorY();
            for (int i = 0; i < 3; ++i) {
                auto* r = AltarRef(kBowls[i].use);
                if (!r || r->GetPosition().GetDistance(player->GetPosition()) > 250.0f) continue;
                auto to = r->GetPosition() - from;
                const float len = to.Length();
                const float c = len > 1.0f ? (to.x * dir.x + to.y * dir.y + to.z * dir.z) / len : 1.0f;
                if (c > cosBest) cosBest = c, best = i;
            }
        }
        return best;
    }

    void Altar(RE::UI* ui) {
        auto* dh = RE::TESDataHandler::GetSingleton();
        auto* player = RE::PlayerCharacter::GetSingleton();
        auto* q = dh ? dh->LookupForm<RE::TESQuest>(0xD63, kAltarFile) : nullptr;
        auto* middle = q ? AltarRef(0x814) : nullptr;
        if (!middle || !player || !player->Is3DLoaded()) return;
        const bool waits = AltarWaits(q);
        const bool near_ = player->GetWorldspace() && player->GetWorldspace() == middle->GetWorldspace() && player->GetPosition().GetDistance(middle->GetPosition()) < 3000.0f;
        if (!waits || !near_) {
            g_near = 0;
            g_press = 0;
            g_used = -1;
            if (!near_) g_ready2 = false;
            return;
        }
        std::string s = std::format("Altar: quest at {}, tracked {}, marker for the bowls {}", q->currentStage, q->IsActive(), Wanted(q, 0xFFFF, 5) ? "on" : "off");
        bool loaded = true;
        for (auto& b : kBowls) {
            auto *u = AltarRef(b.use), *l = AltarRef(b.blood);
            loaded = loaded && l && l->Is3DLoaded();
            s += std::format(" | {}: {}, {}, blood {}", b.name, !u ? "missing" : u->IsDisabled() ? "OFF" : "on", u && u->Is3DLoaded() ? "in view" : "not in view", l && l->Is3DLoaded() ? "loaded" : "not loaded");
        }
        if (s != g_last) SKSE::log::info("{}", g_last = s);

        if (!g_ready2 && loaded && ++g_near >= 4) {  // 2 s after the place came up
            g_ready2 = true;
            for (auto& b : kBowls) {
                auto *u = AltarRef(b.use), *l = AltarRef(b.blood);
                const bool off = u && u->IsDisabled();
                if (off) u->Enable(false);
                const bool drained = l && l->NotifyAnimationGraph("Away");
                SKSE::log::info("  {}: {}, blood drained: {}", b.name, off ? "switched on" : "was on", drained);
            }
            const char* script = "ccKRTSSE001_QF_01000D63";
            const bool o = Call(q, script, "SetObjectiveDisplayed", std::int32_t{ 5 }, true, true), t = Call(q, script, "SetActive", true);
            SKSE::log::info("  marker asked for: {}, {}", o, t);
        }

        int bowl = g_used.exchange(-1);
        const char* how = "used";
        if (bowl < 0) {
            const auto pressed = g_press.load();
            if (!pressed || Now() - pressed < 700) return;
            g_press = 0;
            if (Now() - pressed > 3000 || ui->IsMenuOpen(RE::DialogueMenu::MENU_NAME)) return;
            bowl = Aimed(player);
            how = "aimed at";
            SKSE::log::info("Activate pressed near the altar: {}", bowl < 0 ? "not at a bowl" : kBowls[bowl].name);
            if (bowl < 0) return;
            if (auto* l = AltarRef(kBowls[bowl].blood)) l->NotifyAnimationGraph("Play");
        }
        const bool ok = SetStage(q, kBowls[bowl].stage);
        SKSE::log::info("Bowl of {} {}: stage {} {}.", kBowls[bowl].name, how, kBowls[bowl].stage, ok ? "done" : "refused");
    }

    int g_homeTicks = 0;

    // The fruit was picked (80), the letter of the temple was read (9, 60): one stands on the mainland with everything the soup takes.
    void Homecoming() {
        auto* dh = RE::TESDataHandler::GetSingleton();
        auto* player = RE::PlayerCharacter::GetSingleton();
        auto* q = dh ? dh->LookupForm<RE::TESQuest>(0xD63, kAltarFile) : nullptr;
        if (!q || !player || !q->IsRunning() || q->IsCompleted() || !Done(q, 80) || !Done(q, 9) || !Done(q, 60) || Done(q, 90)) {
            g_homeTicks = 0;
            return;
        }
        if (++g_homeTicks < 10) return;  // 5 s, the game's own way first
        g_homeTicks = 0;
        RE::ObjectRefHandle marker;
        {
            RE::BSReadLockGuard l(q->aliasAccessLock);
            if (auto it = q->refAliasMap.find(30); it != q->refAliasMap.end()) marker = it->second;  // DawnstarMarker
        }
        if (marker.get()) return;  // it exists, going there works
        const char* script = "ccKRTSSE001_QF_01000D63";
        const bool a = Call(q, script, "SetObjectiveCompleted", std::int32_t{ 60 }, true);
        const bool ok = SetStage(q, 90);
        SKSE::log::info("{}: the marker at the Dawnstar ferry was never made. Letter read and fruit picked, so stage 90 {} (ferry objective closed: {}).", Name(q), ok ? "done" : "refused", a);
    }

    void AltarUsed(RE::TESObjectREFR* ref) {
        for (int i = 0; i < 3; ++i)
            if (ref == AltarRef(kBowls[i].use)) {
                SKSE::log::info("The game reports: bowl of {} used.", kBowls[i].name);
                g_used = i;
            }
    }

    class PressSink : public RE::BSTEventSink<RE::InputEvent*> {
    public:
        RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* e, RE::BSTEventSource<RE::InputEvent*>*) override {
            auto* names = RE::UserEvents::GetSingleton();
            for (auto* i = e && names ? *e : nullptr; i; i = i->next) {
                auto* b = i->AsButtonEvent();
                if (b && b->IsDown() && b->QUserEvent() == names->activate) g_press = Now();
            }
            return RE::BSEventNotifyControl::kContinue;
        }
        static PressSink* Get() {
            static PressSink s;
            return &s;
        }
    };

    void Look(RE::TESObjectREFR* ref, What what) {
        if (!g_ready || !ref) return;
        auto* svm = RE::SkyrimVM::GetSingleton();
        RE::BSScript::IVirtualMachine* vm = svm ? svm->GetVMRuntimeData().impl.get() : nullptr;
        auto* policy = vm ? vm->GetObjectHandlePolicy() : nullptr;
        auto* extra = policy ? ref->extraList.GetByType<RE::ExtraAliasInstanceArray>() : nullptr;
        if (!extra) return;
        std::vector<std::pair<RE::TESQuest*, const RE::BGSBaseAlias*>> found;
        {
            RE::BSReadLockGuard l(extra->lock);
            for (auto* a : extra->aliases)
                if (a && a->quest && a->alias) found.emplace_back(a->quest, a->alias);
        }
        for (auto& [q, alias] : found) {
            const auto h = policy->GetHandleForObject(RE::BGSRefAlias::VMTYPEID, alias);
            if (h == policy->EmptyHandle()) continue;
            for (auto& r : kRules) {
                if (r.what != what) continue;
                RE::BSTSmartPointer<RE::BSScript::Object> obj;
                if (!vm->FindBoundObject(h, r.script, obj) || !obj) continue;
                std::int32_t look = -1, set = -1;
                if (!ReadInt(obj, r.look, look) || !ReadInt(obj, r.set, set)) {
                    SKSE::log::info("{} alias {} ({}): no stage numbers in it", Name(q), alias->aliasID, r.script);
                    continue;
                }
                const auto x = static_cast<std::uint16_t>(look), y = static_cast<std::uint16_t>(set);
                const bool stuck = Stuck(q, alias->aliasID, x, y);
                SKSE::log::info("{} alias {} ({}): waits for stage {}, would set {}; the game counts {}{}", Name(q), alias->aliasID, r.script, x, y, q->currentStage,
                    stuck ? ". Stuck." : "");
                if (!stuck) continue;
                std::scoped_lock l(g_lock);
                g_jobs.push_back({ q->GetFormID(), alias->aliasID, x, y, r.script, Clock::now() + std::chrono::milliseconds(1500) });
            }
        }
    }

    // ---- the guard: items that push a quest which has not begun ---------------------------------------------------------------
    struct Held {
        RE::FormID quest, item;
        std::uint16_t stage, before;  // the stage held back; the step the quest must have reached
        std::uint8_t carry;           // 1 = picked up, must still be carried
    };
    std::recursive_mutex g_guard;         // the two lists below
    std::vector<Held> g_held;
    std::vector<RE::VMStackID> g_answer;  // scripts waiting for the answer of a call held back

    // which items are quest items. Never call the engine while this lock is held: shops and tables ask in the middle of their own work.
    std::mutex g_small;
    std::vector<RE::FormID> g_heldItems;                                // items of g_held
    std::unordered_map<RE::FormID, std::vector<RE::FormID>> g_questOf;  // item -> the quests its scripts push

    void Mark() {  // after every change of g_held, with g_guard held
        std::scoped_lock l(g_small);
        g_heldItems.clear();
        for (auto& h : g_held) g_heldItems.push_back(h.item);
    }
    void Tie(RE::FormID item, RE::FormID quest) {
        std::scoped_lock l(g_small);
        auto& v = g_questOf[item];
        if (std::find(v.begin(), v.end(), quest) == v.end()) v.push_back(quest);
    }

    bool HasStage(RE::TESQuest* q, std::uint16_t s) {
        if (q->executedStages)
            for (auto& e : *q->executedStages)
                if (e.data.index == s) return true;
        if (q->waitingStages)
            for (auto* e : *q->waitingStages)
                if (e && e->data.index == s) return true;
        return false;
    }

    // the item a script object belongs to: a thing in the world, or one with a number of its own in somebody's bags
    RE::TESForm* ItemOf(RE::VMHandle h) {
        auto* f = RE::TESForm::LookupByID(static_cast<RE::FormID>(h & 0xFFFFFFFF));
        const auto number = static_cast<std::uint16_t>(h >> 32);
        if (!f) return nullptr;
        auto* ref = f->As<RE::TESObjectREFR>();
        if (number == 0xFFFF) return ref ? ref->GetBaseObject() : f->As<RE::TESBoundObject>();
        auto* bags = ref ? ref->GetInventoryChanges(true) : nullptr;
        if (!bags || !bags->entryList) return nullptr;
        for (auto* e : *bags->entryList) {
            if (!e || !e->extraLists) continue;
            for (auto* x : *e->extraLists) {
                auto* u = x ? x->GetByType<RE::ExtraUniqueID>() : nullptr;
                if (u && u->uniqueID == number) return e->object;
            }
        }
        return nullptr;
    }

    bool BaseGame(RE::TESQuest* q) {
        auto* f = q->GetFile(0);
        const std::string_view n = f ? std::string_view(f->fileName) : std::string_view();
        for (auto b : { "Skyrim.esm", "Update.esm", "Dawnguard.esm", "HearthFires.esm", "Dragonborn.esm" })
            if (_stricmp(std::string(n).c_str(), b) == 0) return true;
        return n.empty();
    }

    // the step before the stage, 0 = do not hold
    std::uint16_t StepBefore(RE::TESQuest* q, std::uint16_t stage, std::size_t skips) {
        std::size_t n = 0;
        std::uint16_t first = 0xFFFF, last = 0;
        for (auto* o : q->objectives) {
            if (!o || o->index == 0 || o->index >= stage || !HasStage(q, o->index)) continue;
            if (o->state != RE::QUEST_OBJECTIVE_STATE::kDormant) return 0;  // has begun
            ++n;
            first = std::min(first, o->index);
            last = std::max(last, o->index);
        }
        if (n < skips) return 0;
        if (q->executedStages)
            for (auto& e : *q->executedStages)
                if (e.data.index >= first) return 0;  // has begun
        return last;
    }

    bool Reached(RE::TESQuest* q, const Held& h) {
        if (Done(q, h.before)) return true;
        if (q->executedStages)
            for (auto& e : *q->executedStages)
                if (e.data.index >= h.before && e.data.index != h.stage) return true;
        return false;
    }

    RE::TESQuest* DyingWish() { return RE::TESDataHandler::GetSingleton()->LookupForm<RE::TESQuest>(0xD63, kAltarFile); }
    bool IsFerry(RE::TESQuest* q) { return q == RE::TESDataHandler::GetSingleton()->LookupForm<RE::TESQuest>(0xA7B, kAltarFile); }

    bool Hold(RE::TESQuest* q, std::uint16_t stage, const RE::BSScript::StackFrame& frame) {
        if (!g_ready || !q || q->IsCompleted()) return false;
        // who started this: the outermost call must be an event of an item
        const RE::BSScript::StackFrame* f = &frame;
        for (int i = 0; i < 32 && f->previousFrame; ++i) f = f->previousFrame;
        if (f == &frame || !f->owningFunction || !f->owningObjectType) return false;
        const char* event = f->owningFunction->GetName().c_str();
        if (!event) return false;
        const bool taken = _stricmp(event, "OnContainerChanged") == 0;
        if (!taken && _stricmp(event, "OnRead") != 0 && _stricmp(event, "OnEquipped") != 0) return false;
        bool thing = false;
        const char* script = f->owningObjectType->GetName();
        for (const RE::BSScript::ObjectTypeInfo* t = f->owningObjectType.get(); t; t = t->GetParent()) {
            if (_stricmp(t->GetName(), "Actor") == 0) return false;
            thing = thing || _stricmp(t->GetName(), "ObjectReference") == 0;
        }
        if (!thing || _strnicmp(script, "TCIY_", 5) == 0) return false;  // The Choice Is Yours asks first: that is a proper start
        auto self = f->self.IsObject() ? f->self.GetObject() : nullptr;
        auto* item = self ? ItemOf(self->GetHandle()) : nullptr;
        if (item) Tie(item->GetFormID(), q->GetFormID());
        if (Done(q, stage) || BaseGame(q)) return false;

        std::uint16_t before = 0;
        if (IsFerry(q)) {  // the Ironwood Fruit pushes A Dying Wish through its ferry quest, which has no objectives of its own
            auto* w = DyingWish();
            if (stage == 100 && w && w->IsRunning() && !w->IsCompleted() && !Done(w, 60)) before = 60;
        } else {
            before = StepBefore(q, stage, taken ? 2 : 3);
        }
        if (!before) return false;
        if (!item) {
            SKSE::log::info("{} stage {} from {}.{}: item not known, let through.", Name(q), stage, script, event);
            return false;
        }
        {
            std::scoped_lock l(g_guard);
            for (auto& h : g_held)
                if (h.quest == q->GetFormID() && h.stage == stage) return true;
            g_held.push_back({ q->GetFormID(), item->GetFormID(), stage, before, static_cast<std::uint8_t>(taken) });
            Mark();
        }
        const char* n = item->GetName();
        SKSE::log::info("HELD: {} stage {} from [{:08X}] {} ({}.{}). The quest has not begun; it comes after step {}.", Name(q), stage, item->GetFormID(), n ? n : "", script, event, before);
        if (taken && n && *n) RE::SendHUDMessage::ShowHUDMessage(std::format("{}: part of a quest you have not started. Keep it.", n).c_str());
        return true;
    }

    // Quest.SetCurrentStageID, the native under Papyrus' SetStage (table 218761, shared by all "bool latent(Quest, int)")
    struct StageCall {
        static bool thunk(RE::BSScript::NF_util::NativeFunctionBase* self, RE::BSScript::Variable& base, RE::BSScript::Internal::VirtualMachine* vm, RE::VMStackID stack,
            RE::BSScript::Variable& result, const RE::BSScript::StackFrame& frame) {
            if (g_ready && frame.size > 0 && _stricmp(self->GetName().c_str(), "SetCurrentStageID") == 0) {
                const auto& arg = frame.GetStackFrameVariable(0, frame.GetPageForFrame());
                const auto stage = arg.IsInt() ? arg.GetSInt() : -1;
                if (stage > 0 && stage <= 0xFFFF && Hold(base.Unpack<RE::TESQuest*>(), static_cast<std::uint16_t>(stage), frame)) {
                    std::scoped_lock l(g_guard);
                    g_answer.push_back(stack);  // the script waits; it is told "no" in a moment
                    result.SetBool(true);       // = the call has begun
                    return true;
                }
            }
            return func(self, base, vm, stack, result, frame);
        }
        static inline REL::Relocation<decltype(thunk)> func;
    };

    void Answer() {
        std::vector<RE::VMStackID> ids;
        {
            std::scoped_lock l(g_guard);
            ids = std::exchange(g_answer, {});
        }
        if (ids.empty()) return;
        auto* svm = RE::SkyrimVM::GetSingleton();
        RE::BSScript::IVirtualMachine* vm = svm ? svm->GetVMRuntimeData().impl.get() : nullptr;
        if (!vm) return;
        for (auto id : ids) vm->ReturnLatentResult<bool>(id, false);
    }

    void Release() {
        static int n = 0;
        std::unique_lock l(g_guard);
        if (g_held.empty() || ++n % 4) return;  // every 2 s
        auto* player = RE::PlayerCharacter::GetSingleton();
        std::size_t best = g_held.size();
        for (std::size_t i = 0; i < g_held.size(); ++i) {
            auto& h = g_held[i];
            auto* q = RE::TESForm::LookupByID<RE::TESQuest>(h.quest);
            if (!q || q->IsCompleted() || Done(q, h.stage)) {
                SKSE::log::info("No longer needed: {} stage {}.", q ? Name(q) : "a quest that is gone", h.stage);
                g_held.erase(g_held.begin() + static_cast<std::ptrdiff_t>(i));
                Mark();
                return;
            }
            auto* w = IsFerry(q) ? DyingWish() : nullptr;
            if (!q->IsRunning() || !(w ? Done(w, h.before) : Reached(q, h))) continue;
            if (best == g_held.size() || h.stage < g_held[best].stage) best = i;
        }
        if (best == g_held.size()) return;
        const auto h = g_held[best];
        if (h.carry) {
            auto* item = RE::TESForm::LookupByID<RE::TESBoundObject>(h.item);
            const auto counts = player && item ? player->GetInventoryCounts([&](RE::TESBoundObject& o) { return &o == item; }) : RE::TESObjectREFR::InventoryCountMap{};
            const auto it = counts.find(item);
            if (it == counts.end() || it->second < 1) {  // not carried: ask again later, let the others go first
                std::rotate(g_held.begin() + static_cast<std::ptrdiff_t>(best), g_held.begin() + static_cast<std::ptrdiff_t>(best) + 1, g_held.end());
                return;
            }
        }
        g_held.erase(g_held.begin() + static_cast<std::ptrdiff_t>(best));
        Mark();
        l.unlock();  // the engine takes its own locks from here on
        auto* q = RE::TESForm::LookupByID<RE::TESQuest>(h.quest);
        const bool ok = SetStage(q, h.stage);
        SKSE::log::info("GIVEN: {} stage {}, its step has come ({}).", Name(q), h.stage, ok ? "done" : "refused");
    }

    // ---- quest items stay with the player
    bool HeldItem(RE::TESForm* item) {
        std::scoped_lock l(g_small);
        return item && std::find(g_heldItems.begin(), g_heldItems.end(), item->GetFormID()) != g_heldItems.end();
    }
    bool OpenGoal(RE::TESQuest* q) {
        if (!q || !q->IsRunning() || q->IsCompleted()) return false;
        for (auto* o : q->objectives)
            if (o && o->state == RE::QUEST_OBJECTIVE_STATE::kDisplayed) return true;
        return false;
    }
    bool Locked(RE::InventoryEntryData* e) {
        if (!g_ready || !e || !e->object) return false;
        if (HeldItem(e->object)) return true;
        std::vector<RE::FormID> quests;
        {
            std::scoped_lock l(g_small);
            if (auto it = g_questOf.find(e->object->GetFormID()); it != g_questOf.end()) quests = it->second;
        }
        for (auto id : quests)
            if (OpenGoal(RE::TESForm::LookupByID<RE::TESQuest>(id))) return true;
        if (e->extraLists)
            for (auto* x : *e->extraLists)  // the very thing a quest has picked, also when its maker forgot to mark it
                if (auto* a = x ? x->GetByType<RE::ExtraAliasInstanceArray>() : nullptr) {
                    RE::BSReadLockGuard l(a->lock);
                    for (auto* d : a->aliases)
                        if (d && OpenGoal(d->quest)) return true;
                }
        return false;
    }
    void Say(RE::InventoryEntryData* e, const char* what) {
        static std::set<std::pair<RE::FormID, const char*>> told;  // menus only: one thread
        if (told.size() < 500 && told.insert({ e->object->GetFormID(), what }).second)
            SKSE::log::info("KEPT ({}): [{:08X}] {}", what, e->object->GetFormID(), e->object->GetName() ? e->object->GetName() : "");
    }

    // "is this a quest item?" (ID 16005), asked in five places
    struct Drop {  // inventory, drop: the game shows its own message
        static bool thunk(RE::InventoryEntryData* e) {
            if (func(e)) return true;
            if (!Locked(e)) return false;
            Say(e, "drop");
            return true;
        }
        static inline REL::Relocation<decltype(thunk)> func;
    };
    struct ShopAgain {  // shop list, the player's side, after a sale
        static bool thunk(RE::InventoryEntryData* e) { return func(e) || Locked(e); }
        static inline REL::Relocation<decltype(thunk)> func;
    };
    template <int N>
    struct Table {  // alchemy, enchanting
        static bool thunk(RE::InventoryEntryData* e) { return func(e) || (g_ready && e && HeldItem(e->object)); }
        static inline REL::Relocation<decltype(thunk)> func;
    };
    struct Shop {  // shop list: may this item be shown? The visitor's second field says whose bags these are
        static bool thunk(void* visitor, RE::InventoryEntryData* e) {
            if (visitor && e && static_cast<std::uint8_t*>(visitor)[8] == 0 && Locked(e)) {
                Say(e, "shop");
                return false;
            }
            return func(visitor, e);
        }
        static inline REL::Relocation<decltype(thunk)> func;
    };
    struct Eat {  // an actor uses an item
        static void thunk(RE::Actor* a, RE::TESBoundObject* o, void* how) {
            if (g_ready && a && o && a->IsPlayerRef() && (o->Is(RE::FormType::Ingredient) || o->Is(RE::FormType::AlchemyItem)) && HeldItem(o)) {
                auto* g = RE::GameSettingCollection::GetSingleton();
                auto* t = g ? g->GetSetting("sNoEatQuestItem") : nullptr;
                const char* text = t ? t->GetString() : nullptr;
                RE::SendHUDMessage::ShowHUDMessage(text && *text ? text : "You cannot eat quest items.");
                return;
            }
            func(a, o, how);
        }
        static inline REL::Relocation<decltype(thunk)> func;
    };

    template <class T>
    void Hook(std::uint64_t id, std::ptrdiff_t at, const char* what) {
        const auto a = REL::Relocation<std::uintptr_t>(REL::ID(id), at).address();
        if (*reinterpret_cast<std::uint8_t*>(a) != 0xE8) {
            SKSE::log::warn("Quest items: {} is not where it should be, left alone.", what);
            return;
        }
        T::func = SKSE::GetTrampoline().write_call<5>(a, T::thunk);
    }
    void KeepHooks() {
        SKSE::AllocTrampoline(6 * 14);
        Hook<Drop>(51857, 0x34, "drop");
        Hook<Shop>(50962, 0xA6, "shop");
        Hook<ShopAgain>(50960, 0x1DF, "shop after a sale");
        Hook<Table<0>>(51358, 0x106, "alchemy");
        Hook<Table<1>>(51359, 0x140, "enchanting");
        Hook<Eat>(38929, 0x289, "eat");
        SKSE::log::info("Quest items stay with you: on.");
    }
    void KnownItems() {
        auto* d = RE::TESDataHandler::GetSingleton();
        std::size_t n = 0;
        for (auto& r : items::kRow) {
            auto* i = d->LookupForm(r.item, items::kFile[r.itemFile]);
            auto* q = d->LookupForm<RE::TESQuest>(r.quest, items::kFile[r.questFile]);
            if (!i || !q || !i->IsBoundObject()) continue;
            Tie(i->GetFormID(), q->GetFormID());
            ++n;
        }
        // the Ironwood Fruit pushes the ferry quest, but it belongs to A Dying Wish
        auto* fruit = d->LookupForm(0xF0F, kAltarFile);
        if (auto* w = DyingWish(); fruit && w) Tie(fruit->GetFormID(), w->GetFormID());
        SKSE::log::info("Quest items known: {} of {}.", n, std::size(items::kRow));
    }

    constexpr std::uint32_t kSaveID = 'QOKP', kHeldRec = 'HELD', kWaitRec = 'WAIT';
    void OnSave(SKSE::SerializationInterface* f) {
        std::scoped_lock l(g_guard);
        if (f->OpenRecord(kHeldRec, 1)) {
            f->WriteRecordData(static_cast<std::uint32_t>(g_held.size()));
            for (auto& h : g_held) {
                f->WriteRecordData(h.quest);
                f->WriteRecordData(h.item);
                f->WriteRecordData(h.stage);
                f->WriteRecordData(h.before);
                f->WriteRecordData(h.carry);
            }
        }
        if (f->OpenRecord(kWaitRec, 1)) {
            f->WriteRecordData(static_cast<std::uint32_t>(g_answer.size()));
            for (auto id : g_answer) f->WriteRecordData(static_cast<std::uint32_t>(id));
        }
    }
    void OnRevert(SKSE::SerializationInterface*) {
        std::scoped_lock l(g_guard);
        g_held.clear();
        Mark();
        g_answer.clear();
    }
    void OnLoad(SKSE::SerializationInterface* f) {
        std::scoped_lock l(g_guard);
        std::uint32_t type = 0, version = 0, length = 0, n = 0;
        while (f->GetNextRecordInfo(type, version, length)) {
            if (version != 1 || !f->ReadRecordData(n)) continue;
            for (std::uint32_t i = 0; i < n && i < 4096; ++i) {
                if (type == kWaitRec) {
                    std::uint32_t id = 0;
                    if (f->ReadRecordData(id)) g_answer.push_back(id);
                } else if (type == kHeldRec) {
                    Held h{};
                    f->ReadRecordData(h.quest);
                    f->ReadRecordData(h.item);
                    f->ReadRecordData(h.stage);
                    f->ReadRecordData(h.before);
                    if (!f->ReadRecordData(h.carry)) break;
                    if (f->ResolveFormID(h.quest, h.quest) && f->ResolveFormID(h.item, h.item)) g_held.push_back(h);
                }
            }
        }
        Mark();
        for (auto& h : g_held)
            if (auto* q = RE::TESForm::LookupByID<RE::TESQuest>(h.quest)) SKSE::log::info("Still held: {} stage {} until step {}.", Name(q), h.stage, h.before);
    }

    void Work() {
        Answer();
        auto* ui = RE::UI::GetSingleton();
        if (!ui || ui->GameIsPaused() || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)) return;
        Altar(ui);
        Homecoming();
        Release();
        std::vector<Job> now;
        {
            std::scoped_lock l(g_lock);
            const auto t = Clock::now();
            std::erase_if(g_jobs, [&](const Job& j) {
                if (j.due > t) return false;
                now.push_back(j);
                return true;
            });
        }
        for (auto& j : now) {
            auto* q = RE::TESForm::LookupByID<RE::TESQuest>(j.quest);
            if (!q || !Stuck(q, j.alias, j.look, j.set)) continue;  // the game did it, or another choice was made first
            const bool ok = SetStage(q, j.set);
            SKSE::log::info("{}: set stage {} for it ({}).", Name(q), j.set, ok ? "done" : "refused");
        }
    }

    class Sink : public RE::BSTEventSink<RE::TESActivateEvent>, public RE::BSTEventSink<RE::TESTriggerEnterEvent>, public RE::BSTEventSink<RE::TESDeathEvent>,
                 public RE::BSTEventSink<RE::TESQuestStageEvent> {
    public:
        RE::BSEventNotifyControl ProcessEvent(const RE::TESActivateEvent* e, RE::BSTEventSource<RE::TESActivateEvent>*) override {
            if (e && e->actionRef && e->actionRef->IsPlayerRef() && g_ready) {
                AltarUsed(e->objectActivated.get());
                Look(e->objectActivated.get(), What::kUse);
            }
            return RE::BSEventNotifyControl::kContinue;
        }
        RE::BSEventNotifyControl ProcessEvent(const RE::TESTriggerEnterEvent* e, RE::BSTEventSource<RE::TESTriggerEnterEvent>*) override {
            if (e && e->a && e->b && e->a->IsPlayerRef() != e->b->IsPlayerRef()) Look(e->a->IsPlayerRef() ? e->b.get() : e->a.get(), What::kEnter);
            return RE::BSEventNotifyControl::kContinue;
        }
        RE::BSEventNotifyControl ProcessEvent(const RE::TESDeathEvent* e, RE::BSTEventSource<RE::TESDeathEvent>*) override {
            if (e && !e->dead) Look(e->actorDying.get(), What::kDeath);
            return RE::BSEventNotifyControl::kContinue;
        }
        RE::BSEventNotifyControl ProcessEvent(const RE::TESQuestStageEvent* e, RE::BSTEventSource<RE::TESQuestStageEvent>*) override {
            if (!e || !g_ready) return RE::BSEventNotifyControl::kContinue;
            auto* q = RE::TESForm::LookupByID<RE::TESQuest>(e->formID);
            if (!q || q->currentStage <= e->stage) return RE::BSEventNotifyControl::kContinue;
            std::scoped_lock l(g_lock);
            if (g_told.size() < 1000 && g_told.insert(static_cast<std::uint64_t>(e->formID) << 16 | e->stage).second)
                SKSE::log::info("Out of order: {} did stage {} while the game counts {}.", Name(q), e->stage, q->currentStage);
            return RE::BSEventNotifyControl::kContinue;
        }
        static Sink* Get() {
            static Sink s;
            return &s;
        }
    };

    void OnMessage(SKSE::MessagingInterface::Message* m) {
        if (!m) return;
        if (m->type == SKSE::MessagingInterface::kDataLoaded) {
            if (auto* h = RE::ScriptEventSourceHolder::GetSingleton()) {
                h->AddEventSink<RE::TESActivateEvent>(Sink::Get());
                h->AddEventSink<RE::TESTriggerEnterEvent>(Sink::Get());
                h->AddEventSink<RE::TESDeathEvent>(Sink::Get());
                h->AddEventSink<RE::TESQuestStageEvent>(Sink::Get());
                if (auto* in = RE::BSInputDeviceManager::GetSingleton()) in->AddEventSink(PressSink::Get());
                SKSE::log::info("Listening.");
                KnownItems();
            }
        }
        if (m->type == SKSE::MessagingInterface::kPreLoadGame) {
            g_ready = false;
            std::scoped_lock l(g_lock);
            g_jobs.clear();
            g_press = 0;
            g_used = -1;
            g_near = 0;
            g_homeTicks = 0;
            g_ready2 = false;
            g_last.clear();
        }
        if (m->type == SKSE::MessagingInterface::kPostLoadGame || m->type == SKSE::MessagingInterface::kNewGame) g_ready = true;
    }
}

SKSEPluginLoad(const SKSE::LoadInterface* skse) {
    SKSE::Init(skse);
    SKSE::log::info("Quest Order Keeper 1.4.0 loaded.");
    if (REL::Module::get().version() != REL::Version(1, 7, 104, 0)) {
        SKSE::log::warn("Made for Skyrim 1.7.104 only. Doing nothing.");
        return true;
    }
    SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
    if (auto* f = SKSE::GetSerializationInterface()) {
        f->SetUniqueID(kSaveID);
        f->SetSaveCallback(OnSave);
        f->SetLoadCallback(OnLoad);
        f->SetRevertCallback(OnRevert);
        REL::Relocation<std::uintptr_t> table{ REL::ID(218761) };
        StageCall::func = table.write_vfunc(0x16, StageCall::thunk);
        SKSE::log::info("Item guard on.");
        KeepHooks();
    }
    std::thread([]() {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            if (!g_ready || g_queued) continue;
            if (auto* t = SKSE::GetTaskInterface()) {
                g_queued = true;
                t->AddTask([]() {
                    g_queued = false;
                    if (g_ready) Work();
                });
            }
        }
    }).detach();
    return true;
}
