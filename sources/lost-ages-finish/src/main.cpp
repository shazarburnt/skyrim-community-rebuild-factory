// Lost Ages Finish 1.0.0 - SKSE plugin for Skyrim AE 1.7.104. Author: shazarburnt.
//
// "Lost to the Ages" (DLC1LD, Dawnguard.esm 0x5817) can stick at the Aetherium Forge.
//
// Stage 225 ("made something of aetherium") is set by a one-shot helper quest that reacts to ANY item the player makes while an
// Aetherium item is in the inventory. If it fires before the forge fight, it runs the finale (DLC1LD_Bthalft stage 90) too early
// or not at all, and it never fires again: the piece is made at the forge, and nothing happens. Katria does not come, the stairs
// stay down, and "setstage DLC1LD 225" does nothing because 225 is already done.
//
// This plugin runs the rest of that stage once, exactly as the game's own fragment does it:
//   objectives 220 and 225 done; crown made -> DLC1LD_Postquest stage 0 (gives the crown its power); DLC1LD_Bthalft stage 90.
// If Katria then never gets to speak (4 minutes in the forge hall without a word), it runs stage 255: stairs up, quest complete.
//
// It acts only when: 221 and 225 are done, the finale is not, the player stands in the forge hall and holds the piece.
// Nothing is written to the save except those stages, and no plugin slot is used.
#include <atomic>
#include <chrono>
#include <format>
#include <string>
#include <thread>

namespace {
    constexpr const char* kFile = "Dawnguard.esm";
    constexpr const char* kMainScript = "DLC1_QF_DLC1LD_01005817";
    constexpr const char* kHallScript = "DLC1_QF_DLC1LD_Bthalft_0100CFFF";
    constexpr const char* kPostScript = "DLC1_QF_DLC1LD_Postquest_0100CFFD";
    std::atomic<bool> g_ready{ false }, g_queued{ false };
    int g_wait = 0, g_asked = 0, g_since90 = 0, g_since100 = 0, g_asked255 = 0;
    std::string g_last;

    // the engine's own Quest.GetStageDone
    bool Done(RE::TESQuest* q, std::uint16_t s) {
        static REL::Relocation<bool (*)(RE::TESQuest*, std::uint16_t)> f{ REL::ID(25011) };
        return f(q, s);
    }

    std::int32_t CountOf(RE::TESObjectREFR* who, RE::FormID local) {
        auto* form = RE::TESDataHandler::GetSingleton()->LookupForm(local, kFile);
        if (!form) return 0;
        std::int32_t n = 0;
        for (auto& [obj, count] : who->GetInventoryCounts())
            if (obj == form) n += count;
        return n;
    }

    // a function of the quest's own script, run by the game's script engine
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

    void Console(const std::string& cmd) {
        auto* factory = RE::IFormFactory::GetConcreteFormFactoryByType<RE::Script>();
        if (auto* script = factory ? factory->Create() : nullptr) {
            script->SetCommand(cmd);
            script->CompileAndRun(nullptr);
            delete script;
        }
    }

    void SetStage(RE::TESQuest* q, const char* script, std::int32_t stage, bool console) {
        const bool vm = !console && Call(q, script, "SetStage", std::int32_t{ stage });
        if (!vm) Console(std::format("setstage {:08X} {}", q->GetFormID(), stage));
        SKSE::log::info("  {:08X} stage {} asked for ({})", q->GetFormID(), stage, vm ? "script engine" : "console");
    }

    RE::Actor* Katria(RE::TESQuest* q) {
        for (auto* a : q->aliases) {
            if (a && a->aliasName.c_str() && "Katria"sv == a->aliasName.c_str()) {
                auto h = q->GetAliasedRef(a->aliasID);
                auto p = h.get();
                return p ? p->As<RE::Actor>() : nullptr;
            }
        }
        return nullptr;
    }

    void Check() {
        auto* dh = RE::TESDataHandler::GetSingleton();
        auto* player = RE::PlayerCharacter::GetSingleton();
        auto* ui = RE::UI::GetSingleton();
        if (!dh || !player || !player->Is3DLoaded() || !ui || ui->GameIsPaused() || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)) return;
        auto* main = dh->LookupForm<RE::TESQuest>(0x5817, kFile);
        auto* hall = dh->LookupForm<RE::TESQuest>(0xCFFF, kFile);
        auto* post = dh->LookupForm<RE::TESQuest>(0xCFFD, kFile);
        auto* room = dh->LookupForm(0x5734, kFile);
        if (!main || !hall || !post) return;

