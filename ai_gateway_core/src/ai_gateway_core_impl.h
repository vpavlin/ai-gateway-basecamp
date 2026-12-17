#pragma once
// AiGatewayCoreImpl - the AI Gateway as a Logos core module (universal authoring: the public methods
// below ARE the module's API; the glue is generated from this header). Comments go ABOVE a method,
// never after it on the same line (the parser skips such a method), no default arguments, <= 4 args.
//
// One way in for every Logos app that wants AI (ADR 0001): OpenAI-compatible connectors to local
// runtimes and private / decentralised providers, routing that never goes below the privacy a caller
// asks for, jobs that stream (inference outlives the 20 s IPC timeout, so nothing here blocks), keys
// kept in a private file, per-app usage, and an optional local OpenAI endpoint.
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>
#include "logos_module_context.h"

class QObject;
class QNetworkAccessManager;
class QNetworkReply;
namespace aigw { class LocalServer; }
namespace logos { class LpClient; }

class AiGatewayCoreImpl : public LogosModuleContext {
public:
    AiGatewayCoreImpl();
    ~AiGatewayCoreImpl() override;

    // {name, version, dataDir}
    std::string about();
    // The built-in connector presets (providers, links, onboarding steps, privacy) as a JSON array
    std::string presets();
    // Configured connectors (keys masked to the last 4 characters) as a JSON array. Like every call that changes the gateway (saveConnector, removeConnector, testConnector, refreshModels, setSettings, serverInfo, rotateServerToken), only the AI Gateway app or the user (logosctl) may call it; an app gets {ok:false}
    std::string connectors();
    // Add or update a connector: {id?, preset, name?, baseUrl?, apiKey?, enabled?}. An empty or absent apiKey keeps the stored one, unless the base URL moves to another origin: then the key is forgotten. Returns {ok, id, keyCleared?}
    std::string saveConnector(std::string connectorJson);
    // Remove a connector and forget its key: {ok}
    std::string removeConnector(std::string id);
    // Check a connector (lists its models): {ok, jobId, watchId}; read the result with job(jobId)
    std::string testConnector(std::string id);
    // Change a connector module's settings (the `settings` its entry in connectors() lists: [{key, label, type: text|lines|number|bool, value, help?, placeholder?, min?, max?}]): settingsJson is {key: value}. Returns {ok, jobId, watchId}; job(jobId) then has the module's answer: done with result {settings}, or error. Only for a module connector the user added
    std::string configureConnector(std::string id, std::string settingsJson);
    // Every usable model: [{id: "connector/model", connector, model, name, privacy, privacyRank, verified, jsonSchema, tools, contextTokens}]; the last three are null when unknown
    std::string models();
    // Re-read every enabled connector's model list (async): {ok}
    std::string refreshModels();
    // Start a chat completion. The app is the calling module (the runtime says which; caller only counts when the AI Gateway app acts for an app); requestJson is an OpenAI chat request (response_format and tools pass through) plus optional {connector, minPrivacy, responseFormat}. Returns {ok, jobId, watchId, model, connector, privacy} or {ok:false, error}. Keep jobId to yourself: job(jobId) returns the answer; events only carry watchId
    std::string chat(std::string caller, std::string requestJson);
    // A job: {id, state: running|done|error|cancelled, text, message, model, connector, privacy, usage, error, caller, stats?: {ttftMs, totalMs, tokensPerSec, completionTokens, estimated}}
    std::string job(std::string jobId);
    // Only what is new in a job (for showing an answer as it streams): {ok, state, done, offset, delta, length, error?, model, connector, privacy, usage?, stats?}. Pass back the `length` of the previous answer (UTF-8 bytes; not a JS string length); start with "0"; poll every ~0.2-0.5 s
    std::string jobDelta(std::string jobId, std::string sinceChars);
    // Stop a running job: {ok}
    std::string cancel(std::string jobId);
    // {defaultModel, minPrivacy, pinnedModels: [model id], remoteAcknowledged, instructions: {global, apps: {app: text}}, server: {enabled, port}}; an app gets only {defaultModel, minPrivacy}
    std::string settings();
    // Change settings (partial JSON; instructions are merged, "" removes one); also starts or stops the local endpoint: {ok, settings}
    std::string setSettings(std::string settingsJson);
    // The local OpenAI endpoint: {running, url, token, port, error}
    std::string serverInfo();
    // A new random token for the local endpoint: {ok, token}. Connections open with the old token are closed
    std::string rotateServerToken();
    // An app asks to use AI through the local OpenAI endpoint (for an agent loop that speaks the OpenAI API). The app is the calling module; reason is shown to the user (plain text, 200 characters at most; the first reason is kept while the user hasn't answered). Returns {ok:true, url, token, app} once the user allowed the app (the token is the app's own: requests with it count as the app, like its own chat() calls), else {ok:false, code, error}: needs_approval (the user is asked in AI Gateway; call again later), denied, too_many_requests (20 apps are already waiting for the user; call again later), endpoint_off (the user can turn it on in AI Gateway -> Settings), starting, endpoint_error, anonymous, not_an_app (also a name that reads as AI Gateway itself). An approval unused for 90 days lapses (needs_approval again)
    std::string localEndpoint(std::string reason);
    // Apps that asked for the local endpoint, without their tokens, sorted by name: {ok, apps: [{app, displayName?, state: pending|approved|denied, asking, reason, requestedAt, decidedAt, lastUsedAt, reask?}], next (the oldest request still asking, or null), asking, maxAsking, refused (apps that couldn't ask this run), refusedCalls}. Only the AI Gateway app may call it
    std::string endpointApps();
    // The user's answer to an app's request for the local endpoint, decision "allow" or "deny", requestedAt the request's requestedAt as shown (a decimal string): {ok, endpointTurnedOn} or {ok:false, code: changed (the request is not the one shown), no_such_app, bad_decision, too_many_apps}. Allowing an app turns the endpoint on if it was off. Only the AI Gateway app may call it
    std::string decideEndpointApp(std::string app, std::string decision, std::string requestedAt);
    // Take an app's access away: its token stops working at once and its open connections are closed; it asks again with localEndpoint. {ok}. Only the AI Gateway app may call it
    std::string revokeEndpointApp(std::string app);
    // A new token for an app: an app may rotate only its own (app is ignored) and gets {ok, token}; the AI Gateway app may rotate any app's and gets {ok}. The old token stops working at once
    std::string rotateAppToken(std::string app);
    // Per-app, per-connector and per-model usage (an app gets only {apps: {itself: ...}}): {apps: {...}, connectors: {...}, models: {id: {runs, ttftSumMs, lastTtftMs, tpsRuns, tpsSumX10, lastTps}}}
    std::string usage();
    // Open a conversation the gateway keeps (ADR 0002). It belongs to the calling module (caller only counts from the AI Gateway app, which opens sessions for an app after an ai.session intent); sessionJson is {title, model?, minPrivacy?, system?, document?}. Returns {ok, sessionId, model, privacy}. The AI Gateway view calls this after the user allows an ai.session intent
    std::string openSession(std::string caller, std::string sessionJson);
    // One turn in a session: {message? | messages?, document?, context? (this call only, never kept), responseFormat?, tools?, toolChoice?, historyChars?, resetHistory?, temperature?, maxTokens?}. Only what is new is sent; the gateway adds the history. Returns {ok, jobId, watchId, model, privacy} like chat()
    std::string sessionChat(std::string sessionId, std::string turnJson);
    // Open sessions, without their ids: [{handle, caller, title, model, minPrivacy, turns, documentChars, sentChars, createdAt, lastUsedAt, busy}]: all of them for the AI Gateway app, an app's own for an app. A handle can only close a session, and only from the AI Gateway app
    std::string sessions();
    // End a session (stops a running answer, forgets its history): an app by the full id of its own session, the AI Gateway app also by handle: {ok}
    std::string closeSession(std::string sessionId);

