#pragma once
// FAKE logos SDK (test-only): just enough of the universal-module surface for ai_gateway_core to
// compile and run outside nix/Basecamp. The real header comes from logos-module-builder.
#include <functional>
#include <map>
#include <vector>
#include <string>
#include <nlohmann/json.hpp>
#include <QTimer>
#include <QString>
#include <QVariant>
#include <QVariantList>
#define logos_events public

// private_ai_core as AI Gateway sees it (an ai-connector/1 module, an optional dependency): async
// calls answering JSON strings on the event loop. Not installed = an empty answer.
struct FakePrivateAi {
    using StrCb = std::function<void(std::string)>;
    bool installed = false, ready = false, fail = false, badTypes = false;
    std::string privacy = "local", name = "Private AI (test)";
    int jobPolls = 2;                 // job() says running this many times first
    std::string lastRequest, cancelled;
    std::map<std::string, int> polls;
    std::string describeRaw, modelsRaw;   // when set: answered as is (oversized / hostile answers)
    nlohmann::json settings;              // describe()'s settings, when set; configure() changes the values
    std::string lastConfigure;
    bool refuseConfigure = false;
    void later(StrCb cb, std::string v) { QTimer::singleShot(5, [cb, v] { cb(v); }); }
    std::string off() const { return ""; }
    void describeAsync(StrCb cb) {
        if (!installed) return later(cb, off());
        if (!describeRaw.empty()) return later(cb, describeRaw);
        if (badTypes) return later(cb, R"({"ok":"yes","ready":"yes","name":7,"setup":"x"})");
        nlohmann::json d = {{"ok", true}, {"protocol", "ai-connector/1"}, {"name", name}, {"privacy", privacy}, {"ready", ready},
                            {"setup", ready ? nlohmann::json::array() : nlohmann::json::array({{{"label", "Allow it to pay"}, {"help", "Open the wallet"}}})},
                            {"stats", {{"spent", 3}}}};
        if (!settings.is_null()) d["settings"] = settings;
        later(cb, d.dump());
    }
    void modelsAsync(StrCb cb) {
        if (!installed) return later(cb, off());
        if (!modelsRaw.empty()) return later(cb, modelsRaw);
        later(cb, nlohmann::json({{"ok", true}, {"models", {{{"id", "qwen/x"}, {"name", "qwen/x"}, {"privacy", "tee-e2ee"}, {"tools", false}, {"price", {{"in", 6}, {"out", 36}}}, {"via", {"Node A", "Node B"}}}}}}).dump());
    }
    void chatAsync(const std::string& req, StrCb cb) {
        if (!installed) return later(cb, off());
        lastRequest = req;
        later(cb, nlohmann::json({{"ok", true}, {"job", "pj1"}}).dump());
    }
    void jobAsync(const std::string& id, StrCb cb) {
        if (polls[id]++ < jobPolls) return later(cb, nlohmann::json({{"ok", true}, {"state", "running"}}).dump());
        if (fail) return later(cb, nlohmann::json({{"ok", true}, {"state", "failed"}, {"error", "the enclave check failed"}}).dump());
        const auto q = nlohmann::json::parse(lastRequest);
        nlohmann::json resp = {{"choices", {{{"index", 0}, {"message", {{"role", "assistant"}, {"content", "sealed: " + q["messages"].back()["content"].get<std::string>()}}}, {"finish_reason", "stop"}}}},
                               {"usage", {{"prompt_tokens", 10}, {"completion_tokens", 4}, {"total_tokens", 14}}}};
        later(cb, nlohmann::json({{"ok", true}, {"state", "done"}, {"result", {{"response", resp}, {"cost", 2}, {"fair", 2}, {"overcharged", 0}, {"node", "Node A"}}}}).dump());
    }
    void cancelAsync(const std::string& id, StrCb cb) { cancelled = id; later(cb, R"({"ok":true})"); }
    void configureAsync(const std::string& a, StrCb cb) {
        if (!installed) return later(cb, off());
        lastConfigure = a;
        if (refuseConfigure) return later(cb, R"({"ok":false,"error":"My nodes, line 1: the node must be a public host"})");
        const auto in = nlohmann::json::parse(a);
        for (auto& st : settings) if (in.contains(st.value("key", ""))) st["value"] = in[st.value("key", "")];
        later(cb, nlohmann::json({{"ok", true}, {"settings", settings}}).dump());
    }
};
// The connector modules the fake by-name client (logos_lp_client.h) reaches, and every name it was asked for.
struct FakeModules {
    FakePrivateAi private_ai_core, routstr_core;
    std::vector<std::string> asked;
    // package_manager's getInstalledPackages: null = package_manager doesn't answer
    nlohmann::json installed;
    static FakeModules*& current() { static FakeModules* p = nullptr; return p; }
    FakePrivateAi* find(const std::string& n) { return n == "private_ai_core" ? &private_ai_core : n == "routstr_core" ? &routstr_core : nullptr; }
    FakeModules* prev = nullptr;
    FakeModules() { prev = current(); current() = this; }
    ~FakeModules() { if (current() == this) current() = prev; }
    FakeModules(const FakeModules&) = delete;
};

class LogosModuleContext {
public:
    virtual ~LogosModuleContext() = default;
    FakeModules& modules() { return m_fakeModules; }
    void fakeStart() { onContextReady(); }
    const std::string& instancePersistencePath() const { return m_fakePersist; }
    const std::string& moduleName() const { static const std::string n = "ai_gateway_core"; return n; }
    std::string m_fakePersist;
    FakeModules m_fakeModules;
protected:
    virtual void onContextReady() {}
};
