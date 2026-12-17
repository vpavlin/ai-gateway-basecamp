#pragma once
// FAKE by-name client (test-only): logos::LpClient(target, origin).invokeAsync(method, args, cb, timeout),
// routed to the fake connector modules in logos_module_context.h. An unknown target answers null.
#include <functional>
#include <memory>
#include <string>
#include <nlohmann/json.hpp>
#include <QTimer>
#include "logos_module_context.h"
namespace logos {
class LpClient {
public:
    LpClient(std::string target, std::string origin) : m_target(std::move(target)), m_origin(std::move(origin)) {}
    void invokeAsync(const std::string& method, const nlohmann::json& args, std::function<void(nlohmann::json)> cb, int = 0) {
        FakeModules* fm = FakeModules::current();
        if (fm) fm->asked.push_back(m_target);
        if (m_target == "package_manager") {
            nlohmann::json list = fm && method == "getInstalledPackages" ? fm->installed : nlohmann::json();
            QTimer::singleShot(5, [cb, list] { cb(list); });
            return;
        }
        FakePrivateAi* t = fm ? fm->find(m_target) : nullptr;
        auto back = [cb](std::string v) { cb(v.empty() ? nlohmann::json() : nlohmann::json(v)); };
        const std::string a = args.is_array() && !args.empty() && args[0].is_string() ? args[0].get<std::string>() : "";
        if (!t) { QTimer::singleShot(5, [back] { back(""); }); return; }
        if (method == "describe") t->describeAsync(back);
        else if (method == "models") t->modelsAsync(back);
        else if (method == "chat") t->chatAsync(a, back);
        else if (method == "job") t->jobAsync(a, back);
        else if (method == "cancel") t->cancelAsync(a, back);
        else if (method == "configure") t->configureAsync(a, back);
        else QTimer::singleShot(5, [back] { back(""); });
    }
private:
    std::string m_target, m_origin;
};
}