    // Saved chats of the AI Gateway view (only its own backend may call these): {ok, chats: [{id, title, model, turns, updatedAt}]}, newest first
    std::string chatList();
    // One saved chat: {ok, chat: {id, title, model, messages: [{role, content, model?, privacy?}], createdAt, updatedAt}}
    std::string chatLoad(std::string chatId);
    // Save a chat; a new one when chatJson has no id: {id?, title, model, messages}. Returns {ok, id}
    std::string chatStore(std::string chatJson);
    // Delete a saved chat: {ok}
    std::string chatDelete(std::string chatId);

protected:
    void onContextReady() override;

logos_events:
    // A job changed: {id: watchId, state}. Every module can see events, so they carry no content: read it with job(jobId)
    void jobUpdate(const std::string& watchId, const std::string& updateJson);
    // The model list changed
    void modelsChanged(const std::string& modelsJson);

private:
    // ── internals (private: only the public methods above are the module's API) ──
    friend class aigw::LocalServer;
    struct Job;
    struct Session;
    friend struct AigwTest;   // the tests' window on internals (defined only in test builds)
    using json = nlohmann::json;
    using Sink = std::function<void(const json& update)>;
    // used by the local endpoint: start a job from an already-parsed request, with a sink for its updates
    json startChat(const std::string& caller, const json& req, Sink sink);
    json modelsJson();
    // the app a local-endpoint token belongs to: "local endpoint" for the user's shared token, an
    // approved app's name for its own token, "" for anything else (constant time over every token)
    std::string serverTokenApp(const std::string& bearer);
    // close every local-endpoint connection that authenticated as this app (on the module thread)
    void dropEndpointApp(const std::string& app);
    // m_mtx held: drop approvals unused for 90 days (their tokens stop, connections close)
    void expireEndpointApps();
    void cancelJob(const std::string& id);
    void setupDataDir();
    void load();
    void saveConnectors();
    void saveSettings();
    void saveUsage();
    void ensureNet();
    void post(std::function<void()> fn);
    json presetFor(const std::string& presetId) const;
    json connectorById(const std::string& id) const;
    std::string tierFor(const json& connector, const json& modelEntry) const;
    std::string connectorCap(const json& connector) const;
    void fetchModels(const std::string& connectorId, const std::string& jobId);
    void fetchOllamaTags(const std::string& connectorId);
    bool mayUseSession(Session& se, const std::string& me, bool bind);
    bool remoteModel(const std::string& connectorId, const std::string& model) const;
    // refreshModels without the caller check: the gateway's own start-up and timers have no caller
    void refreshAll();
    void runChat(std::shared_ptr<Job> j, json body);
    void onChunk(std::shared_ptr<Job> j, const std::string& data);
    void finishJob(std::shared_ptr<Job> j, const std::string& state, const std::string& error);
    static json cleanSettings(const json& in);
    void notify(std::shared_ptr<Job> j, json update);
    void applyServer();
    std::string newId(const char* prefix);
    void expireSessions();
    void trimJobs();   // m_mtx held: finished jobs within count/memory bounds (S4)
    // connector modules (ai-connector/1): optional dependencies probed at start and every 30 s
    void probeModules(bool force = true);   // false: the background timer, which leaves ready ones alone for 30 s
    void probeModule(const std::string& name, const std::string& jobId);
    void moduleCall(const std::string& name, const std::string& method, const std::string& arg, std::function<void(const json&)> cb);
    void runModuleChat(std::shared_ptr<Job> j, json body);
    void pollModuleJob(std::shared_ptr<Job> j);
    bool isModuleConnector(const std::string& id) const;
    bool knownModule(const std::string& name) const;
    bool userAddedModule(const std::string& name) const;
    std::vector<std::string> wantedModules() const;
    json presetForModule(const std::string& name) const;

