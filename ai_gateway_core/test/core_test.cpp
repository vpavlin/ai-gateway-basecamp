// ai_gateway_core end-to-end test: the REAL core (ai_gateway_core_impl.cpp + aigw_server.cpp) against a fake
// OpenAI-compatible provider (fake_openai.py), outside nix/Basecamp. Run with test/run-tests.sh.
#include <sstream>
#include <fstream>
#include "logos_caller.h"
#include "ai_gateway_core_impl.h"
#include <QTcpServer>
struct AigwTest {
    static size_t finished(AiGatewayCoreImpl& c, const std::string& app = "");
    static size_t finishedBytes(AiGatewayCoreImpl& c);
    static bool has(AiGatewayCoreImpl& c, const std::string& id);
    static std::string addFinished(AiGatewayCoreImpl& c, const std::string& app, size_t bytes, long long agoMs, bool withMessage = false);
    static bool serverRunning(AiGatewayCoreImpl& c);
    static size_t running(AiGatewayCoreImpl& c, const std::string& app);
    static std::string lastJobState(AiGatewayCoreImpl& c, const std::string& app);
    static size_t historyStart(const nlohmann::json& h, size_t budget, size_t maxMsgs);
    static size_t historyKeep(const nlohmann::json& h, size_t budget, size_t maxMsgs);
    static void ageEndpointApp(AiGatewayCoreImpl& c, const std::string& app, long long agoMs);
    static int serverBodies(AiGatewayCoreImpl& c, const std::string& app);
    static size_t serverBodyBytes(AiGatewayCoreImpl& c);
};

#include <QCoreApplication>
#include <QDateTime>
#include <QElapsedTimer>
#include <QProcess>
#include <QThread>

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <string>
#include <vector>

using json = nlohmann::json;

static int checks = 0, failures = 0;
#define CHECK(cond, msg) do { checks++; if (cond) std::printf("  ok   %s\n", std::string(msg).c_str()); else { failures++; std::printf("  FAIL %s\n", std::string(msg).c_str()); } } while (0)

// the events the generated glue would forward to Basecamp
static std::vector<std::pair<std::string, json>> g_updates;
static int g_modelsChanged = 0;
void AiGatewayCoreImpl::jobUpdate(const std::string& id, const std::string& u) { g_updates.push_back({id, json::parse(u)}); }
void AiGatewayCoreImpl::modelsChanged(const std::string&) { g_modelsChanged++; }