        std::string s = "DLC1LD";
        for (std::uint16_t i : { 130, 200, 210, 220, 221, 225, 255 }) s += std::format(" {}:{}", i, Done(main, i) ? 1 : 0);
        s += std::format(" running:{} completed:{} | Bthalft", main->IsRunning(), main->IsCompleted());
        for (std::uint16_t i : { 49, 80, 81, 90, 91, 100, 255 }) s += std::format(" {}:{}", i, Done(hall, i) ? 1 : 0);
        s += std::format(" running:{} | Postquest running:{}", hall->IsRunning(), post->IsRunning());
        if (s != g_last) SKSE::log::info("{}", g_last = s);

        const bool here = room && player->GetParentCell() == room;
        if (main->IsCompleted() || Done(main, 255) || !here) {
            g_wait = g_since90 = g_since100 = 0;
            return;
        }
        const bool talking = ui->IsMenuOpen(RE::DialogueMenu::MENU_NAME);

        if (!Done(hall, 90)) {
            const auto crown = CountOf(player, 0x575A), shield = CountOf(player, 0x5759), staff = CountOf(player, 0x575E);
            if (!Done(main, 221) || !Done(main, 225) || crown + shield + staff <= 0) return;
            if (++g_wait < 3) return;  // 9 s, so the game's own way always goes first
            if (g_asked >= 3) return;
            g_wait = 0;
            ++g_asked;
            auto* k = Katria(hall);
            SKSE::log::info("The piece is made (crown {}, shield {}, staff {}) but the finale never started. Starting it, try {}.", crown, shield, staff, g_asked);
            SKSE::log::info("  Katria [{:08X}] switched off: {}, here: {}", k ? k->GetFormID() : 0, k && k->IsDisabled(), k && k->GetParentCell() == room);
            const bool o1 = Call(main, kMainScript, "SetObjectiveCompleted", std::int32_t{ 220 }, true);
            const bool o2 = Call(main, kMainScript, "SetObjectiveCompleted", std::int32_t{ 225 }, true);
            SKSE::log::info("  objectives 220 {} 225 {}", o1, o2);
            if (crown > 0 && !post->IsRunning()) SetStage(post, kPostScript, 0, g_asked > 1);
            SetStage(hall, kHallScript, 90, g_asked > 1);
            return;
        }
        if (Done(hall, 255)) return;
        // Katria's turn
        if (talking) {
            g_since90 = g_since100 = 0;
            return;
        }
        ++g_since90;
        if (Done(hall, 100)) ++g_since100;
        if (g_since90 % 10 == 1) {
            auto* k = Katria(hall);
            SKSE::log::info("Waiting for Katria [{:08X}] ({} s): switched off {}, here {}, {:.0f} away", k ? k->GetFormID() : 0, g_since90 * 3, k && k->IsDisabled(), k && k->GetParentCell() == room,
                k ? k->GetPosition().GetDistance(player->GetPosition()) : -1.0f);
        }
        if ((g_since90 >= 80 || g_since100 >= 20) && g_asked255 < 3) {
            ++g_asked255;
            g_since90 = g_since100 = 0;
            SKSE::log::info("No word from Katria. Raising the stairs, try {}.", g_asked255);
            SetStage(hall, kHallScript, 255, g_asked255 > 1);
        }
    }

    void OnMessage(SKSE::MessagingInterface::Message* m) {
        if (!m) return;
        if (m->type == SKSE::MessagingInterface::kPreLoadGame) g_ready = false;
        if (m->type == SKSE::MessagingInterface::kPostLoadGame || m->type == SKSE::MessagingInterface::kNewGame) {
            g_wait = g_asked = g_since90 = g_since100 = g_asked255 = 0;
            g_last.clear();
            g_ready = true;
        }
    }
}

SKSEPluginLoad(const SKSE::LoadInterface* skse) {
    SKSE::Init(skse);
    SKSE::log::info("Lost Ages Finish 1.0.0 loaded.");
    SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
    std::thread([]() {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(3));
            if (!g_ready || g_queued) continue;
            if (auto* t = SKSE::GetTaskInterface()) {
                g_queued = true;
                t->AddTask([]() {
                    g_queued = false;
                    if (g_ready) Check();
                });
            }
        }
    }).detach();
    return true;
}
