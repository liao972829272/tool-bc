#pragma once
#include "core/commands/BuiltinCommandBus.h"
#include "core/config/ConfigManager.h"
#include "core/hotkey/HotkeyManager.h"
#include "ui/NativeUiHostClient.h"

namespace tools3000::ui {
inline void registerToolWindowHotkeys() {
    // Keep the original key names so existing shortcut customizations still apply.
    const auto registerTool = [](const char* name, tools3000::core::HotkeyDef fallback, bool scratch) {
        using namespace tools3000::core;
        const auto text = ConfigManager::instance().get<std::string>(
            std::string("/hotkeys/") + name, fallback.toString());
        const auto key = text.empty() ? HotkeyDef{} : HotkeyDef::fromString(text).value_or(fallback);
        HotkeyManager::instance().registerHotkey(name, key, [scratch]() {
            if (!ConfigManager::instance().get<bool>(
                    scratch ? "/plugins/calculator/enabled" : "/plugins/codec/enabled", true)) return;
            auto& host = tools3000::ui::NativeUiHostClient::gpuiInstance();
            if (host.ensureConnected(4000)) {
                host.grantForegroundToHost();
                (void)host.sendCommand("tools", "show", nlohmann::json{{"scratch", scratch}});
            }
        });
    };
    registerTool("Open Scratchpad", {tools3000::core::ModKey::Alt, 'C'}, true);
    registerTool("Open Codec", {tools3000::core::ModKey::Ctrl | tools3000::core::ModKey::Alt, 'E'}, false);

    // 独立待办应用全局热键（默认 Alt+Shift+D）
    const tools3000::core::HotkeyDef openTodoFallback{
        tools3000::core::ModKey::Alt | tools3000::core::ModKey::Shift, 'D'};
    const auto openTodoText = tools3000::core::ConfigManager::instance().get<std::string>(
        "/hotkeys/Open To Do", openTodoFallback.toString());
    const auto openTodoHotkey = openTodoText.empty() ? tools3000::core::HotkeyDef{}
        : tools3000::core::HotkeyDef::fromString(openTodoText).value_or(openTodoFallback);
    tools3000::core::HotkeyManager::instance().registerHotkey("Open To Do", openTodoHotkey, []() {
        if (!tools3000::core::ConfigManager::instance().get<bool>("/plugins/todo/enabled", true)) {
            return;
        }
        tools3000::core::BuiltinCommandBus::instance().execute(tools3000::core::BuiltinCommand::OpenTodo);
    });
}
}  // namespace tools3000::ui