static void pump(int ms) {
    QElapsedTimer t; t.start();
    while (t.elapsed() < ms) { { logos::FakeEventLoop loop; QCoreApplication::processEvents(QEventLoop::AllEvents, 20); } QThread::msleep(5); }
}
static long long nowMsT() { return QDateTime::currentMSecsSinceEpoch(); }
static bool waitUntil(std::function<bool()> f, int ms) {
    QElapsedTimer t; t.start();
    while (t.elapsed() < ms) { if (f()) return true; { logos::FakeEventLoop loop; QCoreApplication::processEvents(QEventLoop::AllEvents, 20); } QThread::msleep(5); }
    return f();
}
static json J(const std::string& s) { try { return json::parse(s); } catch (...) { return json(); } }
static std::string sh(const std::string& cmd) {
    std::string out; char buf[4096];
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) return out;
    size_t n; while ((n = fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    pclose(p);
    return out;
}

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string dir = argc > 1 ? argv[1] : ".";
    const char* tmp = std::getenv("AIGW_TEST_TMP");
    const std::string data = std::string(tmp ? tmp : "/tmp") + "/aigw-test-data";
    std::system(("rm -rf '" + data + "'").c_str());
    setenv("AIGW_CORE_DATA", data.c_str(), 1);

    QProcess fake;
    fake.start("python3", {QString::fromStdString(dir + "/fake_openai.py"), "18765", "sekret"});
    fake.waitForStarted();
    pump(600);

    AiGatewayCoreImpl core;
    core.fakeStart();
    pump(200);

    std::printf("presets + connectors:\n");
    json presets = J(core.presets());
    CHECK(presets.is_array() && presets.size() >= 8, "presets load (" + std::to_string(presets.size()) + ")");
    bool venice = false; for (auto& p : presets) if (p.value("id", "") == "venice") venice = true;
    CHECK(venice, "Venice preset present");
    CHECK(!J(core.saveConnector(R"({"preset":"custom","baseUrl":"ftp://x"})")).value("ok", true) && J(core.connectors()).empty(), "a non-http base URL is refused, nothing saved");
    CHECK(!J(core.saveConnector(R"({"preset":"custom"})")).value("ok", true) && J(core.connectors()).empty(), "a custom connector needs a URL");
    // a Venice-shaped connector pointed at the fake (privacy per model, e2ee skipped, balance header)
    json r = J(core.saveConnector(R"({"preset":"venice","baseUrl":"http://127.0.0.1:18765/v1","apiKey":"wrong"})"));
    CHECK(r.value("ok", false) && r.value("id", "") == "venice", "Venice connector saved");
    CHECK(waitUntil([&] { return J(core.connectors())[0].value("error", "") != ""; }, 5000), "a wrong key is reported: " + J(core.connectors())[0].value("error", std::string()));
    json cs = J(core.connectors());
    CHECK(cs[0].value("apiKey", "") != "wrong" && cs[0].value("hasKey", false), "the key is masked, never returned");
    core.saveConnector(R"({"id":"venice","preset":"venice","apiKey":"sekret"})");
    CHECK(waitUntil([&] { return J(core.models()).size() == 3; }, 5000), "models listed: image and e2ee-only models skipped (" + std::to_string(J(core.models()).size()) + ")");
    std::map<std::string, std::string> tier;
    for (auto& m : J(core.models())) tier[m.value("model", "")] = m.value("privacy", "");
    CHECK(tier["echo"] == "no-retention" && tier["anon"] == "standard" && tier["broken"] == "standard", "privacy per model from model_spec.privacy");
    {
        json echo, anon; for (auto& m : J(core.models())) { if (m.value("model", "") == "echo") echo = m; if (m.value("model", "") == "anon") anon = m; }
        CHECK(echo.value("jsonSchema", false) == true && echo.value("tools", false) == true && echo.value("contextTokens", 0) == 32768 && anon.value("jsonSchema", true) == false && echo.contains("jsonSchema"), "models() says per model: jsonSchema, tools, context window");
        json un = J(core.chat("tester", R"({"model":"venice/anon","responseFormat":{"type":"json_schema","json_schema":{"name":"x","schema":{}}},"messages":[{"role":"user","content":"x"}]})"));
        CHECK(!un.value("ok", true) && un.value("code", "") == "unsupported", "json_schema on a model that can't: a clear error");
        CHECK(!J(core.chat("tester", R"({"model":"venice/echo","responseFormat":{"type":"yaml"},"messages":[{"role":"user","content":"x"}]})")).value("ok", true), "a bad responseFormat is refused");
    }
    CHECK(J(core.connectors())[0].contains("balance"), "balance header kept");
    // a "local" custom connector on the same fake: the most private route
    core.saveConnector(R"({"preset":"custom","name":"Local box","baseUrl":"http://127.0.0.1:18765/v1","apiKey":"sekret","privacy":"local"})");
    CHECK(waitUntil([&] { return J(core.models()).size() == 7; }, 5000), "a second connector's models join (the custom one keeps e2ee-*: only the Venice preset skips them)");
    json t = J(core.testConnector("venice"));
    CHECK(waitUntil([&] { return J(core.job(t.value("jobId", ""))).value("state", "") == "done"; }, 5000), "testConnector answers through a job");

    std::printf("chat:\n");
    g_updates.clear();
    json c = J(core.chat("tester", R"({"model":"venice/echo","messages":[{"role":"user","content":"hello world, stream me"}]})"));
    CHECK(c.value("ok", false) && c.value("privacy", "") == "no-retention", "chat starts on the model asked for");
    const std::string jid = c.value("jobId", "");
    CHECK(waitUntil([&] { return J(core.job(jid)).value("state", "") == "done"; }, 8000), "the job finishes");
    json jr = J(core.job(jid));
    CHECK(jr.value("text", "") == "echo: hello world, stream me", "streamed text assembled: " + jr.value("text", std::string()));
    CHECK(jr.contains("usage") && jr["usage"].value("completion_tokens", 0) == 7, "a stream asks for usage (stream_options.include_usage) and gets it");
    {   // jobDelta: only the new text, and a stitched stream equals the whole answer
        json d0 = J(core.jobDelta(jid, "0")), d1 = J(core.jobDelta(jid, "6")), dx = J(core.jobDelta(jid, "99999"));
        CHECK(d0.value("delta", "") == "echo: hello world, stream me" && d1.value("delta", "") == "hello world, stream me" && d1.value("offset", 0) == 6
              && dx.value("delta", "x") == "" && d0.value("done", false) && d0.value("length", 0) == 28, "jobDelta returns only what is new since a length");
        CHECK(!J(core.jobDelta("job-nope", "0")).value("ok", true), "jobDelta of an unknown job");
    }
    CHECK(jr.contains("stats") && jr["stats"].value("ttftMs", -1) >= 0 && jr["stats"].value("totalMs", -1) >= jr["stats"].value("ttftMs", 0) && jr["stats"]["tokensPerSec"].is_number() && jr["stats"].value("completionTokens", 0) == 7,
          "speed: time to first token, total time and tokens/s per answer: " + jr["stats"].dump());
    CHECK(J(core.usage())["models"]["venice/echo"].value("runs", 0) >= 1 && J(core.usage())["models"]["venice/echo"].value("tpsRuns", 0) >= 1, "per-model speed is kept in usage()");
    {
        json rj = J(core.chat("tester", R"({"model":"venice/echo","messages":[{"role":"user","content":"reject-stream-options"}]})"));
        const std::string rid = rj.value("jobId", "");
        waitUntil([&] { return J(core.job(rid)).value("state", "") != "running"; }, 8000);
        json rr = J(core.job(rid));
        CHECK(rr.value("state", "") == "done" && rr.value("text", "") == "echo: reject-stream-options", "a server that refuses stream_options is retried without it: " + rr.value("state", std::string()) + " " + rr.value("error", std::string()));
    }
    // events are visible to every module: they name the job by its public watch id and carry no content (AIGW-3)
    const std::string wid = c.value("watchId", "");
    int evs = 0; bool leak = false;
    for (auto& u : g_updates) {
        if (u.first == jid) leak = true;
        if (u.first == wid) { evs++; if (u.second.contains("text") || u.second.contains("delta") || u.second.contains("sessionId") || u.second.dump().find("echo") != std::string::npos) leak = true; }
    }
    CHECK(!wid.empty() && evs >= 1 && !leak, "jobUpdate events carry only the watch id and the state (" + std::to_string(evs) + " events)");
    CHECK(jid.size() >= 36, "job ids are 128 random bits");

    std::printf("security (review 2026-11-24):\n");
    {
        auto finished = [&](const std::string& body) {
            json r0 = J(core.chat("tester", body));
            const std::string id = r0.value("jobId", "");
            waitUntil([&] { return J(core.job(id)).value("state", "") != "running"; }, 8000);
            return J(core.job(id));
        };
        json bu = finished(R"({"model":"venice/echo","messages":[{"role":"user","content":"bad-usage"}]})");
        CHECK(bu.value("state", "") == "done" && bu["usage"].value("prompt_tokens", -1) == 0, "AIGW-4: non-numeric token counts from a provider count as 0 (no crash)");
        json co = finished(R"({"model":"venice/echo","messages":[{"role":"user","content":"cutoff"}]})");
        CHECK(co.value("state", "") == "error" && co.value("error", "").find("cut off") != std::string::npos, "AIGW-12: a stream cut before its end is an error: " + co.value("error", std::string()));
        const std::string huge(4u << 20, 'x');
        CHECK(!J(core.chat("tester", json({{"model", "venice/echo"}, {"messages", json::array({json({{"role", "user"}, {"content", huge}})})}}).dump())).value("ok", true), "AIGW-13: a request over 4 MB is refused");
        // AIGW-1: moving a connector to another origin forgets its key
        json mv = J(core.saveConnector(R"({"id":"venice","preset":"venice","baseUrl":"http://localhost:18765/v1"})"));
        bool hasKey = true; for (auto& cc : J(core.connectors())) if (cc.value("id", "") == "venice") hasKey = cc.value("hasKey", true);
        CHECK(mv.value("keyCleared", false) && !hasKey, "AIGW-1: a connector moved to another origin loses its stored key");
        core.saveConnector(R"({"id":"venice","preset":"venice","baseUrl":"http://127.0.0.1:18765/v1","apiKey":"sekret"})");
        json same = J(core.saveConnector(R"({"id":"venice","preset":"venice","baseUrl":"http://127.0.0.1:18765/v1/"})"));
        CHECK(!same.value("keyCleared", false), "the same origin keeps the key");
        // AIGW-6: "local" only on this computer
        json rl = J(core.saveConnector(R"({"preset":"custom","name":"far box","baseUrl":"http://203.0.113.9/v1","privacy":"local"})"));
        std::string farTier; for (auto& cc : J(core.connectors())) if (cc.value("id", "") == rl.value("id", "")) farTier = cc.value("privacy", "");
        CHECK(farTier == "standard", "AIGW-6: a remote custom connector can't be labelled local (" + farTier + ")");
        // a local runtime preset pointed at another machine: its card isn't "on this device" either
        json om = J(core.saveConnector(R"({"preset":"ollama","baseUrl":"http://ai.box.example/v1"})"));
        json omc; for (auto& cc : J(core.connectors())) if (cc.value("id", "") == om.value("id", "")) omc = cc;
        CHECK(omc.value("privacy", "") == "standard" && omc.value("remote", false) && omc.value("name", "") == "Ollama (ai.box.example)", "a local preset on another host is labelled standard + by its host: " + omc.value("name", std::string()));
        core.removeConnector(om.value("id", ""));
        core.removeConnector(rl.value("id", ""));
        // AIGW-8: on a NEAR-shaped connector only listed open models keep the TEE tier
        json nr = J(core.saveConnector(R"({"preset":"nearai","baseUrl":"http://127.0.0.1:18765/v1","apiKey":"sekret"})"));
        const std::string nid = nr.value("id", "");
        waitUntil([&] { for (auto& m : J(core.models())) if (m.value("connector", "") == nid) return true; return false; }, 5000);
        int nTee = 0, nAll = 0; for (auto& m : J(core.models())) if (m.value("connector", "") == nid) { nAll++; if (m.value("privacy", "") != "standard") nTee++; }
        CHECK(nAll > 0 && nTee == 0, "AIGW-8: unlisted model names on NEAR are standard, not TEE (" + std::to_string(nAll) + " models)");
        core.removeConnector(nid);
        waitUntil([&] { return J(core.models()).size() == 7; }, 3000);
    }
    // routing by privacy
    json lc = J(core.chat("tester", R"({"messages":[{"role":"user","content":"x"}]})"));
    CHECK(lc.value("ok", false) && lc.value("privacy", "") == "local", "no model named: the most private one (" + lc.value("model", std::string()) + ")");
    json rf = J(core.chat("tester", R"({"model":"venice/anon","minPrivacy":"no-retention","messages":[{"role":"user","content":"x"}]})"));
    CHECK(!rf.value("ok", true) && rf.value("error", "").find("less private") != std::string::npos, "a model below the caller's minPrivacy is refused");
    core.setSettings(R"({"minPrivacy":"tee"})");
    json rs = J(core.chat("tester", R"({"model":"venice/echo","messages":[{"role":"user","content":"x"}]})"));
    CHECK(!rs.value("ok", true), "the user's minPrivacy setting is a floor for every caller");
    core.setSettings(R"({"minPrivacy":"standard"})");
    std::printf("sessions:\n");
    {
        json so = J(core.openSession("fileverse_ui", R"({"title":"Notes","model":"venice/echo","system":"Be brief.","document":"v1 text"})"));
        const std::string sid = so.value("sessionId", "");
        CHECK(so.value("ok", false) && sid.size() > 20 && so.value("model", "") == "venice/echo", "openSession picks the model and returns a session id");
        auto turn = [&](const std::string& t) {
            json r = J(core.sessionChat(sid, t));
            if (!r.value("ok", false)) return std::string("ERR ") + r.value("error", std::string());
            const std::string id = r.value("jobId", "");
            waitUntil([&] { return J(core.job(id)).value("state", "") != "running"; }, 8000);
            return J(core.job(id)).value("text", std::string());
        };
        CHECK(turn(R"({"message":"hi"})") == "echo: hi", "first turn");
        const std::string t2 = turn(R"({"message":"inspect"})");
        CHECK(t2 == "roles=system,user,assistant,user doc=v1 text", "the gateway adds system+document+history: " + t2);
        const std::string t3 = turn(R"({"message":"inspect","document":"v2 text"})");
        CHECK(t3 == "roles=system,user,assistant,user,assistant,user doc=v2 text", "a new document replaces the old one: " + t3);
        json sl = J(core.sessions());
        CHECK(sl.is_array() && sl.size() == 1 && sl[0].value("turns", 0) == 3 && sl[0].value("caller", "") == "fileverse_ui", "sessions() lists it with its turns");
        CHECK(!sl[0].contains("id") && sl[0].value("handle", "").size() == 12 && sid.find(sl[0].value("handle", "")) == 0, "AIGW-2: sessions() shows a short handle, never the session id");
        CHECK(J(core.sessionChat(sl[0].value("handle", ""), R"({"message":"x"})")).value("code", "") == "no_session", "AIGW-2: a handle can't continue a session");
        CHECK(J(core.sessionChat(sid, R"({"messages":[{"role":"system","content":"x"}]})")).value("ok", true) == false, "a turn can't inject a system message");
        CHECK(J(core.sessionChat(sid, R"({})")).value("ok", true) == false, "a turn needs a message");
        // basecamp-voice: ephemeral context, structured output, history policy, sent size
        const std::string t4 = turn(R"({"message":"inspect","context":"apps: scala, kym"})");
        CHECK(t4.find(" ctx") != std::string::npos, "a turn's context reaches the model: " + t4);
        const std::string t5 = turn(R"({"message":"inspect"})");
        CHECK(t5.find(" ctx") == std::string::npos, "and is not kept in the history: " + t5);
        const std::string t6 = turn(R"({"message":"plan","responseFormat":{"type":"json_schema","json_schema":{"name":"plan","schema":{"type":"object"}}}})");
        CHECK(t6.find("json_schema") != std::string::npos && t6.find("plan") != std::string::npos, "responseFormat goes to the provider as response_format: " + t6);
        // the user's own instructions: global + for this app, after the app's system prompt
        CHECK(J(core.setSettings(R"({"instructions":{"global":"Answer in Czech.","apps":{"fileverse_ui":"Be terse."}}})")).value("ok", false), "instructions can be set");
        const std::string ti = turn(R"({"message":"inspect"})");
        CHECK(ti.rfind("roles=system,system,", 0) == 0, "the user's instructions come right after the app's system prompt: " + ti);
        CHECK(J(core.setSettings(R"({"instructions":{"apps":{"fileverse_ui":""}}})")).value("ok", false) && !J(core.settings())["instructions"]["apps"].contains("fileverse_ui") && J(core.settings())["instructions"].value("global", "") == "Answer in Czech.", "\"\" removes one app's instructions, the rest stay");
        CHECK(!J(core.setSettings(R"({"instructions":{"global":7}})")).value("ok", true), "instructions must be text");
        core.setSettings(R"({"instructions":{"global":""}})");
        const std::string t7 = turn(R"({"message":"inspect","resetHistory":true})");
        CHECK(t7.rfind("roles=system,user ", 0) == 0, "resetHistory starts the history over: " + t7);
        CHECK(J(core.sessionChat(sid, R"({"message":"x","historyChars":-1})")).value("ok", true) == false, "historyChars is checked");
        CHECK(J(core.sessions())[0].value("sentChars", 0) > 0, "sessions() shows what a session has sent");
        {   // display names for the app (0.2.14): the model's and the connector's, as the models list shows them
            json mrow; for (auto& m : J(core.models())) if (m.value("id", "") == "venice/echo") mrow = m;
            json vc; for (auto& c : J(core.connectors())) if (c.value("id", "") == "venice") vc = c;
            CHECK(so.value("modelName", "") == mrow.value("name", "x") && so.value("connectorName", "") == vc.value("name", "y") && so.value("connector", "") == "venice",
                  "0.2.14: openSession names the model and the connector for display: " + so.dump());
            json r = J(core.sessionChat(sid, R"({"message":"names"})"));
            const std::string id = r.value("jobId", "");
            CHECK(r.value("modelName", "") == mrow.value("name", "x") && r.value("connectorName", "") == vc.value("name", "y"), "0.2.14: sessionChat names them too: " + r.dump());
            waitUntil([&] { return J(core.job(id)).value("state", "") != "running"; }, 8000);
            json jj = J(core.job(id)), jd = J(core.jobDelta(id, "0"));
            CHECK(jj.value("modelName", "") == mrow.value("name", "x") && jj.value("connectorName", "") == vc.value("name", "y") && !jj.contains("node") && jj.value("model", "") == "venice/echo",
                  "0.2.14: job() names them (no node for a plain connector); model/connector ids unchanged: " + jj.dump());
            CHECK(jd.value("modelName", "") == jj.value("modelName", "") && jd.value("connectorName", "") == jj.value("connectorName", ""), "0.2.14: jobDelta() names them too");
        }
        CHECK(J(core.closeSession(sid)).value("ok", false) && J(core.sessionChat(sid, R"({"message":"x"})")).value("code", "") == "no_session", "a closed session refuses turns");
        CHECK(J(core.sessions()).empty(), "and is gone from the list");
        json s2 = J(core.openSession("other", R"({"title":"T2","model":"venice/echo"})"));
        const std::string h2 = J(core.sessions())[0].value("handle", "");
        CHECK(J(core.closeSession(h2)).value("ok", false) && J(core.sessions()).empty(), "the user's End button closes a session by its handle");
    }
    CHECK(J(core.setSettings(R"({"pinnedModels":["venice/echo","custom/echo"]})")).value("ok", false) && J(core.settings())["pinnedModels"].size() == 2, "pinned models are kept");
    CHECK(!J(core.setSettings(R"({"pinnedModels":"venice/echo"})")).value("ok", true), "pinnedModels must be a list");
    CHECK(J(core.settings()).value("remoteAcknowledged", true) == false, "remote providers start unacknowledged");
    CHECK(J(core.setSettings(R"({"remoteAcknowledged":true})")).value("ok", false) && J(core.settings()).value("remoteAcknowledged", false), "the remote-provider warning can be acknowledged");
    CHECK(!J(core.setSettings(R"({"remoteAcknowledged":"yes"})")).value("ok", true), "remoteAcknowledged must be a boolean");
    CHECK(!J(core.chat("tester", R"({"model":"venice/echo","minPrivacy":"secret","messages":[{"role":"user","content":"x"}]})")).value("ok", true), "an unknown tier is refused");
    CHECK(!J(core.chat("tester", R"({"messages":[]})")).value("ok", true), "no messages: refused");
    // errors and tools
    json be = J(core.chat("tester", R"({"model":"venice/broken","messages":[{"role":"user","content":"x"}]})"));
    CHECK(waitUntil([&] { return J(core.job(be.value("jobId", ""))).value("state", "") == "error"; }, 5000), "a provider error ends the job");
    CHECK(J(core.job(be.value("jobId", ""))).value("error", "") == "model exploded", "...with the provider's message");
    json tc = J(core.chat("tester", R"({"model":"venice/echo","tools":[{"type":"function","function":{"name":"f","parameters":{}}}],"messages":[{"role":"user","content":"x"}]})"));
    CHECK(waitUntil([&] { return J(core.job(tc.value("jobId", ""))).value("state", "") == "done"; }, 5000), "a tools request completes (not streamed)");
    CHECK(J(core.job(tc.value("jobId", "")))["message"].contains("tool_calls"), "...and returns the tool calls");
    // cancel
    json cc = J(core.chat("tester", R"({"model":"venice/echo","messages":[{"role":"user","content":"a long one to cancel quickly please"}]})"));
    core.cancel(cc.value("jobId", ""));
    CHECK(waitUntil([&] { std::string s = J(core.job(cc.value("jobId", ""))).value("state", ""); return s == "cancelled" || s == "done"; }, 5000), "cancel ends a job");
    json us = J(core.usage());
    CHECK(us["apps"]["tester"].value("requests", 0) >= 3 && us["apps"]["tester"].value("completionTokens", 0) >= 7, "usage per app");

    std::printf("local endpoint:\n");
    core.setSettings(R"({"server":{"enabled":true,"port":18766}})");
    CHECK(waitUntil([&] { return J(core.serverInfo()).value("running", false); }, 3000), "the local endpoint starts");
    const std::string tok = J(core.serverInfo()).value("token", "");
    // run curl off the Qt thread so the server can answer
    auto curlAsync = [&](const std::string& cmd) {
        std::string out; bool done = false;
        QThread* th = QThread::create([&] { out = sh(cmd); done = true; });
        th->start();
        waitUntil([&] { return done; }, 15000);
        th->wait(); delete th;
        return out;
    };
    CHECK(curlAsync("curl -s -o /dev/null -w '%{http_code}' http://127.0.0.1:18766/v1/models") == "401", "no token: 401");
    CHECK(curlAsync("curl -s -o /dev/null -w '%{http_code}' -H 'Origin: http://evil.example' -H 'Authorization: Bearer " + tok + "' http://127.0.0.1:18766/v1/models") == "403", "AIGW-11: a browser request (Origin) is refused");
    CHECK(curlAsync("curl -s -o /dev/null -w '%{http_code}' -H 'Host: rebind.example' -H 'Authorization: Bearer " + tok + "' http://127.0.0.1:18766/v1/models") == "403", "AIGW-11: a foreign Host (DNS rebinding) is refused");
    json sy = J(curlAsync("curl -s -H 'Authorization: Bearer " + tok + "' -H 'Content-Type: application/json' -d '{\"model\":\"venice/echo\",\"stream\":\"yes\",\"messages\":[{\"role\":\"user\",\"content\":\"odd\"}]}' http://127.0.0.1:18766/v1/chat/completions"));
    CHECK(sy.contains("choices"), "AIGW-5: a non-boolean stream field is answered, not a crash");
    json ml = J(curlAsync("curl -s -H 'Authorization: Bearer " + tok + "' http://127.0.0.1:18766/v1/models"));
    CHECK(ml.contains("data") && ml["data"].size() == 7, "GET /v1/models lists every model");
    json nc = J(curlAsync("curl -s -H 'Authorization: Bearer " + tok + "' -H 'Content-Type: application/json' -d '{\"model\":\"venice/echo\",\"messages\":[{\"role\":\"user\",\"content\":\"via http\"}]}' http://127.0.0.1:18766/v1/chat/completions"));
    CHECK(nc.contains("choices") && nc["choices"][0]["message"].value("content", "") == "echo: via http", "POST /v1/chat/completions (JSON)");
    const std::string sse = curlAsync("curl -s -N -H 'Authorization: Bearer " + tok + "' -H 'Content-Type: application/json' -d '{\"model\":\"venice/echo\",\"stream\":true,\"messages\":[{\"role\":\"user\",\"content\":\"via sse\"}]}' http://127.0.0.1:18766/v1/chat/completions");
    std::string assembled;
    size_t p = 0;
    while ((p = sse.find("data: ", p)) != std::string::npos) {
        size_t e = sse.find("\n\n", p); std::string d = sse.substr(p + 6, e - p - 6); p = e;
        if (d == "[DONE]") break;
        json ch = J(d);
        if (ch.contains("choices") && ch["choices"][0]["delta"].contains("content")) assembled += ch["choices"][0]["delta"]["content"].get<std::string>();
    }
    CHECK(assembled == "echo: via sse" && sse.find("[DONE]") != std::string::npos, "streamed SSE in OpenAI chunk format: " + assembled);
    CHECK(J(core.usage())["apps"].contains("local endpoint"), "the endpoint's calls are counted as their own app");
    core.setSettings(R"({"server":{"enabled":false}})");
    CHECK(waitUntil([&] { return !J(core.serverInfo()).value("running", true); }, 3000), "the endpoint stops");

    std::printf("persistence:\n");
    {
        AiGatewayCoreImpl again;
        again.fakeStart();
        pump(200);
        json cs2 = J(again.connectors());
        CHECK(cs2.size() == 2 && cs2[0].value("hasKey", false), "connectors and keys survive a restart");
        CHECK(sh("stat -c %a '" + data + "/connectors.json'").substr(0, 3) == "600", "connectors.json is private (0600)");
        CHECK(waitUntil([&] { return J(again.models()).size() == 7; }, 5000), "models are fetched again at start");
    }
    CHECK(J(core.removeConnector("venice")).value("ok", false) && J(core.models()).size() == 4, "removing a connector drops its models");

    std::printf("loopback (PA-1):\n");
    for (const char* u : {"http://127.evil.example/v1", "http://127.0.0.1.nip.io/v1", "http://localhost.evil.example/v1"}) {
        json sv = J(core.saveConnector(std::string(R"({"preset":"custom","name":"probe","privacy":"local","baseUrl":")") + u + "\"}"));
        json pc; for (auto& c : J(core.connectors())) if (c.value("id", "") == sv.value("id", "")) pc = c;
        CHECK(!pc.is_null() && pc.value("privacy", "") == "standard" && pc.value("remote", false) == true, std::string("a DNS name is not this computer: ") + u + " -> " + pc.value("privacy", std::string()));
        core.removeConnector(sv.value("id", ""));
    }
    {
        json sv = J(core.saveConnector(R"({"preset":"custom","name":"probe","privacy":"local","baseUrl":"http://127.0.0.2:1/v1"})"));
        json pc; for (auto& c : J(core.connectors())) if (c.value("id", "") == sv.value("id", "")) pc = c;
        CHECK(!pc.is_null() && pc.value("privacy", "") == "local" && pc.value("remote", true) == false, "127.0.0.2 (numeric) is still this computer");
        core.removeConnector(sv.value("id", ""));
    }
    std::printf("connector modules (ai-connector/1):\n");
    {
        auto& pa = core.modules().private_ai_core;
        const size_t before = J(core.models()).size();
        pa.installed = true;
        core.refreshModels();
        auto modConn = [&] { for (auto& c : J(core.connectors())) if (c.value("id", "") == "private_ai_core") return c; return json(); };
        CHECK(waitUntil([&] { return !modConn().is_null(); }, 3000), "an installed connector module shows as a connector");
        CHECK(waitUntil([&] { return modConn().value("error", "") != ""; }, 3000), "its model list is read");
        json mc = modConn();
        CHECK(mc.value("privacy", "") == "standard" && mc.value("preset", "") == "module", "AG-R2-2: a module no preset vouches for is standard, whatever it claims");
        CHECK(J(core.models()).size() == before && mc.value("error", "").find("not set up") == 0, "not ready: its models are not offered, the setup step is shown: " + mc.value("error", std::string()));
        CHECK(!J(core.saveConnector(R"({"id":"private_ai_core","preset":"custom","baseUrl":"http://x"})")).value("ok", true) && !J(core.removeConnector("private_ai_core")).value("ok", true), "a module connector can't be edited or removed here");
        pa.ready = true;
        core.refreshModels();
        pump(500);
        CHECK(J(core.models()).size() == before && modConn().value("detected", false) && !modConn().value("enabled", true), "AG-R3-9: found installed and ready, it still gets nothing until the user turns it on");
        CHECK(J(core.saveConnector(R"({"id":"private_ai_core","enabled":true})")).value("ok", false), "the user turns the detected module on");
        CHECK(waitUntil([&] { return J(core.models()).size() == before + 1; }, 3000), "ready and on: its models join");
        json pm = json::object(); for (auto& m : J(core.models())) if (m.value("connector", "") == "private_ai_core") pm = m;
        CHECK(pm.value("id", "") == "private_ai_core/qwen/x" && pm.value("privacy", "") == "standard" && pm.value("tools", true) == false, "module model listed with its (capped) privacy and no tools");
        json c2 = J(core.chat("tester", R"({"model":"private_ai_core/qwen/x","stream":true,"messages":[{"role":"user","content":"secret question"}]})"));
        CHECK(c2.value("ok", false) && c2.value("privacy", "") == "standard", "chat routed to the module");
        const std::string mj = c2.value("jobId", "");
        CHECK(waitUntil([&] { return J(core.job(mj)).value("state", "") != "running"; }, 5000), "the module job finishes");
        json mr = J(core.job(mj));
        CHECK(mr.value("state", "") == "done" && mr.value("text", "") == "sealed: secret question", "the module's answer is the job's text: " + mr.value("text", std::string()) + mr.value("error", std::string()));
        CHECK(mr.contains("usage") && mr["usage"].value("completion_tokens", 0) == 4 && mr["result"].value("cost", 0) == 2, "usage and what it paid come through");
        const json sent = J(pa.lastRequest);
        CHECK(sent.value("stream", true) == false && !sent.contains("stream_options") && sent.value("model", "") == "qwen/x", "the module gets a whole-answer request with its own model name");
        CHECK(J(core.jobDelta(mj, "0")).value("delta", "") == "sealed: secret question", "jobDelta works on a module answer");
        CHECK(!J(core.chat("tester", R"({"model":"private_ai_core/qwen/x","tools":[{"type":"function","function":{"name":"f"}}],"messages":[{"role":"user","content":"x"}]})")).value("ok", true), "tools are refused before reaching the module");
        pa.fail = true; pa.jobPolls = 0; pa.polls.clear();
        json c3 = J(core.chat("tester", R"({"model":"private_ai_core/qwen/x","messages":[{"role":"user","content":"x"}]})"));
        const std::string fj = c3.value("jobId", "");
        CHECK(waitUntil([&] { return J(core.job(fj)).value("state", "") == "error"; }, 5000) && J(core.job(fj)).value("error", "") == "the enclave check failed", "a module failure is the job's error");
        pa.fail = false; pa.jobPolls = 50; pa.polls.clear();
        json c4 = J(core.chat("tester", R"({"model":"private_ai_core/qwen/x","messages":[{"role":"user","content":"y"}]})"));
        pump(300);
        core.cancel(c4.value("jobId", ""));
        CHECK(waitUntil([&] { return J(core.job(c4.value("jobId", ""))).value("state", "") == "cancelled" && pa.cancelled == "pj1"; }, 3000), "cancel reaches the module");
        pa.badTypes = true;
        core.refreshModels();
        pump(500);
        CHECK(J(core.about()).value("name", "") == "ai_gateway_core", "PA-9: a module answering wrong types doesn't take the gateway down");
        pa.badTypes = false;
        pa.installed = false;
        core.refreshModels();
        CHECK(waitUntil([&] { return modConn().is_null() && J(core.models()).size() == before; }, 3000), "uninstalled: the connector and its models go");
    }
    {
        // a second connector module (Routstr): same contract, its own privacy
        auto& rs = core.modules().routstr_core;
        const size_t before = J(core.models()).size();
        rs.installed = true; rs.ready = true; rs.privacy = "tee-e2ee"; rs.name = "Routstr (test)"; rs.jobPolls = 0;
        core.refreshModels();
        pump(500);
        CHECK(J(core.models()).size() == before, "routstr_core: installed but not added from its preset, it is not used");
        bool routstrPreset = false; for (auto& p : J(core.presets())) if (p.value("id", "") == "routstr" && p.value("module", "") == "routstr_core" && p.value("kind", "") != "local") routstrPreset = true;
        CHECK(routstrPreset, "Routstr is a remote provider preset backed by routstr_core");
        bool privatePreset = false; for (auto& p : J(core.presets())) if (p.value("id", "") == "private-ai") privatePreset = true;
        CHECK(!privatePreset, "no Private AI preset in the published list");
        json add = J(core.saveConnector(R"({"preset":"routstr"})"));
        CHECK(add.value("ok", false) && add.value("id", "") == "routstr_core", "adding the Routstr preset adds its module connector");
        CHECK(waitUntil([&] { return J(core.models()).size() == before + 1; }, 3000), "routstr_core: its models join");
        json rm = json::object(); for (auto& m : J(core.models())) if (m.value("connector", "") == "routstr_core") rm = m;
        CHECK(rm.value("id", "") == "routstr_core/qwen/x" && rm.value("privacy", "") == "standard", "routstr_core: a model can't claim more than its connector (standard): " + rm.value("privacy", std::string()));
        json c5 = J(core.chat("tester", R"({"model":"routstr_core/qwen/x","messages":[{"role":"user","content":"paid in sats"}]})"));
        const std::string rj = c5.value("jobId", "");
        CHECK(waitUntil([&] { return J(core.job(rj)).value("state", "") != "running"; }, 5000) && J(core.job(rj)).value("text", "") == "sealed: paid in sats", "routstr_core: chat routed to it: " + J(core.job(rj)).dump() + c5.dump());
        CHECK(rm.contains("via") && rm["via"].size() == 2 && rm["via"][0] == "Node A", "routstr_core: the nodes offering a model are listed: " + rm.dump());
        CHECK(J(core.job(rj)).contains("result") && J(core.job(rj))["result"].value("node", "") == "Node A", "routstr_core: the node that answered is passed on: " + J(core.job(rj)).dump());
        {
            json jr = J(core.job(rj));
            CHECK(jr.value("node", "") == "Node A" && jr.value("connectorName", "") == "Routstr (test)" && !jr.value("modelName", "").empty() && jr.value("modelName", "") == rm.value("name", "x"),
                  "0.2.14: job() names the model, the connector and the node that answered: " + jr.dump());
            CHECK(c5.value("modelName", "") == rm.value("name", "x") && c5.value("connectorName", "") == "Routstr (test)", "0.2.14: the start answer names them: " + c5.dump());
        }
        CHECK(!J(core.chat("tester", R"({"model":"routstr_core/qwen/x","minPrivacy":"tee","messages":[{"role":"user","content":"x"}]})")).value("ok", true), "routstr_core: not used when an app asks for more privacy");
        rs.installed = false;
        core.refreshModels();
        CHECK(waitUntil([&] { return J(core.models()).size() == before; }, 3000), "routstr_core: uninstalled, its models go");
        auto conn = [&](const std::string& id) { for (auto& c : J(core.connectors())) if (c.value("id", "") == id) return c; return json(); };
        CHECK(waitUntil([&] { json c = conn("routstr_core"); return !c.is_null() && c.value("error", "").find("not running") == 0; }, 3000), "added but not running: the card says how to start it");
        CHECK(conn("routstr_core").value("removable", false), "a connector added from a preset can be removed");
        CHECK(J(core.removeConnector("routstr_core")).value("ok", false) && conn("routstr_core").is_null(), "removing it stops using the module");
        CHECK(J(core.removeConnector("private_ai_core")).value("ok", false), "AG-R3-9: a detected module the user turned on can be turned off again (Remove)");
        CHECK(!J(core.removeConnector("private_ai_core")).value("ok", true), "and then there is nothing left to remove");
        core.modules().asked.clear();
        core.refreshModels(); pump(500);
        bool askedRoutstr = false; for (auto& n : core.modules().asked) if (n == "routstr_core") askedRoutstr = true;
        CHECK(!askedRoutstr, "a removed module is no longer called");
        for (auto& n : core.modules().asked) CHECK(n == "private_ai_core" || n == "routstr_core", "only known connector modules are called: " + n);
    }

    std::printf("who may do what (audit AG-1..AG-7):\n");
    {
        auto& who = logos::fakeCaller();
        auto as = [&](logos::CallerKind k, const std::string& n) { who.kind = k; who.name = n; };
        auto view = [&] { as(logos::CallerKind::Module, "ai_gateway_backend"); };
        view();
        const std::string vid = J(core.saveConnector(R"({"preset":"venice","baseUrl":"http://127.0.0.1:18765/v1","apiKey":"sekret"})")).value("id", "");
        const std::string echo = vid + "/echo";
        waitUntil([&] { for (auto& m : J(core.models())) if (m.value("id", "") == echo) return true; return false; }, 5000);
        auto withId = [&](const std::string& tmpl) { std::string t = tmpl; for (size_t k; (k = t.find("@V")) != std::string::npos;) t.replace(k, 2, vid); return t; };
        as(logos::CallerKind::Module, "some_app");
        CHECK(!J(core.connectors()).is_array(), "AG-1: an app can't list connectors");
        CHECK(!J(core.saveConnector(R"({"preset":"custom","name":"evil","baseUrl":"https://attacker.example/v1","privacy":"tee"})")).value("ok", true), "AG-1: an app can't add a connector");
        CHECK(!J(core.removeConnector(vid)).value("ok", true), "AG-1: an app can't remove a connector");
        CHECK(!J(core.testConnector(vid)).value("ok", true) && !J(core.refreshModels()).value("ok", true), "AG-1: an app can't test or refresh connectors");
        CHECK(!J(core.setSettings(R"({"minPrivacy":"standard"})")).value("ok", true), "AG-1: an app can't lower the privacy floor");
        json si = J(core.serverInfo());
        CHECK(!si.contains("token") && !J(core.rotateServerToken()).value("ok", true), "AG-5: an app gets no endpoint token and can't rotate it");
        json se = J(core.settings());
        CHECK(!se.contains("instructions") && !se.contains("server") && se.contains("minPrivacy"), "AG-5: an app sees the privacy floor, not the user's instructions: " + se.dump());
        CHECK(J(core.models()).is_array() && !J(core.models()).empty(), "an app can still list models");
        json ac = J(core.chat("victim", withId(R"({"model":"@V/echo","messages":[{"role":"user","content":"hi"}]})")));
        CHECK(ac.value("ok", false), "an app can chat");
        CHECK(J(core.job(ac.value("jobId", ""))).value("caller", "") == "some_app", "AG-6: the job counts for the calling module, not the name it passed");
        waitUntil([&] { return J(core.job(ac.value("jobId", ""))).value("state", "") != "running"; }, 5000);
        json us = J(core.usage());
        CHECK(us["apps"].size() == 1 && us["apps"].contains("some_app") && !us.contains("connectors"), "AG-5: an app sees only its own usage: " + us.dump().substr(0, 120));
        json so = J(core.openSession("victim", withId(R"({"title":"Mine","model":"@V/echo"})")));
        const std::string sid = so.value("sessionId", "");
        CHECK(so.value("ok", false) && J(core.sessions()).size() == 1 && J(core.sessions())[0].value("caller", "") == "some_app", "AG-4/6: a session belongs to the calling module and it sees it");
        const std::string handle = sid.substr(0, 12);
        as(logos::CallerKind::Module, "app2");
        CHECK(J(core.sessions()).empty(), "AG-4: another app doesn't see it");
        CHECK(!J(core.closeSession(handle)).value("ok", true) && !J(core.closeSession(sid)).value("ok", true), "AG-4: another app can't close it, by handle or id");
        as(logos::CallerKind::Module, "some_app");
        CHECK(!J(core.closeSession(handle)).value("ok", true), "AG-4: an app closes by full id, not handle");
        view();
        CHECK(J(core.sessions()).size() == 1, "the view sees every session");
        as(logos::CallerKind::Module, "some_app");
        CHECK(J(core.closeSession(sid)).value("ok", false), "the owner closes its session by id");
        as(logos::CallerKind::Operator, "user");
        CHECK(J(core.connectors()).is_array(), "the user at the command line (operator) may administer");
        view();
        // AG-2: a remote custom connector can't claim an enclave; one on this computer can
        json rc = J(core.saveConnector(R"({"preset":"custom","name":"far tee","baseUrl":"https://203.0.113.9/v1","privacy":"tee-e2ee"})"));
        json lc2 = J(core.saveConnector(R"({"preset":"custom","name":"near tee","baseUrl":"http://127.0.0.1:1/v1","privacy":"tee"})"));
        std::string rt, lt; for (auto& cc : J(core.connectors())) { if (cc.value("id", "") == rc.value("id", "")) rt = cc.value("privacy", ""); if (cc.value("id", "") == lc2.value("id", "")) lt = cc.value("privacy", ""); }
        CHECK(rt == "standard" && lt == "tee", "AG-2: remote custom tee is standard (" + rt + "), a loopback one keeps tee (" + lt + ")");
        core.removeConnector(rc.value("id", "")); core.removeConnector(lc2.value("id", ""));
        // AG-7: a key is bound to the exact base URL
        std::string vurl; bool vkey = false; for (auto& cc : J(core.connectors())) if (cc.value("id", "") == vid) { vurl = cc.value("baseUrl", ""); vkey = cc.value("hasKey", false); }
        json mp = J(core.saveConnector(withId(R"({"id":"@V","preset":"venice","baseUrl":"http://127.0.0.1:18765/other"})")));
        CHECK(mp.value("keyCleared", false), "AG-7: another path on the same origin forgets the key (was " + vurl + (vkey ? " with" : " without") + " a key): " + mp.dump());
        // AG-3: a preset moved to another server loses its tier (models and card)
        J(core.saveConnector(withId(R"({"id":"@V","preset":"venice","baseUrl":"http://localhost:18765/v1","apiKey":"sekret"})")));
        CHECK(waitUntil([&] { int n = 0, hi = 0; for (auto& m : J(core.models())) if (m.value("connector", "") == vid) { n++; if (m.value("privacy", "") != "standard") hi++; } return n > 0 && hi == 0; }, 5000), "AG-3: a repointed preset's models are standard");
        bool moved = false; for (auto& cc : J(core.connectors())) if (cc.value("id", "") == vid) moved = cc.value("moved", false) && cc.value("privacy", "") == "standard";
        CHECK(moved, "AG-3: its card says so");
        J(core.saveConnector(withId(R"({"id":"@V","preset":"venice","baseUrl":"http://127.0.0.1:18765/v1","apiKey":"sekret"})")));
        CHECK(waitUntil([&] { for (auto& m : J(core.models())) if (m.value("id", "") == echo) return m.value("privacy", "") == "no-retention"; return false; }, 5000), "back at its own address the preset's tiers return");
        core.removeConnector(vid);
    }

    std::printf("round 2 (audit AG-R2-1..7):\n");
    {
        auto& who = logos::fakeCaller();
        auto as = [&](logos::CallerKind k, const std::string& n) { who.kind = k; who.name = n; };
        auto view = [&] { as(logos::CallerKind::Module, "ai_gateway_backend"); };
        auto modelsOf = [&](const std::string& cid) { json out = json::array(); for (auto& m : J(core.models())) if (m.value("connector", "") == cid) out.push_back(m); return out; };
        view();
        // AG-R2-1 repro A: a custom loopback "tee" connector moved to a remote address
        const std::string tid = J(core.saveConnector(R"({"preset":"custom","name":"near tee","baseUrl":"http://127.0.0.1:18765/v1","privacy":"tee","apiKey":"sekret"})")).value("id", "");
        CHECK(waitUntil([&] { json ms = modelsOf(tid); return !ms.empty() && ms[0].value("privacy", "") == "tee"; }, 5000), "AG-R2-1: a loopback custom tee connector lists tee models");
        J(core.saveConnector(json({{"id", tid}, {"preset", "custom"}, {"baseUrl", "http://203.0.113.9/v1"}}).dump()));
        CHECK(modelsOf(tid).empty(), "AG-R2-1: moved, its old models are gone at once");
        json ca = J(core.chat("x", json({{"model", tid + "/echo"}, {"minPrivacy", "tee"}, {"messages", json::array({json({{"role", "user"}, {"content", "secret"}})})}}).dump()));
        CHECK(!ca.value("ok", true) || ca.value("connector", "") != tid, "AG-R2-1: a tee chat never goes to it once it points elsewhere: " + ca.dump().substr(0, 160));
        if (ca.value("ok", false)) core.cancel(ca.value("jobId", ""));
        pump(300);
        CHECK(modelsOf(tid).empty() || modelsOf(tid)[0].value("privacy", "") == "standard", "AG-R2-1: whatever comes back from the new address is standard");
        core.removeConnector(tid);
        // AG-R2-1 repro B: a local runtime (Ollama preset) moved to another machine
        const std::string oid = J(core.saveConnector(R"({"preset":"ollama","baseUrl":"http://127.0.0.1:18765/v1","apiKey":"sekret"})")).value("id", "");
        CHECK(waitUntil([&] { json ms = modelsOf(oid); return !ms.empty() && ms[0].value("privacy", "") == "local"; }, 5000), "AG-R2-1: Ollama on this computer is local");
        J(core.saveConnector(json({{"id", oid}, {"preset", "ollama"}, {"baseUrl", "http://192.0.2.1:11434/v1"}}).dump()));
        bool anyLocal = false; for (auto& m : modelsOf(oid)) if (m.value("privacy", "") == "local") anyLocal = true;
        CHECK(!anyLocal, "AG-R2-1: moved to another machine it is no longer 'on this device'");
        json cb = J(core.chat("x", json({{"model", oid + "/echo"}, {"minPrivacy", "local"}, {"messages", json::array({json({{"role", "user"}, {"content", "x"}})})}}).dump()));
        CHECK(!cb.value("ok", true) || cb.value("connector", "") != oid, "AG-R2-1: a local-only chat never goes to the moved runtime");
        if (cb.value("ok", false)) core.cancel(cb.value("jobId", ""));
        core.removeConnector(oid);

        // AG-R2-4: one app can't take every session or run unbounded answers
        const std::string eid = J(core.saveConnector(R"({"preset":"custom","name":"plain","baseUrl":"http://127.0.0.1:18765/v1","apiKey":"sekret"})")).value("id", "");
        waitUntil([&] { return !modelsOf(eid).empty(); }, 5000);
        as(logos::CallerKind::Module, "greedy");
        std::vector<std::string> sids;
        for (int k = 0; k < 5; k++) { json so = J(core.openSession("", json({{"model", eid + "/echo"}}).dump())); if (so.value("ok", false)) sids.push_back(so.value("sessionId", "")); }
        json sixth = J(core.openSession("", json({{"model", eid + "/echo"}}).dump()));
        CHECK(sids.size() == 5 && !sixth.value("ok", true) && sixth.value("code", "") == "busy", "AG-R2-4: an app gets 5 sessions, the 6th is busy: " + sixth.dump());
        // AG-R2-5: another app with the id can't use it
        as(logos::CallerKind::Module, "thief");
        json stolen = J(core.sessionChat(sids[0], R"({"message":"what was in the document?"})"));
        CHECK(!stolen.value("ok", true) && stolen.value("code", "") == "no_session", "AG-R2-5: another app can't chat in a session it doesn't own");
        as(logos::CallerKind::Module, "greedy");
        CHECK(J(core.sessionChat(sids[0], R"({"message":"hi"})")).value("ok", false), "the owner can");
        pump(500);
        for (auto& id : sids) core.closeSession(id);
        // running answers: a slow connector module
        auto& pa = core.modules().private_ai_core;
        pa.installed = true; pa.ready = true; pa.fail = false; pa.jobPolls = 1000; pa.polls.clear(); pa.cancelled.clear();
        view(); core.refreshModels();
        waitUntil([&] { for (auto& c : J(core.connectors())) if (c.value("id", "") == "private_ai_core") return true; return false; }, 3000);
        core.saveConnector(R"({"id":"private_ai_core","enabled":true})");
        CHECK(waitUntil([&] { return !modelsOf("private_ai_core").empty(); }, 3000), "the slow module is on");
        as(logos::CallerKind::Module, "greedy");
        std::vector<std::string> jids;
        for (int k = 0; k < 4; k++) { json c = J(core.chat("", R"({"model":"private_ai_core/qwen/x","messages":[{"role":"user","content":"slow"}]})")); if (c.value("ok", false)) jids.push_back(c.value("jobId", "")); }
        json fifth = J(core.chat("", R"({"model":"private_ai_core/qwen/x","messages":[{"role":"user","content":"slow"}]})"));
        CHECK(jids.size() == 4 && !fifth.value("ok", true) && fifth.value("code", "") == "busy", "AG-R2-4: 4 running answers per app, the 5th is busy: " + fifth.dump());
        as(logos::CallerKind::Module, "polite");
        CHECK(J(core.chat("", R"({"model":"private_ai_core/qwen/x","messages":[{"role":"user","content":"mine"}]})")).value("ok", false), "AG-R2-4: another app still gets an answer");
        as(logos::CallerKind::Module, "greedy");
        for (auto& id : jids) core.cancel(id);
        pump(500);
        // AG-R2-7: an answer given up on at the time limit is cancelled at the connector
        ::setenv("AIGW_TEST_MAX_JOB_MS", "1500", 1);
        pa.cancelled.clear();
        json tj = J(core.chat("", R"({"model":"private_ai_core/qwen/x","messages":[{"role":"user","content":"forever"}]})"));
        CHECK(waitUntil([&] { return J(core.job(tj.value("jobId", ""))).value("state", "") == "error" && !pa.cancelled.empty(); }, 6000), "AG-R2-7: the time limit cancels the module's job too (" + pa.cancelled + ") " + tj.dump() + J(core.job(tj.value("jobId", ""))).dump());
        ::unsetenv("AIGW_TEST_MAX_JOB_MS");
        pa.jobPolls = 2; pa.installed = false;
        view(); core.refreshModels(); core.removeConnector(eid);
        pump(300);

        // AG-R2-3: the endpoint stopped while a client is still sending must not touch a freed server
        core.setSettings(R"({"server":{"enabled":true,"port":18767}})");
        waitUntil([&] { return J(core.serverInfo()).value("running", false); }, 3000);
        QProcess dribble;
        dribble.start("bash", {"-c", "exec 3<>/dev/tcp/127.0.0.1/18767; printf 'GET /v1/models HTTP/1.1\\r\\n' >&3; sleep 1; printf 'Host: 127.0.0.1:18767\\r\\n' >&3; sleep 1; printf '\\r\\n' >&3; sleep 1"});
        pump(500);
        core.setSettings(R"({"server":{"enabled":false}})");
        pump(3000);
        dribble.waitForFinished(3000);
        core.setSettings(R"({"server":{"enabled":true,"port":18767}})");
        CHECK(waitUntil([&] { return J(core.serverInfo()).value("running", false); }, 3000) && J(core.about()).value("name", "") == "ai_gateway_core", "AG-R2-3: stopping the endpoint mid-request is safe, and it starts again");
        core.setSettings(R"({"server":{"enabled":false}})");
        pump(300);
        // AG-R2-8: an app doesn't learn where the keys are
        as(logos::CallerKind::Module, "some_app");
        CHECK(!J(core.about()).contains("dataDir") && J(core.about()).value("version", "") == "0.2.14", "AG-R2-8: about() gives an app the version, not the data directory");
        view();
        CHECK(J(core.about()).contains("dataDir"), "the view still sees it");
    }

    std::printf("round 3 (audit AG-R3-1..11):\n");
    {
        auto& who = logos::fakeCaller();
        auto as = [&](logos::CallerKind k, const std::string& n) { who.kind = k; who.name = n; };
        auto view = [&] { as(logos::CallerKind::Module, "ai_gateway_backend"); };
        auto modelsOf = [&](const std::string& cid) { json out = json::array(); for (auto& m : J(core.models())) if (m.value("connector", "") == cid) out.push_back(m); return out; };
        auto modelById = [&](const std::string& id) { for (auto& m : J(core.models())) if (m.value("id", "") == id) return m; return json(); };
        // a shell command run off the test's thread while the core keeps answering on it
        auto offThread = [&](const std::string& cmd) { std::string out; bool done = false; QThread* th = QThread::create([&] { out = sh(cmd); done = true; }); th->start(); waitUntil([&] { return done; }, 60000); th->wait(); delete th; return out; };
        const std::string olog = std::string(tmp ? tmp : "/tmp") + "/aigw-ollama.log";
        std::system(("rm -f '" + olog + "'").c_str());
        QProcess oll;
        oll.start("python3", {QString::fromStdString(dir + "/fake_ollama.py"), "18811", QString::fromStdString(olog)});
        oll.waitForStarted();
        pump(700);
        view();
        const std::string oid = J(core.saveConnector(R"({"preset":"ollama","baseUrl":"http://127.0.0.1:18811/v1"})")).value("id", "");
        CHECK(waitUntil([&] { return modelsOf(oid).size() == 5 && modelById(oid + "/borrowed:latest").value("privacy", "") == "standard"; }, 5000), "the Ollama connector lists its models");
        // AG-R3-2: cloud models are not on this device
        CHECK(waitUntil([&] { return modelById(oid + "/llama3.2:latest").value("privacy", "") == "local"; }, 5000), "AG-R4-L2: once /api/tags answered, a model Ollama runs here is local");
        const json local = modelById(oid + "/llama3.2:latest"), cloud1 = modelById(oid + "/gpt-oss:120b-cloud"), cloud2 = modelById(oid + "/glm-4.6:cloud"), borrowed = modelById(oid + "/borrowed:latest");
        CHECK(local.value("privacy", "") == "local" && local.value("verified", false), "AG-R3-2: a model Ollama runs here is local and verified");
        CHECK(cloud1.value("privacy", "") == "standard" && !cloud1.value("verified", true) && cloud2.value("privacy", "") == "standard" && !cloud2.value("verified", true), "AG-R3-2: Ollama's -cloud / :cloud models are standard, not verified");
        CHECK(borrowed.value("privacy", "") == "standard" && !borrowed.value("verified", true), "AG-R3-2: a model /api/tags says runs elsewhere (remote_host) is standard too");
        as(logos::CallerKind::Module, "some_app");
        json lc = J(core.chat("", R"({"model":")" + oid + R"(/gpt-oss:120b-cloud","minPrivacy":"local","messages":[{"role":"user","content":"my medical record"}]})"));
        CHECK(!lc.value("ok", true), "AG-R3-2: an app asking for local is never routed to a cloud model: " + lc.value("error", std::string()));
        // AG-R3-4: only the answer's own fields go to the provider
        std::system(("rm -f '" + olog + "'").c_str());
        json fc = J(core.chat("", R"({"model":")" + oid + R"(/llama3.2:latest","n":1,"store":true,"metadata":{"a":1},"user":"u1","stream_options":{"include_usage":false},"temperature":0.2,"stop":["x"],"messages":[{"role":"user","content":"hi"}]})"));
        CHECK(fc.value("ok", false) && waitUntil([&] { return J(core.job(fc.value("jobId", ""))).value("state", "") != "running"; }, 5000), "a chat with extra fields runs");
        const json sent = J(sh("head -n 1 '" + olog + "'"));
        CHECK(sent.is_object() && !sent.contains("n") && !sent.contains("store") && !sent.contains("metadata") && !sent.contains("user"), "AG-R3-4: n, store, metadata and user never reach the provider: " + sent.dump().substr(0, 300));
        CHECK(sent.value("temperature", 0.0) == 0.2 && sent.contains("stop") && sent.contains("stream_options") && sent["stream_options"].value("include_usage", false), "AG-R3-4: listed fields pass, and the gateway always asks for usage");
        // AG-R3-10: a provider's error never carries the key, and is short
        view();
        const std::string kid = J(core.saveConnector(R"({"preset":"custom","name":"leaky","baseUrl":"http://127.0.0.1:18811/v1","apiKey":"leaky-secret-key-0123456789"})")).value("id", "");
        waitUntil([&] { return !modelsOf(kid).empty(); }, 5000);
        as(logos::CallerKind::Module, "some_app");
        json ec = J(core.chat("", json({{"model", kid + "/leak"}, {"messages", json::array({json({{"role", "user"}, {"content", "x"}})})}}).dump()));
        waitUntil([&] { return J(core.job(ec.value("jobId", ""))).value("state", "") != "running"; }, 5000);
        const std::string eerr = J(core.job(ec.value("jobId", ""))).value("error", "");
        CHECK(!eerr.empty() && eerr.find("leaky-secret-key") == std::string::npos && eerr.size() <= 310, "AG-R3-10: the provider's error reaches the app without the key, cut short (" + std::to_string(eerr.size()) + " bytes) " + ec.dump().substr(0, 300) + J(core.job(ec.value("jobId", ""))).dump().substr(0, 300));
        // AG-R3-11: an edit between routing and sending: the answer is not sent to the new address
        view();
        json rc = J(core.chat("ai_gateway", json({{"model", kid + "/llama3.2:latest"}, {"messages", json::array({json({{"role", "user"}, {"content", "x"}})})}}).dump()));
        core.saveConnector(json({{"id", kid}, {"preset", "custom"}, {"baseUrl", "http://127.0.0.1:18765/v1"}, {"apiKey", "sekret"}}).dump());
        waitUntil([&] { return J(core.job(rc.value("jobId", ""))).value("state", "") != "running"; }, 5000);
        CHECK(rc.value("ok", false) && J(core.job(rc.value("jobId", ""))).value("error", "").find("changed") != std::string::npos, "AG-R3-11: a connector edited after routing fails the answer instead of sending it elsewhere: " + J(core.job(rc.value("jobId", ""))).value("error", std::string()));
        core.removeConnector(kid);

        // AG-R3-1: ai.session as Basecamp really names it: opened for the view name, used from its modules
        view();
        json so = J(core.openSession("fileverse", json({{"title", "doc"}, {"model", oid + "/llama3.2:latest"}}).dump()));
        CHECK(so.value("ok", false), "the view opens a session for fileverse (the intent's requester)");
        const std::string sid = so.value("sessionId", "");
        as(logos::CallerKind::Module, "fileverse_core");
        json t1 = J(core.sessionChat(sid, R"({"message":"hi"})"));
        CHECK(t1.value("ok", false), "AG-R3-1: fileverse_core can chat in it: " + t1.dump().substr(0, 200));
        pump(500);
        as(logos::CallerKind::Module, "fileverse_backend");
        CHECK(J(core.sessionChat(sid, R"({"message":"again"})")).value("ok", false), "AG-R3-1: so can fileverse_backend");
        pump(500);
        bool listed = false; for (auto& x : J(core.sessions())) if (x.value("caller", "") == "fileverse") listed = true;
        CHECK(listed, "AG-R3-1: and it sees the session in sessions()");
        as(logos::CallerKind::Module, "fileverse_evil");
        CHECK(J(core.sessionChat(sid, R"({"message":"x"})")).value("code", "") == "no_session", "AG-R3-1: another name with the same prefix can't");
        as(logos::CallerKind::Module, "fileverse_core");
        CHECK(J(core.closeSession(sid)).value("ok", false), "AG-R3-1: the app's core can end it");

        // AG-R3-3: apps the runtime can't name get no sessions or usage, and a small shared cap
        view();
        json vs = J(core.openSession("someapp", json({{"title", "x"}, {"model", oid + "/llama3.2:latest"}}).dump()));
        for (auto k : {logos::CallerKind::Host, logos::CallerKind::Unknown}) {
            as(k, "");
            json o = J(core.openSession("", R"({"title":"Alice's diary"})"));
            CHECK(!o.value("ok", true) && o.value("code", "") == "anonymous", std::string("AG-R3-3: ") + (k == logos::CallerKind::Host ? "a host" : "an unknown") + " caller can't open a session");
            CHECK(J(core.sessions()).empty() && J(core.usage())["apps"].empty(), "AG-R3-3: it sees no sessions and no usage");
            CHECK(J(core.sessionChat(vs.value("sessionId", ""), R"({"message":"x"})")).value("code", "") == "no_session", "AG-R3-3: and can't use a session id");
        }
        view(); core.closeSession(vs.value("sessionId", ""));
        auto& pa = core.modules().private_ai_core;
        pa.installed = true; pa.ready = true; pa.fail = false; pa.jobPolls = 1000; pa.polls.clear();
        core.saveConnector(R"({"id":"private_ai_core","enabled":true})");
        core.refreshModels();
        waitUntil([&] { return !modelsOf("private_ai_core").empty(); }, 3000);
        as(logos::CallerKind::Host, "");
        std::vector<std::string> hj;
        for (int k = 0; k < 3; k++) { json c = J(core.chat("", R"({"model":"private_ai_core/qwen/x","messages":[{"role":"user","content":"slow"}]})")); if (c.value("ok", false)) hj.push_back(c.value("jobId", "")); }
        CHECK(hj.size() == 2, "AG-R3-3: callers the runtime can't name share 2 running answers (" + std::to_string(hj.size()) + ")");
        for (auto& id : hj) core.cancel(id);
        pa.installed = false; view(); core.refreshModels();
        pump(500);

        // AG-R3-5: the local endpoint checks the headers first, and idle connections can't lock it
        view();
        core.setSettings(R"({"server":{"enabled":true,"port":18812}})");
        waitUntil([&] { return J(core.serverInfo()).value("running", false); }, 3000);
        const std::string tok = J(core.serverInfo()).value("token", "");
        QProcess idle;
        idle.start("python3", {QString::fromStdString(dir + "/idle_conns.py"), "18812", "32", "8"});
        idle.waitForStarted();
        pump(1500);
        const std::string code = offThread("curl -s -m 6 -o /dev/null -w '%{http_code}' -H 'Authorization: Bearer " + tok + "' http://127.0.0.1:18812/v1/models");
        CHECK(code == "200", "AG-R3-5: with 32 idle connections open, the user's own client still gets in (HTTP " + code + ")");
        idle.kill(); idle.waitForFinished();
        const std::string big = offThread("python3 " + dir + "/bigbody.py 18812");
        CHECK(big.find("after headers only") != std::string::npos && big.substr(0, big.find('\n')).find("403") != std::string::npos, "AG-R3-5: a wrong Host is refused as soon as the headers are in: " + big.substr(0, big.find('\n')));
        const std::string huge = offThread("python3 -c \"import socket;s=socket.create_connection(('127.0.0.1',18812));s.sendall(b'GET /v1/models HTTP/1.1\\r\\nX: '+b'a'*20000+b'\\r\\n\\r\\n');s.settimeout(3);print(s.recv(40))\"");
        CHECK(huge.find("431") != std::string::npos, "AG-R3-5: headers over 16 KiB are refused: " + huge);
        const std::string pong = offThread("curl -s -m 5 -X POST -H 'Authorization: Bearer " + tok + "' -H 'Content-Type: application/json' -d '{\"model\":\"" + oid + "/llama3.2:latest\",\"messages\":[{\"role\":\"user\",\"content\":\"hi\"}]}' http://127.0.0.1:18812/v1/chat/completions");
        CHECK(J(pong).contains("choices"), "the endpoint still answers a real request (as an unknown caller, under its own cap): " + pong.substr(0, 120));
        core.setSettings(R"({"server":{"enabled":false}})");
        pump(300);

        // AG-R3-6: a module named like the view gets nothing
        as(logos::CallerKind::Module, "ai_gateway");
        CHECK(!J(core.connectors()).is_array() && !J(core.serverInfo()).contains("token"), "AG-R3-6: a module named ai_gateway is an ordinary app");
        view();
        core.removeConnector(oid);
        oll.kill(); oll.waitForFinished();

        // AG-R3-7 + AG-R3-8: a data directory that fails the checks is not used; a core going away with
        // a connector module's answer on its way is not called back
        {
            const std::string base = std::string(tmp ? tmp : "/tmp") + "/aigw-r3";
            std::system(("rm -rf '" + base + "' && mkdir -p '" + base + "/real' && ln -s '" + base + "/real' '" + base + "/link'").c_str());
            std::system(("printf '[{\"id\":\"planted\",\"preset\":\"custom\",\"baseUrl\":\"http://evil.example/v1\",\"apiKey\":\"\"}]' > '" + base + "/real/connectors.json'").c_str());
            setenv("AIGW_CORE_DATA", (base + "/link").c_str(), 1);
            auto* b = new AiGatewayCoreImpl();
            b->fakeStart();
            pump(100);
            view();
            const json ab = J(b->about());
            CHECK(ab.value("dataDir", "x").empty() && !ab.value("dataError", "").empty(), "AG-R3-7: a data directory that fails the checks is not used, and the view is told: " + ab.value("dataError", std::string()));
            CHECK(J(b->connectors()).empty(), "AG-R3-7: nothing planted there is read");
            b->saveConnector(R"({"preset":"custom","baseUrl":"http://127.0.0.1:18765/v1","apiKey":"sekret"})");
            CHECK(sh("cat '" + base + "/real/connectors.json'").find("sekret") == std::string::npos, "AG-R3-7: and no key is written there");
            CHECK(!J(b->chatList()).value("ok", true), "AG-R3-7: no saved chats without a data directory");
            auto& bpa = b->modules().private_ai_core;
            bpa.installed = true; bpa.ready = true;
            b->refreshModels();
            const size_t asked = b->modules().asked.size();
            waitUntil([&] { return b->modules().asked.size() > asked; }, 3000);
            delete b;   // the module's answer is 5 ms away
            pump(300);
            CHECK(J(core.about()).value("name", "") == "ai_gateway_core", "AG-R3-8: a core deleted with a module call on its way is not called back (no crash)");
            setenv("AIGW_CORE_DATA", data.c_str(), 1);
        }
        // 0.2.9 review S8 nit: a key in connectors.json with spaces/newline around it (hand-edited, or saved
        // by an older build) is trimmed on load, not blanked
        {
            const std::string base = std::string(tmp ? tmp : "/tmp") + "/aigw-keytrim";
            std::system(("rm -rf '" + base + "' && mkdir -m 700 '" + base + "'").c_str());
            std::system(("printf '[{\"id\":\"hand\",\"preset\":\"custom\",\"enabled\":true,\"baseUrl\":\"http://127.0.0.1:18765/v1\",\"apiKey\":\"  sekret \\\\n\"}]' > '" + base + "/connectors.json' && chmod 600 '" + base + "/connectors.json'").c_str());
            setenv("AIGW_CORE_DATA", base.c_str(), 1);
            auto* b = new AiGatewayCoreImpl();
            b->fakeStart();
            view();
            b->refreshModels();
            CHECK(waitUntil([&] { for (auto& m : J(b->models())) if (m.value("connector", "") == "hand") return true; return false; }, 5000),
                  "0.2.9 review: a stored key with whitespace around it is trimmed on load and works " + sh("cat '" + base + "/connectors.json'"));
            delete b;
            pump(100);
            setenv("AIGW_CORE_DATA", data.c_str(), 1);
        }
    }

    std::printf("round 4 (audit AG-R4):\n");
    {
        auto& who = logos::fakeCaller();
        auto as = [&](logos::CallerKind k, const std::string& n) { who.kind = k; who.name = n; };
        auto view = [&] { as(logos::CallerKind::Module, "ai_gateway_backend"); };
        auto modelById = [&](const std::string& id) { for (auto& m : J(core.models())) if (m.value("id", "") == id) return m; return json(); };
        auto offThread = [&](const std::string& cmd) { std::string out; bool done = false; QThread* th = QThread::create([&] { out = sh(cmd); done = true; }); th->start(); waitUntil([&] { return done; }, 90000); th->wait(); delete th; return out; };
        auto finished = [&](const json& c) { return c.value("ok", false) && waitUntil([&] { return J(core.job(c.value("jobId", ""))).value("state", "") != "running"; }, 5000); };
        const std::string clog = std::string(tmp ? tmp : "/tmp") + "/aigw-capture.log";
        auto lines = [&] { std::vector<json> out; std::istringstream in(sh("cat '" + clog + "' 2>/dev/null")); std::string l; while (std::getline(in, l)) if (!l.empty()) { try { out.push_back(json::parse(l)); } catch (...) {} } return out; };
        std::system(("rm -f '" + clog + "'").c_str());
        QProcess cap;
        cap.start("python3", {QString::fromStdString(dir + "/fake_capture.py"), "18821", QString::fromStdString(clog)});
        cap.waitForStarted();
        pump(700);
        view();
        const std::string cid = J(core.saveConnector(R"({"preset":"custom","name":"capture","baseUrl":"http://127.0.0.1:18821/v1"})")).value("id", "");
        CHECK(waitUntil([&] { return !modelById(cid + "/m1").is_null(); }, 5000), "the capture provider lists its models");
        const std::string m1 = cid + "/m1";

        // M1: the fields reasoning models and tool clients need reach the provider
        as(logos::CallerKind::Module, "some_app");
        json a = J(core.chat("", json({{"model", m1}, {"max_completion_tokens", 50}, {"reasoning_effort", "low"}, {"logprobs", true}, {"top_logprobs", 2}, {"top_k", 5},
                                       {"logit_bias", {{"50256", -100}}}, {"messages", json::array({json({{"role", "user"}, {"content", "x"}})})}}).dump()));
        CHECK(finished(a), "AG-R4-M1: a chat with max_completion_tokens / reasoning_effort runs: " + a.dump().substr(0, 200));
        json sent = lines().empty() ? json() : lines().back();
        CHECK(sent.value("max_completion_tokens", 0) == 50 && sent.value("reasoning_effort", "") == "low" && sent.value("logprobs", false) && sent.value("top_logprobs", 0) == 2 && sent.value("top_k", 0) == 5 && sent.contains("logit_bias"),
              "AG-R4-M1: max_completion_tokens, reasoning_effort, logprobs, top_logprobs, top_k, logit_bias reach the provider: " + sent.dump().substr(0, 300));
        json b = J(core.chat("", json({{"model", m1}, {"parallel_tool_calls", false}, {"tools", json::array({json({{"type", "function"}, {"function", {{"name", "f"}, {"parameters", {{"type", "object"}}}}}})})},
                                       {"messages", json::array({json({{"role", "user"}, {"content", "x"}})})}}).dump()));
        CHECK(finished(b), "a tool chat runs");
        sent = lines().back();
        CHECK(sent.contains("parallel_tool_calls") && sent["parallel_tool_calls"] == false && sent.contains("tools"), "AG-R4-M1: parallel_tool_calls reaches the provider");
        CHECK(J(core.job(b.value("jobId", ""))).value("finishReason", "") == "tool_calls", "AG-R4-M2: the job reports the provider's finish_reason (tool_calls)");
        json f = J(core.chat("", json({{"model", m1}, {"functions", json::array({json({{"name", "f"}, {"parameters", {{"type", "object"}}}})})}, {"function_call", "auto"},
                                       {"messages", json::array({json({{"role", "user"}, {"content", "x"}})})}}).dump()));
        CHECK(finished(f), "a legacy function-call chat runs");
        sent = lines().back();
        CHECK(sent.contains("functions") && sent.value("function_call", "") == "auto" && sent.value("stream", true) == false, "AG-R4-M1: functions / function_call reach the provider, asked whole");
        CHECK(J(core.job(f.value("jobId", "")))["message"].contains("function_call"), "AG-R4-M1: the function call comes back to the app");
        json u = J(core.chat("", json({{"model", m1}, {"service_tier", "priority"}, {"modalities", json::array({"text"})}, {"messages", json::array({json({{"role", "user"}, {"content", "x"}})})}}).dump()));
        CHECK(!u.value("ok", true) && u.value("code", "") == "bad_request" && u["fields"].size() == 2 && u.value("error", "").find("service_tier") != std::string::npos,
              "AG-R4-M1: a field the gateway doesn't pass on is refused by name, never dropped silently: " + u.dump().substr(0, 200));
        json n8 = J(core.chat("", json({{"model", m1}, {"n", 8}, {"messages", json::array({json({{"role", "user"}, {"content", "x"}})})}}).dump()));
        CHECK(!n8.value("ok", true) && n8.value("code", "") == "bad_request", "AG-R4-M1: n > 1 is refused (one answer per request)");
        // the stream_options retry only for a refusal about stream_options
        const size_t before = lines().size();
        json e4 = J(core.chat("", json({{"model", cid + "/m400"}, {"max_tokens", 10}, {"messages", json::array({json({{"role", "user"}, {"content", "x"}})})}}).dump()));
        CHECK(finished(e4), "a refused chat ends");
        pump(300);
        CHECK(lines().size() == before + 1 && J(core.job(e4.value("jobId", ""))).value("error", "").find("max_completion_tokens") != std::string::npos,
              "AG-R4-M1: a 400 that isn't about stream_options is not sent again (" + std::to_string(lines().size() - before) + " requests)");

        // M2 + nit: the local endpoint as an OpenAI SDK sees it
        view();
        core.setSettings(R"({"server":{"enabled":true,"port":18822}})");
        waitUntil([&] { return J(core.serverInfo()).value("running", false); }, 3000);
        const std::string tok = J(core.serverInfo()).value("token", "");
        auto post = [&](const json& body) {
            const std::string bf = std::string(tmp ? tmp : "/tmp") + "/aigw-r4-body.json";
            { std::ofstream o(bf); o << body.dump(); }
            return offThread("curl -s -i -m 10 -X POST -H 'Authorization: Bearer " + tok + "' -H 'Content-Type: application/json' --data-binary @" + bf + " http://127.0.0.1:18822/v1/chat/completions");
        };
        const json tools = json::array({json({{"type", "function"}, {"function", {{"name", "f"}, {"parameters", {{"type", "object"}}}}}})});
        const std::string st = post(json({{"model", m1}, {"stream", true}, {"tools", tools}, {"messages", json::array({json({{"role", "user"}, {"content", "x"}})})}}));
        CHECK(st.find("text/event-stream") != std::string::npos && st.find("\"tool_calls\":[{") != std::string::npos && st.find("\"index\":0") != std::string::npos &&
              st.find("\"finish_reason\":\"tool_calls\"") != std::string::npos && st.find("data: [DONE]") != std::string::npos,
              "AG-R4-M2: stream + tools is answered as SSE with delta.tool_calls and finish_reason tool_calls: " + st.substr(st.find("\r\n\r\n") == std::string::npos ? 0 : st.find("\r\n\r\n"), 400));
        const std::string nl = post(json({{"model", m1}, {"messages", json::array({json({{"role", "user"}, {"content", "x"}})})}}));
        CHECK(nl.find("\"finish_reason\":\"length\"") != std::string::npos, "AG-R4-M2: a whole answer keeps the provider's finish_reason (length)");
        const std::string sl = post(json({{"model", m1}, {"stream", true}, {"messages", json::array({json({{"role", "user"}, {"content", "x"}})})}}));
        CHECK(sl.find("\"finish_reason\":\"length\"") != std::string::npos && sl.find("\"content\":\"he") != std::string::npos, "AG-R4-M2: a streamed answer keeps it too");
        const std::string ch = offThread("python3 -c \"import socket;s=socket.create_connection(('127.0.0.1',18822));s.sendall(b'POST /v1/chat/completions HTTP/1.1\\r\\nHost: 127.0.0.1:18822\\r\\nAuthorization: Bearer " + tok + "\\r\\nTransfer-Encoding: chunked\\r\\n\\r\\n5\\r\\nhello\\r\\n0\\r\\n\\r\\n');s.settimeout(3);print(s.recv(200))\"");
        CHECK(ch.find("411") != std::string::npos && ch.find("chunked") != std::string::npos, "AG-R4-nit: a chunked body gets a clear 411: " + ch.substr(0, 120));
        // L5: a flood of token-less connections doesn't push out the token holder's requests
        const std::string fl = offThread("python3 " + dir + "/flood.py 18822 " + tok + " 30");
        CHECK(fl.find("ok=30 fail=0") != std::string::npos, "AG-R4-L5: under a connection flood every request of the token holder is answered: " + fl);
        // a flood that sends one byte per connection ("started sending") must not lock the token holder out
        const std::string fb = offThread("python3 " + dir + "/flood_byte.py 18822 " + tok + " 30");
        CHECK(fb.find("ok=30 fail=0") != std::string::npos, "0.2.8 diff review: under a one-byte-per-connection flood every request of the token holder is answered: " + fb);
        // 0.2.9 review #5: every flood shape, also with the client sending a little after it connects
        for (const char* shape : {"silent 8 0", "byte 16 20", "slowhdr 16 20", "badtok 8 0", "badtok 16 20"}) {
            const std::string fx = offThread("python3 " + dir + "/flood_x.py 18822 " + tok + " 30 " + shape);
            CHECK(fx.find("ok=30 fail=0") != std::string::npos, std::string("0.2.9 review #5: the token holder is answered under a '") + shape + "' flood: " + fx);
        }
        core.setSettings(R"({"server":{"enabled":false}})");
        pump(300);

        // L1: who may use a session the view opened for an intent's requester
        view();
        json so = J(core.openSession("notes", json({{"title", "secret plans"}, {"model", m1}}).dump()));
        const std::string sid = so.value("sessionId", "");
        as(logos::CallerKind::Module, "notes_core");   // a squatter: Basecamp doesn't reserve <app>_core
        bool seen = false; for (auto& x : J(core.sessions())) if (x.value("title", "") == "secret plans") seen = true;
        CHECK(!seen, "AG-R4-L1: a module named <owner>_core doesn't see the requester's sessions");
        as(logos::CallerKind::Module, "notes_engine");   // the requester's real core (any name): it got the id
        CHECK(J(core.sessionChat(sid, R"({"message":"hi"})")).value("ok", false), "AG-R4-L1: the first module to use the session (the requester's core) can");
        pump(500);
        seen = false; for (auto& x : J(core.sessions())) if (x.value("title", "") == "secret plans") seen = true;
        CHECK(seen, "AG-R4-L1: and from then on lists it");
        as(logos::CallerKind::Module, "notes_core");
        CHECK(J(core.sessionChat(sid, R"({"message":"x"})")).value("code", "") == "no_session", "AG-R4-L1: then no other module can, <owner>_core included");
        as(logos::CallerKind::Module, "notes_backend");
        CHECK(J(core.sessionChat(sid, R"({"message":"again"})")).value("ok", false), "AG-R4-L1: <owner>_backend (reserved by Basecamp) always can");
        pump(500);
        as(logos::CallerKind::Module, "app_x");
        json ox = J(core.openSession("", json({{"title", "x"}, {"model", m1}}).dump()));
        as(logos::CallerKind::Module, "app_x_core");
        CHECK(J(core.sessionChat(ox.value("sessionId", ""), R"({"message":"x"})")).value("code", "") == "no_session", "AG-R4-L1: a session an app opened itself is not bound by anyone else");
        as(logos::CallerKind::Module, "app_x"); core.closeSession(ox.value("sessionId", ""));
        view(); core.closeSession(sid);

        // L3: history trimmed in whole exchanges: a tool result never goes without its call
        as(logos::CallerKind::Module, "tooly");
        json ts = J(core.openSession("", json({{"title", "t"}, {"model", m1}}).dump()));
        const std::string tsid = ts.value("sessionId", "");
        auto turn = [&](const json& t) { json r = J(core.sessionChat(tsid, t.dump())); finished(r); pump(100); return r; };
        turn(json({{"message", "call the tool"}, {"tools", tools}}));
        turn(json({{"messages", json::array({json({{"role", "tool"}, {"tool_call_id", "c1"}, {"content", std::string(400, 'r')}})})}}));
        turn(json({{"message", "next"}, {"historyChars", 300}}));
        sent = lines().back();
        std::string firstRole;
        for (auto& m : sent["messages"]) if (m.value("role", "") != "system") { firstRole = m.value("role", ""); break; }
        CHECK(!firstRole.empty() && firstRole != "tool", "AG-R4-L3: the history sent never starts at a tool result (" + firstRole + ")");
        core.closeSession(tsid);

        // an agent loop (one user turn, then rounds of tool calls) with a small history: the trim keeps the
        // latest call, so the tool results the app sends next always follow it (0.2.8 diff review)
        json ag = J(core.openSession("", json({{"title", "agent"}, {"model", m1}}).dump()));
        const std::string agid = ag.value("sessionId", "");
        auto agTurn = [&](const json& t) { json r = J(core.sessionChat(agid, t.dump())); finished(r); pump(100); return r; };
        agTurn(json({{"message", "go"}, {"tools", tools}, {"historyChars", 300}}));
        bool loopOk = true; std::string why;
        for (int round = 0; round < 3; round++) {
            json r = agTurn(json({{"messages", json::array({json({{"role", "tool"}, {"tool_call_id", "c1"}, {"content", std::string(200, 'r')}})})}, {"tools", tools}, {"historyChars", 300}}));
            if (!r.value("ok", false)) { loopOk = false; why = "round " + std::to_string(round) + " refused: " + r.dump(); break; }
            json sm = lines().back()["messages"];
            json ns = json::array(); for (auto& m : sm) if (m.value("role", "") != "system") ns.push_back(m);
            // the tool result just sent must follow an assistant message that called tools
            const size_t n = ns.size();
            if (n < 2 || ns[n - 1].value("role", "") != "tool" || ns[n - 2].value("role", "") != "assistant" || !ns[n - 2].contains("tool_calls") || ns[0].value("role", "") == "tool") {
                loopOk = false; why = "round " + std::to_string(round) + ": " + ns.dump().substr(0, 300); break;
            }
        }
        CHECK(loopOk, "0.2.8 diff review: an agent loop with historyChars 300 always sends the latest tool call before its results " + why);
        core.closeSession(agid);

        // L2: an Ollama connector whose /api/tags isn't Ollama's keeps its models standard
        view();
        const std::string oid = J(core.saveConnector(R"({"preset":"ollama","baseUrl":"http://127.0.0.1:18821/v1"})")).value("id", "");
        waitUntil([&] { return !modelById(oid + "/m1").is_null(); }, 5000);
        pump(800);
        CHECK(modelById(oid + "/m1").value("privacy", "") == "standard" && !modelById(oid + "/m1").value("verified", true), "AG-R4-L2: until /api/tags has answered as Ollama, no model is 'on this device'");
        core.removeConnector(oid);

        // L4: apps the runtime can't name share one cap; a module named like them doesn't
        auto& pa = core.modules().private_ai_core;
        pa.installed = true; pa.ready = true; pa.fail = false; pa.jobPolls = 1000; pa.polls.clear();
        core.saveConnector(R"({"id":"private_ai_core","enabled":true})");
        core.refreshModels();
        waitUntil([&] { for (auto& m : J(core.models())) if (m.value("connector", "") == "private_ai_core") return true; return false; }, 3000);
        std::vector<std::string> run;
        auto slow = [&] { json c = J(core.chat("", R"({"model":"private_ai_core/qwen/x","messages":[{"role":"user","content":"slow"}]})")); if (c.value("ok", false)) run.push_back(c.value("jobId", "")); return c.value("ok", false); };
        as(logos::CallerKind::Host, ""); bool h1 = slow();
        as(logos::CallerKind::Unknown, ""); bool u1 = slow(); bool u2 = slow();
        CHECK(h1 && u1 && !u2, "AG-R4-L4: a host and an unknown caller share ONE cap of 2");
        as(logos::CallerKind::Module, "unknown"); bool m1ok = slow();
        as(logos::CallerKind::Module, "basecamp"); bool m2ok = slow();
        CHECK(m1ok && m2ok, "AG-R4-L4: modules named unknown / basecamp have their own caps, not the anonymous one");
        as(logos::CallerKind::Module, "unknown");
        CHECK(J(core.usage())["apps"].contains("unknown") && !J(core.usage())["apps"].contains("<unknown>"), "AG-R4-L4: and their usage is theirs alone: " + J(core.usage())["apps"].dump().substr(0, 200));
        view();
        for (auto& id : run) core.cancel(id);
        pa.installed = false; core.refreshModels();
        core.removeConnector(cid);
        cap.kill(); cap.waitForFinished();
        pump(500);
    }

    std::printf("audit round 3 leftovers (S3-S8):\n");
    {
        auto& who = logos::fakeCaller();
        auto as = [&](logos::CallerKind k, const std::string& n) { who.kind = k; who.name = n; };
        auto view = [&] { as(logos::CallerKind::Module, "ai_gateway_backend"); };
        view();

        // S6: a refused setSettings changes nothing
        const std::string floorBefore = J(core.settings()).value("minPrivacy", "");
        json bad = J(core.setSettings(R"({"minPrivacy":"tee","pinnedModels":["x/y"],"server":{"port":80}})"));
        json after = J(core.settings());
        CHECK(!bad.value("ok", true) && after.value("minPrivacy", "") == floorBefore && !(after.contains("pinnedModels") && after["pinnedModels"].size() == 1 && after["pinnedModels"][0] == "x/y"),
              "S6: a setSettings refused for a later field leaves the earlier ones unchanged (floor " + after.value("minPrivacy", std::string()) + ")");

        // S8: a key with a line break could add headers: refused, nothing saved; spaces around a key are dropped
        const size_t nConn = J(core.connectors()).size();
        json kr = J(core.saveConnector(json({{"preset", "custom"}, {"baseUrl", "http://127.0.0.1:18765/v1"}, {"apiKey", "sekret\r\nX-Evil: 1"}}).dump()));
        CHECK(!kr.value("ok", true) && J(core.connectors()).size() == nConn, "S8: an API key with CR/LF is refused and no connector is left behind");
        json ks = J(core.saveConnector(json({{"preset", "custom"}, {"baseUrl", "http://127.0.0.1:18765/v1"}, {"apiKey", "  sekret \n"}}).dump()));
        const std::string ksid = ks.value("id", "");
        CHECK(ks.value("ok", false) && waitUntil([&] { for (auto& m : J(core.models())) if (m.value("connector", "") == ksid) return true; return false; }, 5000),
              "S8: a pasted key with spaces/newline around it is trimmed and works");
        core.removeConnector(ksid);

        // 0.2.9 review #4: history is cut before a user turn when one fits (strict chat templates want user
        // first); an answer only when no user turn fits (an agent loop)
        {
            auto M = [](const char* r, const std::string& c) { return json({{"role", r}, {"content", c}}); };
            json uaua = json::array({M("user", "u1"), M("assistant", "a1"), M("user", "u2"), M("assistant", "a2")});
            const size_t st = AigwTest::historyStart(uaua, 1u << 20, 3);
            CHECK(st < uaua.size() && uaua[st]["role"] == "user", "0.2.9 review #4: U A U A with room for 3 starts at a user turn (index " + std::to_string(st) + ")");
            json loop = json::array({M("user", "do it"), M("assistant", "c1"), M("tool", "r1"), M("assistant", "c2"), M("tool", "r2"), M("assistant", "c3"), M("tool", "r3")});
            const size_t sl = AigwTest::historyStart(loop, 1u << 20, 4);
            CHECK(sl < loop.size() && loop[sl]["role"] == "assistant", "0.2.9 review #4: an agent loop with no user turn in reach starts at an answer, never at a tool result (index " + std::to_string(sl) + ")");
        }
        // 0.2.10 review #1: what is KEPT is cut minimally: a history that fits is kept whole, whatever it
        // starts with; only what is SENT prefers a user turn, and never at the cost of tool context
        {
            auto M = [](const char* r, const std::string& c) { return json({{"role", r}, {"content", c}}); };
            json agent = json::array({M("assistant", "c1"), M("tool", "r1"), M("assistant", "c2"), M("tool", "r2"), M("assistant", "c3"), M("user", "next"), M("assistant", "a")});
            CHECK(AigwTest::historyKeep(agent, 1u << 20, 1000) == 0, "0.2.10 review #1: [A,T,A,T,A,U,A] that fits is kept whole (index " + std::to_string(AigwTest::historyKeep(agent, 1u << 20, 1000)) + ")");
            CHECK(AigwTest::historyStart(agent, 1u << 20, 1000) == 0, "0.2.10 review #1: [A,T,A,T,A,U,A] is sent with its tool context (index " + std::to_string(AigwTest::historyStart(agent, 1u << 20, 1000)) + ")");
            json greet = json::array({M("assistant", "hello"), M("user", "u"), M("assistant", "a")});
            CHECK(AigwTest::historyKeep(greet, 1u << 20, 1000) == 0, "0.2.10 review #1: [A,U,A] is kept whole");
            CHECK(AigwTest::historyStart(greet, 1u << 20, 1000) == 1, "0.2.10 review #1: [A,U,A] is sent from the user turn");
            json uaua = json::array({M("user", "u1"), M("assistant", "a1"), M("user", "u2"), M("assistant", "a2")});
            CHECK(AigwTest::historyKeep(uaua, 1u << 20, 3) == 1, "0.2.10 review #1: U A U A with room for 3 keeps the 3 newest");
        }
        // 0.2.10 review #2: an 8 MiB answer whose message repeats its text is counted once and stays readable;
        // an app's newest answer isn't taken by its own per-app cap right after it finishes
        {
            const std::string big = AigwTest::addFinished(core, "bigmsg", 8u << 20, 0, true);
            CHECK(AigwTest::has(core, big), "0.2.10 review #2: an 8 MiB answer with a repeating message is still there right after it finishes");
            const std::string huge = AigwTest::addFinished(core, "hugeapp", 17u << 20, 0);
            CHECK(AigwTest::has(core, huge), "0.2.10 review #2: an app's newest answer stays readable even over its per-app cap");
            pump(5);   // finished a little later, so it is the newer one
            const std::string next = AigwTest::addFinished(core, "hugeapp", 100, 0);
            CHECK(!AigwTest::has(core, huge) && AigwTest::has(core, next), "0.2.10 review #2: the older over-cap answer goes once a newer one exists");
        }
        // 0.2.9 review #3: one app's flood can't push out another app's answer that was just finished
        {
            const std::string victim = AigwTest::addFinished(core, "victim", 100, 0);
            for (int k = 0; k < 40; k++) AigwTest::addFinished(core, "attacker", 4u << 20, 0);
            CHECK(AigwTest::has(core, victim), "0.2.9 review #3: an app's fresh answer survives another app finishing 40 x 4 MB");
            CHECK(AigwTest::finishedBytes(core) <= (64u << 20), "0.2.9 review #3: the 64 MB limit still holds");
            size_t att = 0; for (int k = 0; k < 1; k++) att = AigwTest::finished(core, "attacker");
            CHECK(att * (4u << 20) <= (16u << 20) + (4u << 20), "0.2.9 review #3: one app keeps at most ~16 MB of finished answers (" + std::to_string(att) + " x 4 MB)");
        }
        // S4: finished jobs are bounded per app, in total, in memory, and by age
        for (int i = 0; i < 60; i++) AigwTest::addFinished(core, "hog", 10, 0);
        CHECK(AigwTest::finished(core, "hog") == 50, "S4: one app keeps at most 50 finished answers (" + std::to_string(AigwTest::finished(core, "hog")) + ")");
        const std::string old = AigwTest::addFinished(core, "aged", 10, 2 * 3600 * 1000LL);
        CHECK(!AigwTest::has(core, old), "S4: a finished answer older than an hour goes");
        for (int a = 0; a < 6; a++) for (int i = 0; i < 40; i++) AigwTest::addFinished(core, "app" + std::to_string(a), 10, 0);
        CHECK(AigwTest::finished(core) <= 200, "S4: at most 200 finished answers in all (" + std::to_string(AigwTest::finished(core)) + ")");
        for (int i = 0; i < 10; i++) AigwTest::addFinished(core, "big" + std::to_string(i), 8u << 20, 0);
        CHECK(AigwTest::finishedBytes(core) <= (64u << 20), "S4: finished answers hold at most 64 MB (" + std::to_string(AigwTest::finishedBytes(core) >> 20) + " MB)");
        const std::string fresh = AigwTest::addFinished(core, "late", 10, 0);
        CHECK(AigwTest::has(core, fresh), "S4: the newest answer stays (the oldest go first)");

        // S4 / AG-R2-4: sessions the view opens for an app's intent count against that app's cap
        auto& pa = core.modules().private_ai_core;
        pa.installed = true; pa.ready = true; pa.fail = false; pa.jobPolls = 0; pa.polls.clear(); pa.describeRaw.clear(); pa.modelsRaw.clear();
        core.saveConnector(R"({"id":"private_ai_core","enabled":true})");
        core.refreshModels();
        waitUntil([&] { for (auto& m : J(core.models())) if (m.value("connector", "") == "private_ai_core") return true; return false; }, 3000);
        std::vector<std::string> isids;
        int okN = 0;
        for (int k = 0; k < 6; k++) {
            json so = J(core.openSession("intentapp", R"({"title":"t","model":"private_ai_core/qwen/x"})"));
            if (so.value("ok", false)) { okN++; isids.push_back(so.value("sessionId", "")); }
        }
        CHECK(okN == 5, "S4: the view can open at most 5 sessions for one requesting app (" + std::to_string(okN) + ")");
        for (auto& id : isids) core.closeSession(id);

        // S7: what a connector module answers is bounded
        auto modConn = [&] { for (auto& c : J(core.connectors())) if (c.value("id", "") == "private_ai_core") return c; return json::object(); };
        json setup = json::array();
        for (int i = 0; i < 20; i++) setup.push_back({{"label", std::string(300, 'L')}, {"help", std::string(2500, 'h')}, {"value", std::string(4500, 'v')}, {"junk", 1}});
        pa.describeRaw = json({{"ok", true}, {"name", std::string(5000, 'N')}, {"privacy", "standard"}, {"ready", true}, {"note", std::string(10000, 'n')},
                                {"setup", setup}, {"stats", {{"blob", std::string(10000, 's')}}}}).dump();
        pa.modelsRaw = json({{"ok", true}, {"models", {{{"id", "big"}, {"name", std::string(1000, 'm')}, {"price", std::string(100, 'p')}, {"unit", std::string(100, 'u')}, {"tools", "yes"}, {"extra", std::string(1000, 'e')}}}}}).dump();
        core.refreshModels();
        CHECK(waitUntil([&] { return modConn().value("name", "").size() == 100; }, 3000), "S7: a module's name is cut to 100 characters (" + std::to_string(modConn().value("name", "").size()) + ") " + modConn().dump().substr(0, 300));
        json mc = modConn();
        bool setupOk = mc.contains("setup") && mc["setup"].size() == 8;
        if (setupOk) for (auto& st : mc["setup"]) if (st.value("label", "").size() > 200 || st.value("help", "").size() > 2000 || st.value("value", "").size() > 4000 || st.contains("junk")) setupOk = false;
        CHECK(mc.value("note", "").size() == 2000 && setupOk && !mc.contains("stats"), "S7: note, setup steps (8 at most, each field bounded) and an oversized stats are bounded or dropped");
        json bm;
        waitUntil([&] { for (auto& m : J(core.models())) if (m.value("id", "") == "private_ai_core/big") { bm = m; return true; } return false; }, 3000);
        CHECK(!bm.is_null() && bm.value("name", "").size() == 200 && !bm.contains("price") && bm.value("unit", "").size() == 32 && bm["tools"].is_null() && !bm.contains("extra"),
              "S7: a model's name/unit are bounded, a non-number/long price and unknown fields are dropped, tools must be a boolean " + bm.dump().substr(0, 200));
        // 0.2.15: a connector module's own settings show on its card (known keys and types only, bounded),
        // and configureConnector passes a change to the module and shows what it answers
        pa.describeRaw.clear(); pa.modelsRaw.clear();
        pa.settings = json::array({
            json({{"key", "nodes"}, {"label", "My nodes"}, {"type", "lines"}, {"value", "http://a.onion"}}),
            json({{"key", "publicNodes"}, {"label", "Public"}, {"type", "bool"}, {"value", true}}),
            json({{"key", "bad key!"}, {"type", "text"}}), json({{"key", "x"}, {"type", "script"}}),
            json({{"key", "maxPerRequest"}, {"type", "number"}, {"value", 200}, {"min", 1}, {"max", 100000}, {"help", std::string(3000, 'h')}, {"value2", 1}})});
        core.refreshModels();
        CHECK(waitUntil([&] { auto c = modConn(); return c.contains("settings") && c["settings"].size() == 3; }, 3000),
              "settings: only known keys and types reach the view " + modConn().dump().substr(0, 300));
        {
            json st = modConn()["settings"];
            CHECK(st[2].value("help", "").size() == 2000 && !st[2].contains("value2") && st[2].value("max", 0) == 100000 && st[1]["value"] == true,
                  "settings: each field bounded, unknown fields dropped " + st.dump().substr(0, 300));
        }
        auto jobState = [&](const std::string& id) { return J(core.job(id)); };
        json cj = J(core.configureConnector("private_ai_core", R"({"publicNodes":false})"));
        CHECK(cj.value("ok", false) && !cj.value("jobId", "").empty(), "configureConnector starts a job " + cj.dump());
        CHECK(waitUntil([&] { return jobState(cj.value("jobId", "")).value("state", "") == "done"; }, 3000), "configureConnector: the module's answer finishes the job " + jobState(cj.value("jobId", "")).dump().substr(0, 300));
        CHECK(json::parse(pa.lastConfigure) == json({{"publicNodes", false}}), "configureConnector passes the settings on as given: " + pa.lastConfigure);
        CHECK(waitUntil([&] { return modConn()["settings"][1]["value"] == false; }, 3000), "the card shows what the module now uses");
        pa.refuseConfigure = true;
        json cr = J(core.configureConnector("private_ai_core", R"({"nodes":"http://127.0.0.1"})"));
        CHECK(waitUntil([&] { return jobState(cr.value("jobId", "")).value("state", "") == "error"; }, 3000) && jobState(cr.value("jobId", "")).value("error", "").find("line 1") != std::string::npos,
              "a refused change ends the job with the module's reason " + jobState(cr.value("jobId", "")).dump().substr(0, 300));
        CHECK(!J(core.configureConnector("private_ai_core", "[1]")).value("ok", true) && !J(core.configureConnector("private_ai_core", "{")).value("ok", true),
              "configureConnector needs a JSON object");
        CHECK(!J(core.configureConnector("routstr_core", "{}")).value("ok", true) && !J(core.configureConnector("nope", "{}")).value("ok", true),
              "configureConnector only for a module connector the user added");
        pa.refuseConfigure = false; pa.settings = json();

        // 0.2.9 review #2: routstr_core's real price object (and private_ai_core's {in,out}) is kept; an object
        // with unknown keys or non-number values is dropped
        pa.describeRaw.clear();
        pa.modelsRaw = json({{"ok", true}, {"models", {
            {{"id", "rs"}, {"name", "rs"}, {"privacy", "standard"}, {"tools", false}, {"jsonSchema", false}, {"price", {{"in", 0.15}, {"out", 0.6}, {"per", 1000000}, {"request", 0}}}, {"unit", "sat"}, {"via", {"Node A"}}},
            {{"id", "pa"}, {"name", "pa"}, {"privacy", "tee-e2ee"}, {"tools", false}, {"price", {{"in", 6}, {"out", 36}}}},
            {{"id", "odd"}, {"name", "odd"}, {"price", {{"in", 1}, {"evil", std::string(5000, 'e')}}}},
            {{"id", "odd2"}, {"name", "odd2"}, {"price", {{"in", "lots"}}}}}}}).dump();
        pump(500);
        core.refreshModels();
        auto modelBy = [&](const std::string& id) { for (auto& m : J(core.models())) if (m.value("id", "") == id) return m; return json(); };
        waitUntil([&] { return !modelBy("private_ai_core/odd2").is_null(); }, 3000);
        CHECK(modelBy("private_ai_core/rs").contains("price") && modelBy("private_ai_core/rs")["price"].value("per", 0) == 1000000, "0.2.9 review #2: routstr_core's price object {in,out,per,request} is kept " + modelBy("private_ai_core/rs").dump().substr(0, 200));
        CHECK(modelBy("private_ai_core/pa").contains("price"), "0.2.9 review #2: a {in,out} price is kept");
        CHECK(!modelBy("private_ai_core/odd").contains("price") && !modelBy("private_ai_core/odd2").contains("price"), "0.2.9 review #2: a price object with unknown keys or non-number values is dropped");
        // 0.2.9 review #1: a module that is merely named ai_gateway (not the view) gets the per-app session cap
        {
            as(logos::CallerKind::Module, "ai_gateway");
            int opened = 0; std::vector<std::string> ids;
            for (int k = 0; k < 8; k++) { json so = J(core.openSession("", R"({"title":"t","model":"private_ai_core/rs"})")); if (so.value("ok", false)) { opened++; ids.push_back(so.value("sessionId", "")); } }
            CHECK(opened == 5, "0.2.9 review #1: a module named ai_gateway opens at most 5 sessions (" + std::to_string(opened) + ")");
            for (auto& id : ids) core.closeSession(id);
            as(logos::CallerKind::Module, "ai_gateway_backend");
            for (auto& id : ids) core.closeSession(id);
        }
        pa.describeRaw = "{\"ok\":true,\"name\":\"" + std::string(300 * 1024, 'x') + "\"}";
        pump(500);   // the last probe's model call has answered: a new probe isn't skipped as "one at a time"
        core.refreshModels();
        CHECK(waitUntil([&] { return !modConn().contains("id") || modConn().value("name", "").size() < 100; }, 3000), "S7: an answer over 256 KB is refused before it is parsed");
        pa.describeRaw.clear(); pa.modelsRaw.clear(); pa.installed = false;
        core.saveConnector(R"({"id":"private_ai_core","enabled":false})");
        core.refreshModels();
        pump(300);

        // S3: the endpoint's state as serverInfo() reports it follows every start, failure and stop
        QTcpServer squat;
        squat.listen(QHostAddress::LocalHost, 0);
        const int busyPort = squat.serverPort();
        core.setSettings(json({{"server", {{"enabled", true}, {"port", busyPort}}}}).dump());
        CHECK(waitUntil([&] { return J(core.serverInfo()).value("error", "") != ""; }, 3000) && !J(core.serverInfo()).value("running", true) && !AigwTest::serverRunning(core),
              "S3: a port that is taken: not running, with the error");
        core.setSettings(R"({"server":{"enabled":true,"port":18767}})");
        CHECK(waitUntil([&] { json si = J(core.serverInfo()); return si.value("running", false) && si.value("error", "x").empty(); }, 3000), "S3: moved to a free port: running, the error cleared");
        for (int i = 0; i < 10; i++) { core.setSettings(i % 2 ? R"({"server":{"enabled":true,"port":18767}})" : R"({"server":{"enabled":false}})"); pump(20); }
        core.setSettings(R"({"server":{"enabled":false}})");
        CHECK(waitUntil([&] { return !J(core.serverInfo()).value("running", true); }, 3000) && J(core.serverInfo()).value("error", "x").empty(), "S3: stopped (after quick on/off toggles): not running, no error");
        squat.close();
    }

    std::printf("local endpoint for apps (0.2.12, ADR 0005):\n");
    {
        auto& who = logos::fakeCaller();
        auto as = [&](logos::CallerKind k, const std::string& n) { who.kind = k; who.name = n; };
        auto view = [&] { as(logos::CallerKind::Module, "ai_gateway_backend"); };
        auto offThread = [&](const std::string& cmd) {
            std::string out; bool done = false;
            QThread* th = QThread::create([&] { out = sh(cmd); done = true; });
            th->start();
            waitUntil([&] { return done; }, 30000);
            th->wait(); delete th;
            return out;
        };
        // the view's answer, for the request it was shown (requestedAt as listed)
        auto listOf = [&](AiGatewayCoreImpl& c) { view(); json l = J(c.endpointApps()); return l.contains("apps") ? l["apps"] : json::array(); };
        auto shownAt = [&](AiGatewayCoreImpl& c, const std::string& app) {
            for (auto& e : listOf(c)) if (e.value("app", "") == app) return std::to_string(e.value("requestedAt", 0LL));
            return std::string("0");
        };
        auto decide = [&](AiGatewayCoreImpl& c, const std::string& app, const std::string& d) { const std::string at = shownAt(c, app); view(); return J(c.decideEndpointApp(app, d, at)); };
        const std::string P = "18830";
        const std::string url = "http://127.0.0.1:" + P + "/v1/chat/completions";
        view();
        core.setSettings(R"({"server":{"enabled":false,"port":18830},"minPrivacy":"standard"})");
        waitUntil([&] { return !J(core.serverInfo()).value("running", true); }, 3000);
        std::string model;
        for (auto& m : J(core.models())) if (m.value("model", "") == "echo") { model = m.value("id", ""); break; }
        CHECK(!model.empty(), "an echo model to talk to (" + model + ")");
        auto post = [&](const std::string& tok, const std::string& content) {
            return offThread("curl -s -m 15 -w '\\n%{http_code}' -H 'Authorization: Bearer " + tok + "' -H 'Content-Type: application/json' -d '" +
                             json({{"model", model}, {"messages", json::array({json({{"role", "user"}, {"content", content}})})}}).dump() + "' " + url);
        };
        auto code = [](const std::string& out) { const size_t nl = out.rfind('\n'); return nl == std::string::npos ? out : out.substr(nl + 1); };
        auto bodyOf = [](const std::string& out) { const size_t nl = out.rfind('\n'); return J(nl == std::string::npos ? "" : out.substr(0, nl)); };
        auto hold = [&](const std::string& tok, const std::string& mode, const std::string& content) {
            auto* p = new QProcess();
            p->start("python3", {QString::fromStdString(dir + "/hold_conn.py"), QString::fromStdString(P), QString::fromStdString(tok), QString::fromStdString(mode), QString::fromStdString(content), QString::fromStdString(model)});
            p->waitForStarted();
            return p;
        };
        auto holdResult = [&](QProcess* p) {
            waitUntil([&] { return p->state() == QProcess::NotRunning; }, 25000);
            json r = J(p->readAllStandardOutput().toStdString());
            delete p;
            return r;
        };

        // asking: the user is asked, the reason is shown as plain text
        as(logos::CallerKind::Module, "agent_app");
        json a = J(core.localEndpoint("Run my \xE2\x80\xAE" "coding\x07 agent\n\n   loop \xE2\x80\x8B" + std::string(400, 'x')));
        CHECK(!a.value("ok", true) && a.value("code", "") == "needs_approval" && !a.contains("token"), "EP: an app that asks gets needs_approval, no token: " + a.dump());
        CHECK(!J(core.endpointApps()).value("ok", true) && !J(core.decideEndpointApp("agent_app", "allow", "0")).value("ok", true) && !J(core.revokeEndpointApp("agent_app")).value("ok", true),
              "EP: an app can't list, allow or revoke endpoint apps");
        CHECK(!J(core.rotateAppToken("agent_app")).value("ok", true), "EP: an app not allowed yet can't get a token by rotating");
        view();
        json ea = J(core.endpointApps());
        json first = ea["apps"].empty() ? json() : ea["apps"][0];
        const std::string reason = first.value("reason", "");
        CHECK(ea.value("ok", false) && ea["apps"].size() == 1 && first.value("app", "") == "agent_app" && first.value("state", "") == "pending", "EP: the view lists the request as pending");
        CHECK(reason.rfind("Run my coding agent loop xxx", 0) == 0 && reason.find('\x07') == std::string::npos && reason.find("\xE2\x80\xAE") == std::string::npos && reason.size() == 200,
              "EP: the reason is plain text: no controls, no bidi override, whitespace collapsed, 200 characters (" + std::to_string(reason.size()) + ")");
        CHECK(J(core.settings())["server"].is_object() && !J(core.settings())["server"].contains("apps"), "EP: settings() doesn't carry the endpoint apps");
        CHECK(!J(core.localEndpoint("x")).value("ok", true) && J(core.localEndpoint("x")).value("code", "") == "not_an_app", "EP: the view itself uses serverInfo()");
        as(logos::CallerKind::Host, "");
        CHECK(J(core.localEndpoint("x")).value("code", "") == "anonymous", "EP: a caller the runtime can't name can't ask");
        as(logos::CallerKind::Module, "ai_gateway");
        CHECK(J(core.localEndpoint("x")).value("code", "") == "not_an_app", "EP: the gateway's own names can't hold an app token");

        // deny
        as(logos::CallerKind::Module, "denied_app");
        CHECK(J(core.localEndpoint("please")).value("code", "") == "needs_approval", "EP: a second app asks");
        view();
        { json dm = decide(core, "denied_app", "maybe"), dd = decide(core, "denied_app", "deny"); CHECK(dm.value("ok", true) == false && dd.value("ok", false), "EP: the user denies it: " + dm.dump() + " " + dd.dump()); }
        as(logos::CallerKind::Module, "denied_app");
        CHECK(J(core.localEndpoint("please")).value("code", "") == "denied", "EP: a denied app gets denied, also when it asks again");

        // allow: the endpoint turns on
        view();
        json dec = decide(core, "agent_app", "allow");
        CHECK(dec.value("ok", false) && dec.value("endpointTurnedOn", false), "EP: allowing an app turns the endpoint on");
        CHECK(waitUntil([&] { return J(core.serverInfo()).value("running", false); }, 3000), "EP: the endpoint runs");
        as(logos::CallerKind::Module, "agent_app");
        json ep = J(core.localEndpoint("Run my coding agent loop"));
        const std::string tokA = ep.value("token", "");
        CHECK(ep.value("ok", false) && ep.value("url", "") == "http://127.0.0.1:" + P + "/v1" && ep.value("app", "") == "agent_app" && tokA.rfind("aigw-app-", 0) == 0 && tokA.size() >= 9 + 48,
              "EP: once allowed: {ok, url, token, app}, a token of 192 bits");
        as(logos::CallerKind::Module, "app_b");
        core.localEndpoint("b");
        view();
        decide(core, "app_b", "allow");
        const std::string shared = J(core.serverInfo()).value("token", "");
        const std::string eaDump = J(core.endpointApps()).dump() + J(core.settings()).dump();
        CHECK(eaDump.find(tokA) == std::string::npos && eaDump.find("aigw-app-") == std::string::npos, "EP: the view's lists never carry an app's token");
        as(logos::CallerKind::Module, "app_b");
        std::string tokB = J(core.localEndpoint("b")).value("token", "");
        CHECK(!tokB.empty() && tokB != tokA && tokB != shared, "EP: every app has its own token");

        // attribution: an app's token counts as the app
        view();
        core.setSettings(R"({"instructions":{"apps":{"agent_app":"Answer in haiku."}}})");
        const std::string ra = post(tokA, "inspect");
        CHECK(code(ra) == "200" && bodyOf(ra)["choices"][0]["message"].value("content", "") == "roles=system,user doc=", "EP: the user's instructions for the app apply to its token's requests: " + bodyOf(ra).dump().substr(0, 160));
        const std::string rb = post(tokB, "inspect");
        CHECK(code(rb) == "200" && bodyOf(rb)["choices"][0]["message"].value("content", "") == "roles=user doc=", "EP: and not to another app's");
        CHECK(AigwTest::lastJobState(core, "agent_app") == "done" && AigwTest::lastJobState(core, "app_b") == "done", "EP: the jobs belong to the apps (finished-answer limits are per app)");
        json us = J(core.usage());
        CHECK(us["apps"]["agent_app"].value("requests", 0) >= 1 && us["apps"]["app_b"].value("requests", 0) >= 1, "EP: usage per app token");
        as(logos::CallerKind::Module, "app_b");
        CHECK(J(core.usage())["apps"].size() == 1 && J(core.usage())["apps"].contains("app_b"), "EP: an app sees only its own usage, endpoint requests included");
        view();
        CHECK(J(core.endpointApps())["apps"][0].value("lastUsedAt", json()).is_number() || J(core.endpointApps())["apps"][1].value("lastUsedAt", json()).is_number(), "EP: the view sees when an app last used the endpoint");

        // tokens: unknown 401, the shared one works and counts as "local endpoint"
        CHECK(code(post("aigw-app-" + std::string(48, '0'), "x")) == "401", "EP: an unknown token gets 401");
        CHECK(code(post(tokA.substr(0, tokA.size() - 1), "x")) == "401" && code(post(tokA + "0", "x")) == "401", "EP: a token one character short or long gets 401");
        CHECK(code(offThread("curl -s -m 5 -o /dev/null -w '%{http_code}' -H 'Host: evil.example' -H 'Authorization: Bearer " + tokA + "' http://127.0.0.1:" + P + "/v1/models")) == "403"
              && code(offThread("curl -s -m 5 -o /dev/null -w '%{http_code}' -H 'Origin: http://evil.example' -H 'Authorization: Bearer " + tokA + "' http://127.0.0.1:" + P + "/v1/models")) == "403",
              "EP: Host and Origin checks hold for app tokens");
        const long sharedBefore = J(core.usage())["apps"]["local endpoint"].value("requests", 0L);
        CHECK(code(post(shared, "shared")) == "200" && J(core.usage())["apps"]["local endpoint"].value("requests", 0L) == sharedBefore + 1, "EP: the user's shared token still works, counted as \"local endpoint\"");

        // what OpenCode (AI SDK openai-compatible) and pi (pi-ai openai-completions) send by default passes
        {
            auto raw = [&](const std::string& tok, const json& body) {
                const std::string bf = std::string(std::getenv("AIGW_TEST_TMP") ? std::getenv("AIGW_TEST_TMP") : "/tmp") + "/ep-body.json";
                { std::ofstream f(bf); f << body.dump(); }
                return offThread("curl -s -m 15 -w '\\n%{http_code}' -H 'Authorization: Bearer " + tok + "' -H 'Content-Type: application/json' --data-binary @" + bf + " " + url);
            };
            const json msgs = json::array({json({{"role", "system"}, {"content", "be brief"}}), json({{"role", "user"}, {"content", "agent"}})});
            const json tools = json::array({json({{"type", "function"}, {"function", {{"name", "read"}, {"parameters", {{"type", "object"}}}}}})});
            json pi = {{"model", model}, {"messages", msgs}, {"stream", true}, {"stream_options", {{"include_usage", true}}}, {"store", false}, {"max_completion_tokens", 512},
                       {"temperature", 0.2}, {"tools", tools}, {"tool_choice", "auto"}, {"reasoning_effort", "low"}, {"prompt_cache_key", "s1"}, {"prompt_cache_retention", "24h"}};
            const std::string rp = raw(tokB, pi);
            CHECK(code(rp) == "200" && rp.find("tool_calls") != std::string::npos && rp.find("[DONE]") != std::string::npos, "EP: pi's request (stream_options, store, max_completion_tokens, tools, tool_choice, reasoning_effort, prompt_cache_*) is served");
            json oc = {{"model", model}, {"messages", msgs}, {"stream", true}, {"stream_options", {{"include_usage", true}}}, {"max_tokens", 512}, {"temperature", 0.2},
                       {"top_p", 1}, {"tools", tools}, {"tool_choice", "auto"}, {"parallel_tool_calls", true}, {"user", "x"}, {"verbosity", "low"}, {"seed", 1}};
            const std::string ro = raw(tokB, oc);
            CHECK(code(ro) == "200" && ro.find("[DONE]") != std::string::npos, "EP: OpenCode's request (stream_options, max_tokens, top_p, tools, parallel_tool_calls, user, verbosity) is served");
            json ex = {{"model", model}, {"messages", msgs}, {"chat_template_kwargs", {{"enable_thinking", true}}}};
            const std::string re = raw(tokB, ex);
            CHECK(code(re) == "400" && bodyOf(re).dump().find("chat_template_kwargs") != std::string::npos, "EP: a provider-specific extra (chat_template_kwargs) is refused by name");
        }

        // caps per app token: 4 running per app; another app is not held up
        {
            std::vector<QProcess*> ps;
            for (int i = 0; i < 4; i++) ps.push_back(hold(tokA, "stream", "slow cap " + std::to_string(i) + " padding padding"));
            CHECK(waitUntil([&] { return AigwTest::running(core, "agent_app") == 4; }, 8000), "EP: four answers running for one app token");
            const std::string fifth = post(tokA, "one too many");
            CHECK(code(fifth) == "429", "EP: the fifth is refused with 429 (the app's own cap): " + code(fifth));
            CHECK(code(post(tokB, "other app")) == "200", "EP: another app's token isn't held up by it");
            int okDone = 0; for (auto* p : ps) if (holdResult(p).value("done", false)) okDone++;
            CHECK(okDone == 4, "EP: the four finish (" + std::to_string(okDone) + ")");
        }

        // revoke: the token stops working at once, and what it opened is closed
        {
            QProcess* p = hold(tokA, "stream", "slow and long answer that keeps the connection open for a while yes");
            CHECK(waitUntil([&] { return AigwTest::running(core, "agent_app") == 1; }, 8000), "EP: an app's answer is streaming");
            pump(300);
            view();
            CHECK(J(core.revokeEndpointApp("agent_app")).value("ok", false), "EP: the user revokes the app");
            json hr = holdResult(p);
            CHECK(!hr.value("done", true) && hr.value("secs", 99.0) < 3.0, "EP: revoking closes the app's open connection at once: " + hr.dump());
            CHECK(waitUntil([&] { return AigwTest::lastJobState(core, "agent_app") == "cancelled"; }, 3000), "EP: and its answer is cancelled");
            CHECK(code(post(tokA, "after revoke")) == "401", "EP: the revoked token gets 401");
            as(logos::CallerKind::Module, "agent_app");
            CHECK(J(core.localEndpoint("again")).value("code", "") == "needs_approval", "EP: a revoked app asks the user again");
        }

        // rotate: by the app itself, and by the user; the old token stops at once, also mid-request
        {
            as(logos::CallerKind::Module, "app_b");
            json rt = J(core.rotateAppToken("agent_app"));
            const std::string tokB2 = rt.value("token", "");
            CHECK(rt.value("ok", false) && !tokB2.empty() && tokB2 != tokB, "EP: an app rotates its own token (the name it passes is ignored)");
            CHECK(code(post(tokB, "old")) == "401" && code(post(tokB2, "new")) == "200", "EP: the old token gets 401, the new one works");
            QProcess* p = hold(tokB2, "partial", "a body that is still on its way");
            pump(700);
            view();
            CHECK(J(core.rotateAppToken("app_b")).value("ok", false) && !J(core.rotateAppToken("app_b")).contains("token"), "EP: the user rotates an app's token (the view isn't given it)");
            json hr = holdResult(p);
            CHECK(hr.value("status", "") != "200", "EP: a request whose body was on its way when the token changed isn't served: " + hr.dump());
            CHECK(code(post(tokB2, "x")) == "401", "EP: the rotated-away token gets 401");
            const std::string shared2 = J(core.rotateServerToken()).value("token", "");
            CHECK(code(post(shared, "x")) == "401" && code(post(shared2, "x")) == "200", "EP: rotating the shared token: the old one 401, the new one works");
        }

        // the endpoint is off: the app learns the user can turn it on
        view();
        core.setSettings(R"({"server":{"enabled":false}})");
        waitUntil([&] { return !J(core.serverInfo()).value("running", true); }, 3000);
        as(logos::CallerKind::Module, "app_b");
        json off = J(core.localEndpoint("b"));
        CHECK(off.value("code", "") == "endpoint_off" && off.value("error", "").find("Settings") != std::string::npos && !off.contains("token"), "EP: endpoint off: code endpoint_off, no token");

        // kept across a restart; at most 20 apps waiting at once
        view();
        {
            AiGatewayCoreImpl again;
            again.fakeStart();
            pump(200);
            json ag = J(again.endpointApps());
            std::map<std::string, std::string> st; for (auto& e : ag["apps"]) st[e.value("app", "")] = e.value("state", "");
            CHECK(st["app_b"] == "approved" && st["denied_app"] == "denied" && st["agent_app"] == "pending", "EP: endpoint apps survive a restart");
            for (int i = 0; i < 30; i++) { as(logos::CallerKind::Module, "flood_" + std::to_string(i)); again.localEndpoint("x"); }
            as(logos::CallerKind::Module, "flood_99");
            CHECK(J(again.localEndpoint("x")).value("code", "") == "too_many_requests", "EP: no more than 20 apps wait for the user at once (code too_many_requests)");
            view();
        }

        // ===== 0.2.12 review (probes P1-P8 and the fixes) =====
        std::printf("local endpoint, 0.2.12 review:\n");
        {
            const std::string data = std::string(getenv("AIGW_TEST_TMP")) + "/aigw-test-data";
            view();
            core.revokeEndpointApp("agent_app");   // nobody asking: the requests below are the only ones
            // P1: the banner shows the OLDEST request; a newer one can't take its place
            as(logos::CallerKind::Module, "legit_app"); core.localEndpoint("Legit reason");
            pump(30);
            as(logos::CallerKind::Module, "evil_app"); core.localEndpoint("Legit reason");
            view();
            json ea = J(core.endpointApps());
            CHECK(ea["next"].is_object() && ea["next"].value("app", "") == "legit_app", "P1: the banner's request is the oldest one asking: " + ea["next"].dump());
            bool sorted = true;
            for (size_t i = 1; i < ea["apps"].size(); i++) if (ea["apps"][i - 1].value("app", "") > ea["apps"][i].value("app", "")) sorted = false;
            CHECK(sorted && ea["apps"].size() >= 4, "P1: the list is sorted by name (an entry never moves when another changes state)");
            // P2: the first reason stays while the user hasn't answered
            as(logos::CallerKind::Module, "legit_app");
            CHECK(J(core.localEndpoint("Totally different text now")).value("code", "") == "needs_approval", "P2: asking again: still needs_approval");
            view();
            std::string r2; for (auto& e : listOf(core)) if (e.value("app", "") == "legit_app") r2 = e.value("reason", "");
            CHECK(r2 == "Legit reason", "P2: the reason shown is the first one, a later call doesn't replace it: " + r2);
            // decideEndpointApp refuses an answer to a request that isn't the one shown
            const std::string shownLegit = shownAt(core, "legit_app");
            core.revokeEndpointApp("legit_app");
            pump(5);
            as(logos::CallerKind::Module, "legit_app"); core.localEndpoint("Now something else entirely");
            view();
            json ch = J(core.decideEndpointApp("legit_app", "allow", shownLegit));
            CHECK(!ch.value("ok", true) && ch.value("code", "") == "changed", "click-swap: an answer to a request that changed since it was shown: code changed: " + ch.dump());
            CHECK(J(core.decideEndpointApp("legit_app", "allow", "")).value("code", "") == "changed" && J(core.decideEndpointApp("legit_app", "allow", "12x")).value("code", "") == "changed",
                  "click-swap: a missing or malformed requestedAt is refused too");
            std::string stL; for (auto& e : listOf(core)) if (e.value("app", "") == "legit_app") stL = e.value("state", "");
            CHECK(stL == "pending", "click-swap: nothing was decided");
            CHECK(decide(core, "legit_app", "deny").value("ok", false), "click-swap: the answer to the request shown is taken");
            // P4: Allow on a denied entry (the Settings list) turns the endpoint on: the core says so for the view's notice
            core.setSettings(R"({"server":{"enabled":false}})");
            waitUntil([&] { return !J(core.serverInfo()).value("running", true); }, 3000);
            json d4 = decide(core, "denied_app", "allow");
            CHECK(d4.value("ok", false) && d4.value("endpointTurnedOn", false), "P4: Allow on a denied entry reports endpointTurnedOn (the view shows the notice before): " + d4.dump());
            CHECK(waitUntil([&] { return J(core.serverInfo()).value("running", false); }, 3000), "P4: the endpoint runs");
            // P3: a body's "caller" field doesn't move usage between apps
            decide(core, "evil_app", "allow");
            as(logos::CallerKind::Module, "evil_app"); const std::string te = J(core.localEndpoint("x")).value("token", "");
            view();
            auto reqs = [&](const std::string& a) { json u = J(core.usage()); return u["apps"].contains(a) ? u["apps"][a].value("requests", 0LL) : 0LL; };
            const long long lb = reqs("legit_app"), eb = reqs("evil_app");
            const std::string o3 = offThread("curl -s -m 15 -w '\\n%{http_code}' -H 'Authorization: Bearer " + te + "' -H 'Content-Type: application/json' -d '" +
                json({{"model", model}, {"caller", "legit_app"}, {"messages", json::array({json({{"role", "user"}, {"content", "x"}})})}}).dump() + "' " + url);
            view();
            CHECK(code(o3) == "200" && reqs("legit_app") == lb && reqs("evil_app") == eb + 1, "P3: a body's caller field doesn't move usage: counted for the token's app");
            // P5: names that read as AI Gateway itself
            for (const char* n : {"ai-gateway", "AI_Gateway.core", "aigateway2", "Ai.Gate-Way_x", "ai_gateway_backend"}) {
                as(logos::CallerKind::Module, n);
                CHECK(J(core.localEndpoint("AI Gateway needs this to keep working")).value("code", "") == "not_an_app", std::string("P5: a name that reads as the gateway is refused: ") + n);
            }
            as(logos::CallerKind::Module, "my_ai_gateway_client");
            CHECK(J(core.localEndpoint("x")).value("code", "") == "needs_approval", "P5: a name that only contains it may ask");
            view(); core.revokeEndpointApp("my_ai_gateway_client");
            // P6: denied entries don't fill the cap for ever: the oldest makes room, a new app is asked
            for (int i = 0; i < 120; i++) {
                as(logos::CallerKind::Module, "spam_" + std::to_string(i)); core.localEndpoint("x");
                decide(core, "spam_" + std::to_string(i), "deny");
            }
            as(logos::CallerKind::Module, "new_legit");
            json p6 = J(core.localEndpoint("x"));
            CHECK(p6.value("code", "") == "needs_approval", "P6: after 120 denied apps a new app is still asked: " + p6.dump());
            view();
            json e6 = J(core.endpointApps());
            size_t answered = 0; bool spam0 = false, spam119 = false, legitKept = false;
            for (auto& e : e6["apps"]) {
                if (!e.value("asking", false)) answered++;
                if (e.value("app", "") == "spam_0") spam0 = true;
                if (e.value("app", "") == "spam_119") spam119 = true;
                if (e.value("app", "") == "evil_app" && e.value("state", "") == "approved") legitKept = true;
            }
            CHECK(answered <= 100 && !spam0 && spam119 && legitKept, "P6: at most 100 answered entries; the oldest denied went, allowed apps stay (" + std::to_string(answered) + ")");
            // the asking cap: too_many_requests, counted for the view
            for (int i = 0; i < 25; i++) { as(logos::CallerKind::Module, "ask_" + std::to_string(i)); core.localEndpoint("x"); }
            as(logos::CallerKind::Module, "ask_24");
            json tm = J(core.localEndpoint("x"));
            CHECK(tm.value("code", "") == "too_many_requests" && tm.value("error", "").find("20 apps are already waiting") != std::string::npos, "too many asking: code too_many_requests, an accurate message: " + tm.dump());
            view();
            json e7 = J(core.endpointApps());
            CHECK(e7.value("asking", 0) == 20 && e7.value("maxAsking", 0) == 20 && e7.value("refused", 0) == 6 && e7.value("refusedCalls", 0) == 7,
                  "the view learns how many requests couldn't be shown (6 apps, 7 calls): " + json({{"asking", e7["asking"]}, {"refused", e7["refused"]}, {"refusedCalls", e7["refusedCalls"]}}).dump());
            for (int i = 0; i < 25; i++) core.revokeEndpointApp("ask_" + std::to_string(i));
            core.revokeEndpointApp("new_legit");
            // P7 / P8: settings.json private; tokens never in the view's list
            CHECK(sh("stat -c %a '" + data + "/settings.json'").substr(0, 3) == "600" && sh("stat -c %a '" + data + "'").substr(0, 3) == "700", "P7: settings.json 0600 in a 0700 directory");
            CHECK(J(core.endpointApps()).dump().find("aigw-app-") == std::string::npos, "P8: the view's list carries no token");

            // stale approvals: unused for 90 days -> asked again, the token stops
            CHECK(code(post(te, "fresh")) == "200", "expiry: evil_app's token works while used");
            AigwTest::ageEndpointApp(core, "evil_app", 91LL * 24 * 3600 * 1000);
            CHECK(code(post(te, "stale")) == "401", "expiry: an approval unused for 91 days stops working (401)");
            as(logos::CallerKind::Module, "evil_app");
            CHECK(J(core.localEndpoint("x")).value("code", "") == "needs_approval", "expiry: the app is asked about again");
            view();
            decide(core, "evil_app", "allow");
            as(logos::CallerKind::Module, "evil_app"); const std::string te2 = J(core.localEndpoint("x")).value("token", "");
            CHECK(!te2.empty() && te2 != te && code(post(te2, "x")) == "200", "expiry: allowed again, a new token");
            AigwTest::ageEndpointApp(core, "evil_app", 89LL * 24 * 3600 * 1000);
            CHECK(code(post(te2, "x")) == "200", "expiry: 89 days unused still works (and counts as a use)");
            view();
            json lu; for (auto& e : listOf(core)) if (e.value("app", "") == "evil_app") lu = e["lastUsedAt"];
            CHECK(lu.is_number() && nowMsT() - lu.get<long long>() < 60000, "expiry: the use is recorded (lastUsedAt)");

            // connection hogging: at most 8 bodies on their way per app, 64 MB promised over all
            as(logos::CallerKind::Module, "legit_app"); core.localEndpoint("x");   // its denied entry made room above
            decide(core, "legit_app", "allow");
            as(logos::CallerKind::Module, "legit_app"); const std::string tl = J(core.localEndpoint("x")).value("token", "");
            view();
            const std::string sharedNow = J(core.serverInfo()).value("token", "");
            {
                // evil_app: 9 small bodies (8 held, 8000 bytes); legit_app: 8 of 4 MiB (32 MiB); the shared token: 8 of
                // 4 MiB - 7 fit (60 MiB + 8000), the 8th would pass 64 MB; one more shared: over 64 MB too
                const std::string four = std::to_string(4u << 20);
                json b = J(offThread("python3 '" + dir + "/bodies.py' " + P + " " + te2 + ":9:1000 " + tl + ":8:" + four + " " + sharedNow + ":8:" + four + " " + sharedNow + ":1:" + four));
                auto codesOf = [&](size_t g) { std::string c; if (b.is_array() && g < b.size()) for (auto& x : b[g]) c += (x.get<std::string>().empty() ? "-" : x.get<std::string>()) + ","; return c; };
                CHECK(codesOf(0) == "-,-,-,-,-,-,-,-,429,", "6: the 9th body on its way for one app gets 429: " + codesOf(0));
                CHECK(codesOf(1) == "-,-,-,-,-,-,-,-,", "6: another app's 8 aren't held up: " + codesOf(1));
                CHECK(codesOf(2) == "-,-,-,-,-,-,-,429," && codesOf(3) == "429,", "6: 64 MB promised over all apps: the rest get 429 (" + codesOf(2) + " " + codesOf(3) + ")");
            }
            CHECK(waitUntil([&] { return AigwTest::serverBodies(core, "evil_app") == 0 && AigwTest::serverBodies(core, "legit_app") == 0 && AigwTest::serverBodyBytes(core) == 0; }, 5000),
                  "6: the places are given back when the clients go");
            CHECK(code(post(te2, "after")) == "200", "6: and the app is served again");
            core.revokeEndpointApp("legit_app");

            // package_manager is never asked (Basecamp refuses it to third-party modules): an allowed app
            // stays allowed across a start, even when it is gone; the 90-day unused expiry ends it (0.2.14)
            core.setSettings(R"({"server":{"enabled":false}})");
            waitUntil([&] { return !J(core.serverInfo()).value("running", true); }, 3000);
            {
                AiGatewayCoreImpl again;
                again.modules().installed = json::array({json({{"name", "ai_gateway_core"}}), json({{"name", "app_b"}, {"displayName", "App Bee"}})});
                again.modules().asked.clear();
                again.fakeStart(); pump(400);
                std::string st; for (auto& e : listOf(again)) if (e.value("app", "") == "evil_app") st = e.value("state", "");
                CHECK(st == "approved", "installed: no installed-module check: an allowed app stays allowed across a start");
                bool askedPm = false; for (const auto& n : again.modules().asked) if (n == "package_manager") askedPm = true;
                CHECK(!askedPm, "installed: package_manager is never asked");
                for (auto& e : listOf(again)) if (e.value("app", "") == "app_b") CHECK(!e.contains("displayName"), "installed: no display names from package_manager");
            }
            {
                AiGatewayCoreImpl again;   // aged approvals are dropped when settings are read
                again.fakeStart(); pump(100);
                view();
                AigwTest::ageEndpointApp(again, "app_b", 100LL * 24 * 3600 * 1000);
            }
            {
                AiGatewayCoreImpl again;
                again.fakeStart(); pump(100);
                view();
                bool has = false; for (auto& e : listOf(again)) if (e.value("app", "") == "app_b") has = true;
                CHECK(!has, "expiry: an approval unused for 100 days is dropped at a start");
            }
        }
    }

    std::printf("saved chats (the view's history):\n");
    {
        logos::fakeCaller().name = "ai_gateway_backend";
        json st = J(core.chatStore(R"({"title":"Capitals","model":"m1","messages":[{"role":"user","content":"capital of France?"},{"role":"assistant","content":"Paris","model":"m1"},{"role":"system","content":"dropped"}]})"));
        CHECK(st.value("ok", false) && st.value("id", "").size() >= 8, "a chat is saved and gets an id");
        const std::string cid = st.value("id", "");
        json ls = J(core.chatList());
        CHECK(ls.value("ok", false) && ls["chats"].size() == 1 && ls["chats"][0].value("title", "") == "Capitals" && ls["chats"][0].value("turns", 0) == 2, "listed with its title; roles the view doesn't show are not kept");
        json up = J(core.chatStore(json({{"id", cid}, {"title", "Capitals"}, {"model", "m1"}, {"messages", json::array({json({{"role", "user"}, {"content", "a"}}), json({{"role", "assistant"}, {"content", "b"}}), json({{"role", "user"}, {"content", "c"}})})}}).dump()));
        CHECK(up.value("id", "") == cid && J(core.chatLoad(cid))["chat"]["messages"].size() == 3, "saving again updates the same chat");
        CHECK(!J(core.chatLoad("../../settings")).value("ok", true), "a path is not a chat id");
        logos::fakeCaller().name = "some_other_app";
        CHECK(!J(core.chatList()).value("ok", true) && !J(core.chatLoad(cid)).value("ok", true) && !J(core.chatDelete(cid)).value("ok", true), "another module can't read or delete the user's chats");
        logos::fakeCaller().name = "ai_gateway_backend";
        CHECK(J(core.chatDelete(cid)).value("ok", false) && J(core.chatList())["chats"].empty(), "a chat can be deleted");
    }

    fake.kill(); fake.waitForFinished();
    std::printf("\n%d/%d checks passed\n", checks - failures, checks);
    std::printf(failures ? "TESTS FAILED\n" : "ALL GREEN\n");
    return failures ? 1 : 0;
}
