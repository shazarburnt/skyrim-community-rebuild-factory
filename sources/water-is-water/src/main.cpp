// Water Is Water 1.0.2 - SKSE plugin for Skyrim AE 1.7.104. Author: shazarburnt.
//
// Bathing mods ask the game "is the player in water?". The game says yes only for real water bodies, and the bathing mods are pickier still:
//   - "Keep It Clean" asks for "dangerous water", a mark that only water types edited for it carry.
//   - "Dirt and Blood" asks for a short list of waterfalls, or for the mod Wade In Water.
// A fountain, a pool or a creek made of meshes is no water at all for them. This plugin looks for itself, once a second: real water at the
// player's feet, or a water surface, waterfall or splash the player stands in. While that is true
//   - the seven soaps of Keep It Clean see water (their condition reads this plugin's answer, in memory, no file is changed);
//   - "water required" of Dirt and Blood is met (the setting is put back on leaving the water, also after loading a save made in it).
// (1.0.2) A fountain or a basin is for reaching into: its rim keeps you out of the water, so standing at the rim counts. Ponds, creeks and
// waterfalls still have to be stood in. When a fountain is near and still does not count, the log says how far away it was.
// No plugin slot. Without those mods it does nothing.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <string>
#include <thread>

namespace {
    constexpr const char* kSoapFile = "Keep It Clean.esp";
    constexpr const char* kDirtFile = "Dirt and Blood - Dynamic Visuals.esp";
    std::atomic<bool> g_ready{ false }, g_queued{ false };
    RE::TESGlobal* g_answer = nullptr;    // 1 while the player is in water, read by the soaps
    RE::TESGlobal* g_required = nullptr;  // Dirt and Blood: water is required for bathing
    bool g_lifted = false;                // the setting above was 1 and is 0 because of this plugin
    bool g_in = false;

    // is this mesh water? (file name, lower case)
    bool WaterMesh(const char* model) {
        if (!model || !*model) return false;
        std::string s(model);
        for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (s.find("blood") != std::string::npos || s.find("decal") != std::string::npos) return false;  // puddles of another kind: look at the folder too
        if (const auto p = s.find_last_of("\\/"); p != std::string::npos) s.erase(0, p + 1);
        for (auto w : { "lily", "oil", "blood", "sign", "poison", "spider", "trailer", "temp", "waterskin", "waterwheel", "watermill", "waterbag", "watercan", "bucket", "barrel", "bottle",
                 "underwater", "painting", "ball", "drip", "cloud", "mist", "steam", "frozen", "lava", "oblivion", "girl", "waterview", "mps", "amb" })
            if (s.find(w) != std::string::npos) return false;
        for (auto w : { "water", "splash", "rapids", "creek", "puddle" })
            if (s.find(w) != std::string::npos) return true;
        return false;
    }

    // a fountain made as one piece, also when its water is a mesh of its own
    bool FountainMesh(const char* model) {
        if (!model || !*model) return false;
        std::string s(model);
        for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (const auto p = s.find_last_of("\\/"); p != std::string::npos) s.erase(0, p + 1);
        if (s.find("fountain") == std::string::npos) return false;
        for (auto w : { "spark", "volcan", "lava", "fire", "blood", "molag", "top", "rusty", "dry", "fx", "base0" })
            if (s.find(w) != std::string::npos) return false;
        return true;
    }

    // how far the feet are from this water (0 = in it), and how wide it is; negative = not at this height
    float Away(RE::TESObjectREFR* r, const RE::NiPoint3& feet, float& half) {
        auto* b = r->GetBaseObject();
        half = 0.0f;
        if (!b) return -1.0f;
        const float k = r->GetScale();
        const auto p = r->GetPosition();
        const float lx = b->boundData.boundMin.x * k, ly = b->boundData.boundMin.y * k, lz = b->boundData.boundMin.z * k;
        const float hx = b->boundData.boundMax.x * k, hy = b->boundData.boundMax.y * k, hz = b->boundData.boundMax.z * k;
        const float dx = feet.x - p.x, dy = feet.y - p.y, a = r->GetAngleZ();
        if (hx - lx < 1.0f && hy - ly < 1.0f) {  // no size given: ask the picture
            auto* o = r->Get3D();
            half = o ? std::min(o->worldBound.radius, 600.0f) : 90.0f;
            if (std::abs(p.z - feet.z) > 140.0f) return -1.0f;
            return std::max(0.0f, std::sqrt(dx * dx + dy * dy) - half);
        }
        half = std::max(hx - lx, hy - ly) * 0.5f;
        if (p.z + lz > feet.z + 130.0f || p.z + hz < feet.z - 60.0f) return -1.0f;  // a surface a little under the feet counts: many basins are walked on
        const float x = std::cos(a) * dx - std::sin(a) * dy, y = std::sin(a) * dx + std::cos(a) * dy;
        const float ox = std::max({ lx - x, x - hx, 0.0f }), oy = std::max({ ly - y, y - hy, 0.0f });
        return std::sqrt(ox * ox + oy * oy);
    }

    // the rim of a fountain keeps the feet out: one arm further for water that small, and for the fountain itself
    constexpr float kIn = 40.0f, kReach = 130.0f, kSmall = 420.0f, kTiny = 20.0f;

