// Console Keeper 1.1.0 - SKSE plugin for Skyrim AE 1.7.104. Author: shazarburnt.
//
// The console can go silent for a whole session: commands still run, but nothing is ever printed again, not even by "help".
//
// Read from SkyrimSE.exe 1.7.104: ConsoleLog::VPrint (ID 51110) puts text into one waiting buffer and sends the console ONE message
// to come and fetch it, but only if the buffer was empty (+5B). The console empties the buffer when that message arrives
// (ID 442669 -> 51094). If the message gets lost - it is dropped when the menu queue is full, or thrown away while a save loads -
// the buffer stays non-empty, so no further message is ever sent; at 64 KB new text is silently thrown away as well.
//
// This plugin looks four times a second. Text that has been waiting for more than half a second is handed over with the game's own
// function (ID 51094).
// (1.1.0) The diary (what was typed, what was answered) is off unless ConsoleKeeper.ini says bDiary = 1. No test command after loading any more.
#include <atomic>
#include <chrono>
#include <fstream>
#include <string>
#include <thread>

namespace {
    std::atomic<bool> g_queued{ false }, g_flushing{ false };
    int g_waiting = 0, g_saved = 0, g_logged = 0;
    bool g_diary = false;

    void ReadIni() {
        std::ifstream f("Data/SKSE/Plugins/ConsoleKeeper.ini");
        std::string l;
        while (std::getline(f, l)) {
            std::erase_if(l, [](char c) { return c == ' ' || c == '\t' || c == '\r'; });
            if (l == "bDiary=1") g_diary = true;
        }
    }

    std::string Tail(const char* s, std::size_t n) {
        std::string t = s ? s : "";
        if (t.size() > n) t = "..." + t.substr(t.size() - n);
        for (auto& c : t)
            if (c == '\r') c = '\n';
        return t;
    }

    void Flush(std::size_t size) {
        g_flushing = true;
        SKSE::GetTaskInterface()->AddUITask([size]() {
            g_flushing = false;
            auto* ui = RE::UI::GetSingleton();
            auto menu = ui ? ui->GetMenu(RE::Console::MENU_NAME) : nullptr;
            auto* log = RE::ConsoleLog::GetSingleton();
            if (!menu || !menu->uiMovie || !log || log->buffer.empty()) return;
            using func_t = void (*)(RE::IMenu*);
            static REL::Relocation<func_t> fetch{ REL::ID(51094) };
            fetch(menu.get());
            ++g_saved;
            if (g_saved <= 50) SKSE::log::info("The console had gone silent with {} characters waiting. Handed over (left: {}), time {}", size, log->buffer.size(), g_saved);
        });
    }

    void Report() {  // what was typed, what was answered
        SKSE::GetTaskInterface()->AddUITask([]() {
            auto* ui = RE::UI::GetSingleton();
            auto menu = ui ? ui->GetMenu(RE::Console::MENU_NAME) : nullptr;
            if (!menu || !menu->uiMovie || g_logged >= 60) return;
            ++g_logged;
            RE::GFxValue typed, text;
            std::string all;
            if (menu->uiMovie->GetVariable(&typed, "_global.Console.ConsoleInstance.Commands") && typed.IsArray()) {
                for (std::uint32_t i = 0; i < typed.GetArraySize(); ++i) {
                    RE::GFxValue v;
                    if (typed.GetElement(i, &v) && v.IsString()) all += std::string(all.empty() ? "" : " ; ") + v.GetString();
                }
            }
            menu->uiMovie->GetVariable(&text, "_global.Console.ConsoleInstance.CommandHistory.text");
            SKSE::log::info("Console closed. Typed this session: {}", all.empty() ? "(nothing)" : Tail(all.c_str(), 1500));
            SKSE::log::info("On screen:\n{}", text.IsString() ? Tail(text.GetString(), 2500) : "(could not be read)");
        });
    }

    class Sink : public RE::BSTEventSink<RE::MenuOpenCloseEvent> {
    public:
        RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* e, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override {
            if (e && !e->opening && e->menuName == RE::Console::MENU_NAME) Report();
            return RE::BSEventNotifyControl::kContinue;
        }
    } g_sink;

    void Tick() {
        auto* log = RE::ConsoleLog::GetSingleton();
        auto* ui = RE::UI::GetSingleton();
        if (!log || !ui) return;
        const std::size_t size = log->buffer.size();
        g_waiting = size ? g_waiting + 1 : 0;
        if (g_waiting >= 3 && !g_flushing) {
            g_waiting = 0;
            Flush(size);
        }
    }

    void OnMessage(SKSE::MessagingInterface::Message* m) {
        if (!m) return;
        if (m->type == SKSE::MessagingInterface::kDataLoaded) {
            if (auto* ui = RE::UI::GetSingleton(); ui && g_diary) ui->AddEventSink<RE::MenuOpenCloseEvent>(&g_sink);
        }
    }
}

SKSEPluginLoad(const SKSE::LoadInterface* skse) {
    SKSE::Init(skse);
    SKSE::log::info("Console Keeper 1.1.0 loaded.");
    ReadIni();
    SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
    std::thread([]() {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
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