    std::recursive_mutex m_mtx;
    std::string m_dataDir;
    json m_presets = json::array();
    json m_connectors = json::array();   // [{id, preset, name, baseUrl, apiKey, enabled}]
    json m_settings = json::object();
    json m_usage = json::object();
    std::map<std::string, json> m_models;   // connectorId -> [{...}]
    std::map<std::string, std::string> m_modelErrors;
    std::map<std::string, std::shared_ptr<Job>> m_jobs;
    std::map<std::string, std::shared_ptr<Session>> m_sessions;
    json m_moduleConnectors = json::object();
    std::map<std::string, bool> m_probing;
    std::map<std::string, long long> m_lastProbe;
    QObject* m_anchor = nullptr;            // lives on the module's thread: network work is posted to it
    QNetworkAccessManager* m_net = nullptr;
    aigw::LocalServer* m_server = nullptr;
    std::string m_serverError;
    std::map<std::string, long long> m_endpointLastUsed;   // app -> last request on the local endpoint (saved hourly as lastUsedAt)
    std::set<std::string> m_endpointRefused;   // apps refused this run because too many were asking (bounded)
    long long m_endpointRefusedCount = 0;      // localEndpoint calls refused for that, this run
    std::string m_dataError;   // why there is no data directory (nothing is read or saved then)
    // connector modules' clients, one per module; members (not statics) so they go with this object (AG-R3-8)
    std::map<std::string, std::unique_ptr<logos::LpClient>> m_clients;
    // models a local runtime says run elsewhere (Ollama /api/tags remote_host): connectorId -> model ids
    std::map<std::string, std::vector<std::string>> m_remoteModels;
    std::map<std::string, std::string> m_tagsOk;   // ollama connectors whose /api/tags answered: id -> the address asked (AG-R4-L2)
    long m_seq = 0;
};