    std::string g_what;
    bool InWater() {
        auto* player = RE::PlayerCharacter::GetSingleton();
        auto* tes = RE::TES::GetSingleton();
        if (!player || !tes || !player->Is3DLoaded()) return false;
        if (player->IsInWater()) {
            g_what = "real water";
            return true;
        }
        const auto feet = player->GetPosition();
        bool in = false;
        float nearest = 1e9f;
        std::string who;
        tes->ForEachReferenceInRange(player, 1500.0f, [&](RE::TESObjectREFR* r) {
            if (!r || r->IsDisabled() || r->IsDeleted()) return RE::BSContainer::ForEachResult::kContinue;
            auto* b = r->GetBaseObject();
            if (!b || !(b->Is(RE::FormType::MovableStatic) || b->Is(RE::FormType::Static) || b->Is(RE::FormType::Activator))) return RE::BSContainer::ForEachResult::kContinue;
            auto* m = b->As<RE::TESModel>();
            const bool fountain = m && FountainMesh(m->GetModel());
            if (!m || !(fountain || WaterMesh(m->GetModel()))) return RE::BSContainer::ForEachResult::kContinue;
            float half = 0.0f;
            const float d = Away(r, feet, half);
            if (d < 0.0f || half < kTiny) return RE::BSContainer::ForEachResult::kContinue;
            const float reach = fountain ? 90.0f : half < kSmall ? kReach : kIn;
            if (d > reach) {
                if (d < nearest) nearest = d, who = std::format("[{:08X}] {}, half width {:.0f}", r->GetFormID(), m->GetModel(), half);
                return RE::BSContainer::ForEachResult::kContinue;
            }
            in = true;
            g_what = std::format("[{:08X}] {} ({:.0f} away)", r->GetFormID(), m->GetModel(), d);
            return RE::BSContainer::ForEachResult::kStop;
        });
        static std::string told;
        static int lines = 0;
        if (!in && nearest < 400.0f && who != told && lines < 60) {
            ++lines;
            told = who;
            SKSE::log::info("Water near, but not reached: {}, {:.0f} away", who, nearest);
        }
        return in;
    }

    void Work() {
        auto* ui = RE::UI::GetSingleton();
        if (!ui || ui->GameIsPaused() || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)) return;  // the answer stays as it is while a menu is open
        const bool in = InWater();
        if (in != g_in) SKSE::log::info("{}", in ? "In water: " + g_what : std::string("Out of the water."));
        g_in = in;
        if (g_answer) g_answer->value = in ? 1.0f : 0.0f;
        if (!g_required) return;
        if (in && g_required->value == 1.0f) {
            g_required->value = 0.0f;
            g_lifted = true;
        } else if (!in && g_lifted) {
            g_required->value = 1.0f;
            g_lifted = false;
        }
    }

    void Prepare() {
        auto* d = RE::TESDataHandler::GetSingleton();
        g_required = d->LookupForm<RE::TESGlobal>(0x86A, kDirtFile);
        if (d->LookupModByName(kSoapFile)) {
            if (auto* f = RE::IFormFactory::GetConcreteFormFactoryByType<RE::TESGlobal>()) g_answer = f->Create();
            int n = 0;
            if (g_answer) {
                g_answer->value = 0.0f;
                for (auto* a : d->GetFormArray<RE::AlchemyItem>()) {
                    if (!a) continue;
                    for (auto* e : a->effects)
                        for (auto* c = e ? e->conditions.head : nullptr; c; c = c->next)
                            if (c->data.functionData.function.get() == RE::FUNCTION_DATA::FunctionID::kIsInDangerousWater) {
                                c->data.functionData.function = RE::FUNCTION_DATA::FunctionID::kGetGlobalValue;
                                c->data.functionData.params[0] = g_answer;
                                ++n;
                            }
                }
            }
            SKSE::log::info("Keep It Clean: {} soap checks read any water now.", n);
        }
        SKSE::log::info("Dirt and Blood: {}.", g_required ? "found" : "not here");
    }

    constexpr std::uint32_t kID = 'WISW', kRec = 'LIFT';
    void OnSave(SKSE::SerializationInterface* f) {
        const std::uint8_t v = g_lifted;
        f->WriteRecord(kRec, 1, v);
    }
    void OnRevert(SKSE::SerializationInterface*) { g_lifted = false; }
    void OnLoad(SKSE::SerializationInterface* f) {
        std::uint32_t t = 0, ver = 0, len = 0;
        while (f->GetNextRecordInfo(t, ver, len)) {
            std::uint8_t v = 0;
            if (t == kRec && f->ReadRecordData(v)) g_lifted = v != 0;  // put back by Work() as soon as the player is out of the water
        }
    }

    void OnMessage(SKSE::MessagingInterface::Message* m) {
        if (!m) return;
        if (m->type == SKSE::MessagingInterface::kDataLoaded) Prepare();
        if (m->type == SKSE::MessagingInterface::kPreLoadGame) g_ready = false;
        if (m->type == SKSE::MessagingInterface::kPostLoadGame || m->type == SKSE::MessagingInterface::kNewGame) {
            g_in = false;
            g_ready = g_answer || g_required;
        }
    }
}

SKSEPluginLoad(const SKSE::LoadInterface* skse) {
    SKSE::Init(skse);
    SKSE::log::info("Water Is Water 1.0.2 loaded.");
    SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
    if (auto* f = SKSE::GetSerializationInterface()) {
        f->SetUniqueID(kID);
        f->SetSaveCallback(OnSave);
        f->SetLoadCallback(OnLoad);
        f->SetRevertCallback(OnRevert);
    }
    std::thread([]() {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(700));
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
