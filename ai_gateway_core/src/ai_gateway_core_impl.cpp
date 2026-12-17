// AiGatewayCoreImpl - see ai_gateway_core_impl.h and docs/adr/0001-architecture.md.
//
// Threading: the module's methods may be called on the IPC thread. Everything that touches Qt
// network objects is posted to m_anchor, a QObject created on the module's own thread in
// onContextReady(), and runs there; shared state is under m_mtx. Methods answer at once: a chat is
// a job whose updates arrive as jobUpdate events (and from job()), never a blocking call.
#include "ai_gateway_core_impl.h"
#include "aigw_presets.hpp"
#include <set>
#include <algorithm>
#include "aigw_server.hpp"
#include "logos_lp_client.h"   // connector modules, called by name
#include "logos_caller.h"      // saved chats answer only the view
#include <QDir>
#include <QFileInfo>
#include <QFile>

#include <QCoreApplication>
#include <QMetaObject>
#include <QHostAddress>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QObject>
#include <QPointer>
#include <QThread>
#include <QTimer>
#include <QRandomGenerator>
#include <QUrl>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <random>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

using json = nlohmann::json;

namespace {
const char* kVersion = "0.2.14";

long long nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}
// the OS CSPRNG (QRandomGenerator::system: getrandom / arc4random); ids, session capabilities, tokens
std::string randomHex(int bytes) {
    std::string out; char buf[3];
    for (int i = 0; i < bytes; i++) { std::snprintf(buf, sizeof buf, "%02x", (unsigned)(QRandomGenerator::system()->generate() & 0xff)); out += buf; }
    return out;
}
// The data directory holds API keys: it must be ours alone. A directory that exists already is used only
// when it is a real directory owned by this user; it is then made 0700 (AG-R2-8: a 0777 directory
// another local user made must not become the key store).
bool dirWritable(const std::string& d) {
    if (d.empty()) return false;
    for (size_t i = 1; i <= d.size(); i++) if (i == d.size() || d[i] == '/') ::mkdir(d.substr(0, i).c_str(), 0700);
    struct stat st{};
    if (::lstat(d.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::getuid()) return false;
    if ((st.st_mode & 0077) != 0 && ::chmod(d.c_str(), 0700) != 0) return false;
    return ::access(d.c_str(), W_OK) == 0;
}
json readJsonFile(const std::string& path, json fallback) {
    std::ifstream f(path);
    if (!f) return fallback;
    try { std::stringstream ss; ss << f.rdbuf(); json j = json::parse(ss.str()); return j; } catch (...) { return fallback; }
}
// written to a temp file, then renamed; private (0600): it holds API keys
// the temp file is created 0600 from the start (never readable under a lax umask), then renamed
void writePrivateFile(const std::string& path, const std::string& text) {
    const std::string tmp = path + ".tmp";
    ::unlink(tmp.c_str());
    const int fd = ::open(tmp.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_TRUNC, 0600);
    if (fd < 0) return;
    size_t off = 0;
    while (off < text.size()) { const ssize_t n = ::write(fd, text.data() + off, text.size() - off); if (n <= 0) break; off += (size_t)n; }
    ::fsync(fd);
    ::close(fd);
    if (off == text.size()) std::rename(tmp.c_str(), path.c_str()); else ::unlink(tmp.c_str());
}
const std::vector<std::string> kTiers = {"standard", "no-retention", "tee", "tee-e2ee", "local"};
int tierRank(const std::string& t) {
    for (size_t i = 0; i < kTiers.size(); i++) if (kTiers[i] == t) return (int)i;
    return -1;
}
std::string jstr(const json& o, const char* k, const std::string& def = "") {
    return o.is_object() && o.contains(k) && o[k].is_string() ? o[k].get<std::string>() : def;
}
long long jll(const json& o, const char* k) {
    return o.is_object() && o.contains(k) && o[k].is_number_integer() ? o[k].get<long long>() : 0LL;
}
// a dotted path into a JSON object ("model_spec.privacy")
json dig(const json& o, const std::string& path) {
    const json* cur = &o;
    size_t start = 0;
    while (start <= path.size()) {
        const size_t dot = path.find('.', start);
        const std::string k = path.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
        if (!cur->is_object() || !cur->contains(k)) return json();
        cur = &(*cur)[k];
        if (dot == std::string::npos) break;
        start = dot + 1;
    }
    return *cur;
}
bool startsWith(const std::string& s, const std::string& p) { return s.size() >= p.size() && s.compare(0, p.size(), p) == 0; }
std::string trimSlash(std::string s) { while (!s.empty() && s.back() == '/') s.pop_back(); return s; }
// only the last 4 characters, and only for keys long enough that 4 reveal little
std::string maskKey(const std::string& k) {
    if (k.empty()) return "";
    if (k.size() < 20) return "••••";
    return "••••" + k.substr(k.size() - 4);
}
std::string lowerStr(std::string v) { for (auto& ch : v) ch = (char)std::tolower((unsigned char)ch); return v; }
// a provider's token count: an integer in a sane range, anything else counts as 0 (AIGW-4)
long long safeCount(const json& o, const char* k) {
    if (!o.is_object() || !o.contains(k)) return 0;
    const json& v = o[k];
    if (v.is_number_unsigned()) return (long long)std::min<unsigned long long>(v.get<unsigned long long>(), 1000000000ULL);
    if (v.is_number_integer()) { const long long n = v.get<long long>(); return n < 0 ? 0 : std::min<long long>(n, 1000000000LL); }
    return 0;
}
json cleanUsage(const json& u) {
    if (!u.is_object()) return json();
    return json({{"prompt_tokens", safeCount(u, "prompt_tokens")}, {"completion_tokens", safeCount(u, "completion_tokens")}, {"total_tokens", safeCount(u, "total_tokens")}});
}
// is the URL's host this computer? (the "local" tier is only true there)
bool isLoopbackUrl(const std::string& url) {
    const QUrl u(QString::fromStdString(url));
    const std::string h = lowerStr(u.host().toStdString());
    // a name is never this computer except exactly "localhost": 127.evil.example is somebody's DNS (PA-1)
    if (h == "localhost") return true;
    QHostAddress a;
    if (!a.setAddress(QString::fromStdString(h))) return false;
    return a.isLoopback();
}
// scheme://host:port, lowercased: an API key is bound to the origin it was saved for (AIGW-1)
std::string originOf(const std::string& url) {
    const QUrl u(QString::fromStdString(url));
    return lowerStr(u.scheme().toStdString()) + "://" + lowerStr(u.host().toStdString()) + ":" + std::to_string(u.port(u.scheme() == "https" ? 443 : 80));
}
// what a model can do, where the provider says so; null = unknown (ask the provider and see)
json boolOrNull(const json& v) { return v.is_boolean() ? v : json(); }
json capsFor(const json& p, const json& m) {
    json caps = {{"jsonSchema", nullptr}, {"tools", nullptr}, {"contextTokens", nullptr}};
    if (p.contains("capabilities") && p["capabilities"].is_object())
        for (const char* k : {"jsonSchema", "tools"}) if (p["capabilities"].contains(k) && p["capabilities"][k].is_boolean()) caps[k] = p["capabilities"][k];
    if (p.contains("capabilityPaths") && p["capabilityPaths"].is_object()) {
        const json& cp = p["capabilityPaths"];
        for (const char* k : {"jsonSchema", "tools"}) if (cp.contains(k) && cp[k].is_string()) { const json v = boolOrNull(dig(m, cp[k].get<std::string>())); if (!v.is_null()) caps[k] = v; }
        if (cp.contains("contextTokens") && cp["contextTokens"].is_string()) { const json v = dig(m, cp["contextTokens"].get<std::string>()); if (v.is_number_integer() && v.get<long long>() > 0) caps["contextTokens"] = v; }
    }
    if (caps["contextTokens"].is_null())
        for (const char* path : {"context_length", "max_context_length", "context_window", "meta.n_ctx_train"}) {
            const json v = dig(m, path);
            if (v.is_number_integer() && v.get<long long>() > 0 && v.get<long long>() < 100000000) { caps["contextTokens"] = v; break; }
        }
    return caps;
}
// an OpenAI response_format the gateway passes on: {type: json_schema|json_object|text, ...}
bool validResponseFormat(const json& f) {
    if (!f.is_object() || !f.contains("type") || !f["type"].is_string()) return false;
    const std::string t = f["type"];
    if (t == "json_schema") return f.contains("json_schema") && f["json_schema"].is_object();
    return t == "json_object" || t == "text";
}
bool isEnabled(const json& c) { return !(c.is_object() && c.contains("enabled") && c["enabled"].is_boolean() && !c["enabled"].get<bool>()); }
// limits on what a provider may send back (AIGW-7)
constexpr qint64 kMaxModelsBody = 8LL << 20;      // a /models answer
constexpr size_t kMaxModels = 5000;
constexpr size_t kMaxModelIdLen = 256;
constexpr qint64 kMaxAnswerBody = 16LL << 20;     // a chat answer on the wire
constexpr size_t kMaxAnswerText = 8u << 20;       // the assembled answer
constexpr size_t kMaxSseLine = 1u << 20;          // one SSE line
constexpr int kMaxJobMs = 15 * 60 * 1000;         // a whole answer
// the same limit, lowered by the tests only (a module answer that never ends)
int maxJobMs() {
#ifdef AIGW_TESTING
    if (const char* v = std::getenv("AIGW_TEST_MAX_JOB_MS")) return std::atoi(v);
#endif
    return kMaxJobMs;
}
constexpr size_t kMaxRequestBytes = 4u << 20;     // what an app may send in one chat (AIGW-13)
constexpr size_t kMaxTurnBytes = 1u << 20;        // one session turn
constexpr size_t kMaxInstructionChars = 8000;     // the user's own instructions, each
constexpr int kModuleProbeMs = 30000;      // a ready connector module
constexpr int kModuleWaitProbeMs = 5000;   // one that isn't ready yet (waiting for the wallet, starting up)
// Connector modules (ai-connector/1) are called by name at run time, not built in: a module the user
// adds from a preset ("module" field, e.g. Routstr), plus these, shown only when installed.
const char* const kAutoModules[] = {"private_ai_core"};
constexpr int kModuleCallMs = 20000;
// a connector module is third-party code: a field of the wrong type is false, never an exception (PA-9)
bool jtrue(const nlohmann::json& o, const char* k) { return o.is_object() && o.contains(k) && o[k].is_boolean() && o[k].get<bool>(); }
// Who is calling, from the runtime (never from an argument): the user's own AI Gateway view (its
// backend module) or the user at the command line (logosctl) may change the gateway; every other
// module is an app that may only ask for AI, for itself.
// The runtime names the calling MODULE; nothing ties that name to a package, so this keeps out apps that
// don't impersonate AI Gateway, not a hostile package (AG-R2-2, ADR 0003 "Accepted, documented limits").
// The view calls only through its backend module ("ai_gateway_backend", a name Basecamp reserves for
// the ai_gateway view's backend); nothing calls as "ai_gateway" itself, and any package could ship a
// module of that name, so it gets nothing (AG-R3-6).
bool viewCaller() {
    const auto& c = logos::currentCaller();
    return c.isModule("ai_gateway_backend") || c.isOperator();
}
std::string denied() { return nlohmann::json({{"ok", false}, {"error", "not allowed: only the AI Gateway app can do this"}}).dump(); }
// The app a request counts for. The view may name the app it acts for (an intent it showed the user);
// anyone else is the module the runtime says it is, whatever it passed.
std::string appName(const std::string& claimed) {
    const auto& c = logos::currentCaller();
    if (viewCaller()) return claimed.empty() ? std::string("ai_gateway") : claimed.substr(0, 64);
    if (c.isModule()) return c.name.substr(0, 64);
    if (c.isDerived()) return c.parent.substr(0, 64);
    // names no module can have (AG-R4-L4): a module called "basecamp" or "unknown" must not share them
    if (c.isHost()) return "<host>";
    return "<unknown>";
}
// A caller the runtime can't name: the host (a QML view calling the core directly; the host carries no
// name) or an unknown caller. Every such app would share one identity, so it gets no sessions, no
// usage of "its own" and a small cap of its own (AG-R3-3). Apps call from a core or backend module.
bool anonymousCaller() {
    if (viewCaller()) return false;
    const auto& c = logos::currentCaller();
    return !c.isModule() && !c.isDerived();
}
std::string anonymousError() {
    return nlohmann::json({{"ok", false}, {"error", "AI Gateway can't tell which app is calling: call it from your app's core or backend module, not from QML"}, {"code", "anonymous"}}).dump();
}
bool anonymousName(const std::string& n) { return n == "<host>" || n == "<unknown>"; }
// The local endpoint for apps (ADR 0005): what the user's shared token counts as, and the bounds
const char* const kSharedTokenApp = "local endpoint";
constexpr size_t kMaxEndpointRemembered = 100; // apps the user answered (allowed or denied), and re-asked ones
constexpr size_t kMaxEndpointPending = 20;    // asking the user at once (counted apart: answers never fill it)
constexpr size_t kMinAppTokenChars = 32;
constexpr size_t kMaxReasonChars = 200;
constexpr long long kEndpointExpiryMs = 90LL * 24 * 3600 * 1000;   // an allowed app unused this long asks again
constexpr long long kLastUsedSaveMs = 3600LL * 1000;               // lastUsedAt is saved at most hourly per app
constexpr size_t kMaxRefusedTracked = 1000;
// lowercased, without - _ . and spaces: "AI_Gateway.core" and "ai-gateway" read as the gateway itself
bool looksLikeGateway(const std::string& n) {
    std::string k;
    for (unsigned char ch : n) if (ch != '-' && ch != '_' && ch != '.' && ch != ' ') k += (char)std::tolower(ch);
    return k.rfind("aigateway", 0) == 0;
}
// a module name that may hold an endpoint token: plain module-name characters, nothing that reads as the
// gateway's own (the user would be allowing "AI Gateway" itself)
bool endpointAppNameOk(const std::string& n) {
    if (n.empty() || n.size() > 64 || looksLikeGateway(n)) return false;
    for (unsigned char ch : n) if (!(std::isalnum(ch) || ch == '_' || ch == '-' || ch == '.')) return false;
    return true;
}
// a pending entry the app asked for (requestedAt set); one put back to pending by the gateway (the app
// wasn't installed at a start) waits for the app to ask again before the user is asked
bool askingNow(const nlohmann::json& e) { return jstr(e, "state") == "pending" && jll(e, "requestedAt") > 0; }
// Constant-time equality: every byte of the expected token is looked at, whatever the other one is
bool sameToken(const std::string& want, const std::string& got) {
    if (want.empty()) return false;
    unsigned char diff = want.size() == got.size() ? 0 : 1;
    for (size_t i = 0; i < want.size(); i++) diff |= (unsigned char)(want[i] ^ (i < got.size() ? got[i] : 0));
    return diff == 0;
}
// What an app says it wants the endpoint for, as the user will read it: valid UTF-8 only, no control
// characters, no bidi overrides or invisible characters (they can make a reason read as something
// else), whitespace collapsed, kMaxReasonChars characters at most
std::string cleanReason(const std::string& in) {
    std::string out; size_t chars = 0; bool space = false;
    for (size_t i = 0; i < in.size() && chars < kMaxReasonChars;) {
        const unsigned char b = (unsigned char)in[i];
        size_t len = b < 0x80 ? 1 : (b >> 5) == 0x6 ? 2 : (b >> 4) == 0xE ? 3 : (b >> 3) == 0x1E ? 4 : 0;
        if (len == 0 || i + len > in.size()) { i++; continue; }
        uint32_t cp = len == 1 ? b : len == 2 ? (b & 0x1F) : len == 3 ? (b & 0x0F) : (b & 0x07);
        bool ok = true;
        for (size_t k = 1; k < len; k++) {
            const unsigned char c = (unsigned char)in[i + k];
            if ((c & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (c & 0x3F);
        }
        if (!ok) { i++; continue; }
        const std::string raw = in.substr(i, len);
        i += len;
        // overlong forms, surrogates, beyond Unicode
        if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000) || (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) continue;
        const bool ws = cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == 0xA0 || cp == 0x2028 || cp == 0x2029;
        if (ws) { space = !out.empty(); continue; }
        const bool hidden = cp < 0x20 || (cp >= 0x7F && cp <= 0x9F) || cp == 0x061C || cp == 0x180E || (cp >= 0x200B && cp <= 0x200F) ||
                            (cp >= 0x202A && cp <= 0x202E) || (cp >= 0x2060 && cp <= 0x206F) || cp == 0xFEFF || (cp >= 0xFFF9 && cp <= 0xFFFB) ||
                            (cp >= 0xE0000 && cp <= 0xE007F);
        if (hidden) continue;
        if (space) { out += ' '; chars++; space = false; if (chars >= kMaxReasonChars) break; }
        out += raw; chars++;
    }
    return out;
}
// Where a session's history may start so that it fits: whole messages, oldest first. A cut is made only
// before a message that isn't a tool result (a user turn or an answer), so an answer that called tools
// keeps the results that follow it; and the newest exchange (from the last such message on) always stays:
// an agent loop (one user turn, then rounds of tool calls) keeps its latest call for the results the app
// sends next. Used both for what is kept and for what is sent (0.2.8 diff review).
size_t historyStart(const nlohmann::json& h, size_t budget, size_t maxMsgs, bool preferUser) {
    if (h.empty()) return 0;
    size_t last = h.size();
    for (size_t i = h.size(); i-- > 0;) if (jstr(h[i], "role") != "tool") { last = i; break; }
    if (last == h.size()) return h.size();   // nothing but tool results: none can be sent on their own
    size_t total = 0;
    for (size_t i = last; i < h.size(); i++) total += h[i].dump().size();
    // `best`: the oldest cut that fits (the minimal cut: 0 when everything fits, unless the history starts
    // with orphaned tool results). What is KEPT always uses it, so nothing is dropped that still fits
    // (0.2.10 review #1).
    size_t best = last;
    size_t bestUser = jstr(h[last], "role") == "user" ? last : h.size();
    for (size_t i = last; i-- > 0;) {
        total += h[i].dump().size();
        if (total > budget || h.size() - i > maxMsgs) break;
        const std::string r = jstr(h[i], "role");
        if (r != "tool") best = i;
        if (r == "user") bestUser = i;
    }
    if (!preferUser || bestUser >= h.size() || bestUser == best) return best;
    // What is SENT starts at a user turn when one fits (strict chat templates want user first), but only
    // when that drops no tool exchange: an agent loop keeps its tool context (0.2.9 review #4, 0.2.10 #1).
    for (size_t i = best; i < bestUser; i++) if (jstr(h[i], "role") == "tool") return best;
    return bestUser;
}
// a model's price from a connector module: a number, a short string, or a small object of numbers under
// known keys (routstr_core sends {in,out,per,request}; private_ai_core passes the node's {in,out}) (0.2.9 review #2)
bool priceOk(const nlohmann::json& p) {
    if (p.is_number()) return true;
    if (p.is_string()) return p.get<std::string>().size() <= 32;
    if (!p.is_object() || p.empty() || p.size() > 8) return false;
    static const char* known[] = {"in", "out", "per", "request", "input", "output", "prompt", "completion"};
    for (auto it = p.begin(); it != p.end(); ++it) {
        bool ok = false;
        for (const char* k : known) if (it.key() == k) ok = true;
        if (!ok || !(it.value().is_number() || it.value().is_null())) return false;
    }
    return true;
}
// an API key may go into a header: no control characters (CR/LF would add headers) (S8)
// spaces, tabs and line breaks around a pasted or hand-edited key are dropped
std::string trimKey(std::string k) {
    auto ws = [](char ch) { return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r'; };
    while (!k.empty() && ws(k.back())) k.pop_back();
    size_t b = 0; while (b < k.size() && ws(k[b])) b++;
    return k.substr(b);
}
bool keyOk(const std::string& k) {
    for (unsigned char ch : k) if (ch < 0x20 || ch == 0x7f) return false;
    return true;
}
// a string from a connector module, cut to at most n bytes on a UTF-8 character boundary (S7)
std::string capText(std::string t, size_t n) {
    if (t.size() <= n) return t;
    size_t k = n;
    while (k > 0 && (static_cast<unsigned char>(t[k]) & 0xC0) == 0x80) k--;
    t.resize(k);
    return t;
}
// what a provider's error may tell an app: never the connector's key, and not a novel (AG-R3-10)
std::string cleanError(std::string msg, const std::string& key) {
    if (key.size() >= 4) for (size_t at; (at = msg.find(key)) != std::string::npos;) msg.replace(at, key.size(), "••••");
    for (auto& ch : msg) if ((unsigned char)ch < 0x20 && ch != '\n') ch = ' ';
    if (msg.size() > 300) { msg.resize(300); while (!msg.empty() && (static_cast<unsigned char>(msg.back()) & 0xC0) == 0x80) msg.pop_back(); if (!msg.empty() && (static_cast<unsigned char>(msg.back()) & 0x80)) msg.pop_back(); msg += "…"; }
    return msg;
}
// Ollama serves its cloud models through the same localhost API ("gpt-oss:120b-cloud", "glm-4.6:cloud"):
// they run on Ollama's servers, so they are never "on this device" (AG-R3-2)
bool cloudModelId(const std::string& id) {
    std::string l; for (char ch : id) l += (char)std::tolower((unsigned char)ch);
    auto ends = [&](const char* suf) { const size_t n = std::strlen(suf); return l.size() >= n && l.compare(l.size() - n, n, suf) == 0; };
    return ends("-cloud") || ends(":cloud");
}
// A preset's privacy holds only at the preset's own address; repointed, it's an unknown server
bool atPresetOrigin(const std::string& presetUrl, const std::string& url) {
    if (presetUrl.empty()) return false;
    const std::string o = originOf(url);
    if (o == originOf(presetUrl)) return true;
#ifdef AIGW_TESTING
    if (o == "http://127.0.0.1:18765") return true;   // the test's fake provider stands in for every preset
#endif
    return false;
}
}  // namespace

struct AiGatewayCoreImpl::Job {
    std::string id, caller, kind, connector, model, upstreamModel, privacy, state = "running", text, error;
    std::string modelName, connectorName;   // for display, as the models list shows them (0.2.14)
    // where the answer is asked, fixed when the job is routed: an edit of the connector meanwhile can't
    // send a request routed for one tier to another host (AG-R3-11)
    std::string baseUrl, apiKey;
    bool viaModule = false;
    json message = json();   // the assistant message (non-streamed: tool calls)
    json usage = json();
    bool usageAsked = false;
    bool sawEnd = false;       // [DONE] or a finish_reason: the stream really ended (AIGW-12)
    bool overLimit = false;    // aborted for a size or time limit
    bool userCancelled = false; // cancel() was called (a Qt transfer timeout aborts the same way)
    std::string limitError;
    std::string watch;         // the public id in jobUpdate events; the job id itself stays with the caller (AIGW-3)   // stream_options.include_usage was added (dropped once if the provider refuses it)
    json result = json();    // test jobs: the connector's model list
    bool stream = true;
    std::string sseBuf;
    QNetworkReply* reply = nullptr;
    Sink sink;
    std::string pendingDelta;
    long long lastEmitMs = 0;
    long long startedMs = 0, finishedMs = 0;
    long long firstTokenMs = 0;   // the first piece of the answer arrived (time to first token)
    json stats = json();          // {ttftMs, totalMs, tokensPerSec, completionTokens, estimated} when done
    std::string moduleJob;   // a connector module's own job id (module connectors)
    std::string sessionId;   // a session turn: on success the turn and the answer join the session's history
    json turn = json();
    std::string finishReason;   // the provider's own (stop, length, tool_calls, ...), passed on as is (AG-R4-M2)
    size_t keptBytes = 0;       // what a finished job holds in memory (counted once, at the first trim after it ends)
};
namespace {
// What an app shows next to an answer (0.2.14, optional in ai-session/1): the model's and the connector's
// display names, and for a market such as Routstr the node that answered, once known.
template <class J> void addDisplay(nlohmann::json& o, const J& j) {
    o["modelName"] = j.modelName.empty() ? j.model : j.modelName;
    o["connectorName"] = j.connectorName.empty() ? j.connector : j.connectorName;
    if (j.result.is_object() && j.result.contains("node") && j.result["node"].is_string() && !j.result["node"].template get<std::string>().empty())
        o["node"] = j.result["node"];
}
}  // namespace
// A conversation the gateway keeps (ADR 0002): the app sends only what is new each turn.
// In memory only: a restart ends every session (the app opens a new one).
struct AiGatewayCoreImpl::Session {
    std::string id, caller, title, model, minPrivacy, system, document, jobId;
    json history = json::array();   // [{role, content}] user turns + answers, oldest first
    long long createdMs = 0, lastUsedMs = 0;
    size_t maxHistoryChars = 400000; // the app may lower it (historyChars in a turn)
    long long sentChars = 0;        // what this session has sent to models, in characters (shown to the user)
    // who may use it (AG-R4-L1): the owner and "<owner>_backend" (a name Basecamp reserves for that
    // app). A session the AI Gateway view opened for an intent's requester is named after the requester's
    // VIEW, and its turns come from that app's core, whose name Basecamp doesn't tie to the app: the
    // first named module that uses it is bound to it. Only the requester gets the 128-bit id (the
    // intent's result goes to the requester alone), so the first user is the requester's own module.
    bool forIntent = false;
    std::string bound;
};
namespace {
constexpr size_t kSessionMaxMessages = 200;
constexpr size_t kSessionMaxChars = 400000;   // history kept for the model; the oldest turns go first
constexpr long long kSessionIdleMs = 12LL * 3600 * 1000;
constexpr size_t kMaxSessions = 50;          // open sessions, all apps together
constexpr size_t kMaxSessionsPerApp = 5;     // one app's open sessions (the view is exempt)
constexpr size_t kMaxRunningJobs = 16;       // answers being worked on, all apps together
constexpr size_t kMaxRunningPerApp = 4;      // one app's (the view is exempt)
constexpr size_t kMaxRunningAnonymous = 2;   // all apps the runtime can't name, together
// finished jobs are kept so the caller can read the answer (job()/jobDelta()), for an hour at most,
// and within these bounds, oldest first (S4): an app finishing chats one after another can't pile
// up answers of up to 8 MB each
constexpr size_t kMaxFinishedJobs = 200;
constexpr size_t kMaxFinishedPerApp = 50;
constexpr size_t kMaxFinishedBytes = 64u << 20;
constexpr long long kFinishedKeepMs = 3600000;
constexpr size_t kMaxFinishedBytesPerApp = 16u << 20;   // one app can't fill the global budget (0.2.9 review #3)
constexpr long long kFinishedMinKeepMs = 60000;         // an app's newest answer stays this long for it to read
}
// may `me` (a named module) use this session? The owner and "<owner>_backend" always; for a session the
// view opened for an intent, also the one module bound to it, binding the first that uses it (AG-R4-L1).
bool AiGatewayCoreImpl::mayUseSession(Session& se, const std::string& me, bool bind) {
    if (se.caller.empty() || me.empty() || anonymousName(me)) return false;
    if (me == se.caller || me == se.caller + "_backend") return true;
    if (!se.forIntent) return false;
    if (!se.bound.empty()) return me == se.bound;
    if (!bind) return false;
    se.bound = me;
    return true;
}

AiGatewayCoreImpl::AiGatewayCoreImpl() {
    try { m_presets = json::parse(aigw::kPresets); } catch (...) { m_presets = json::array(); }
}
AiGatewayCoreImpl::~AiGatewayCoreImpl() {
    m_clients.clear();   // no connector module's answer may reach this object once it is gone (AG-R3-8)
    aigw::LocalServer* srv = nullptr;
    { std::lock_guard<std::recursive_mutex> lk(m_mtx); srv = m_server; m_server = nullptr; }   // S3: swap under the lock,
    delete srv;                                                                                  // tear down outside it
    delete m_net; m_net = nullptr;
    delete m_anchor; m_anchor = nullptr;
}

// ── setup ────────────────────────────────────────────────────────────────────────
// A directory that fails the checks is never used: not read (another user could have planted its
// files) and not written (AG-R3-7). The gateway then runs on defaults and saves nothing.
void AiGatewayCoreImpl::setupDataDir() {
    m_dataDir.clear(); m_dataError.clear();
    if (const char* ov = std::getenv("AIGW_CORE_DATA")) {
        if (dirWritable(ov)) m_dataDir = ov;
        else m_dataError = std::string(ov) + " is not a private directory of this user";
    } else {
        const std::string inst = instancePersistencePath();
        const char* home = std::getenv("HOME");
        const std::string homeDir = home && *home ? std::string(home) + "/.ai-gateway" : std::string();
        const std::string tmpDir = "/tmp/.ai-gateway-" + std::to_string(::getuid());   // no usable home: this user's own, by uid
        for (const std::string& d : {inst, homeDir, tmpDir}) if (!d.empty() && dirWritable(d)) { m_dataDir = d; break; }
        if (m_dataDir.empty()) m_dataError = "no private data directory (" + tmpDir + " is not this user's)";
    }
    if (!m_dataError.empty()) fprintf(stderr, "AIGW: %s; nothing is read or saved\n", m_dataError.c_str());
}
void AiGatewayCoreImpl::load() {
    // every field is checked: a damaged or edited file must not crash the core or weaken the floor (AIGW-14)
    const json rawConn = m_dataDir.empty() ? json::array() : readJsonFile(m_dataDir + "/connectors.json", json::array());
    m_connectors = json::array();
    if (rawConn.is_array()) for (const auto& c : rawConn) {
        if (!c.is_object()) continue;
        const std::string id = jstr(c, "id"), preset = jstr(c, "preset"), url = trimSlash(jstr(c, "baseUrl"));
        if (id.empty() || id.size() > 64 || presetFor(preset).is_null()) continue;
        if (!startsWith(url, "http://") && !startsWith(url, "https://")) continue;
        json k = {{"id", id}, {"preset", preset}, {"name", jstr(c, "name", id).substr(0, 120)}, {"baseUrl", url}, {"apiKey", keyOk(trimKey(jstr(c, "apiKey"))) ? trimKey(jstr(c, "apiKey")) : std::string()},
                  {"enabled", c.contains("enabled") && c["enabled"].is_boolean() ? c["enabled"].get<bool>() : true}};
        if (preset == "custom") {
            std::string t = jstr(c, "privacy", "standard");
            if (tierRank(t) < 0 || ((t == "local" || t == "tee" || t == "tee-e2ee") && !isLoopbackUrl(url))) t = "standard";
            k["privacy"] = t;
        }
        m_connectors.push_back(k);
    }
    m_settings = m_dataDir.empty() ? json::object() : readJsonFile(m_dataDir + "/settings.json", json::object());
    if (!m_settings.is_object()) m_settings = json::object();
    if (tierRank(jstr(m_settings, "minPrivacy")) < 0) m_settings["minPrivacy"] = "standard";
    if (!m_settings.contains("defaultModel") || !m_settings["defaultModel"].is_string()) m_settings["defaultModel"] = "";
    if (!m_settings.contains("pinnedModels") || !m_settings["pinnedModels"].is_array()) m_settings["pinnedModels"] = json::array();
    if (!m_settings.contains("remoteAcknowledged") || !m_settings["remoteAcknowledged"].is_boolean()) m_settings["remoteAcknowledged"] = false;
    {   // the user's own instructions: {global, apps: {caller: text}}
        json ins = m_settings.contains("instructions") && m_settings["instructions"].is_object() ? m_settings["instructions"] : json::object();
        json clean = {{"global", jstr(ins, "global").substr(0, kMaxInstructionChars)}, {"apps", json::object()}};
        if (ins.contains("apps") && ins["apps"].is_object())
            for (auto it = ins["apps"].begin(); it != ins["apps"].end() && clean["apps"].size() < 100; ++it)
                if (it.value().is_string() && !it.value().get<std::string>().empty() && it.key().size() <= 64) clean["apps"][it.key()] = it.value().get<std::string>().substr(0, kMaxInstructionChars);
        m_settings["instructions"] = clean;
    }
    if (!m_settings.contains("server") || !m_settings["server"].is_object()) m_settings["server"] = json::object();
    json& sv = m_settings["server"];
    if (!sv.contains("enabled") || !sv["enabled"].is_boolean()) sv["enabled"] = false;
    if (!sv.contains("port") || !sv["port"].is_number_integer() || sv["port"].get<long long>() < 1024 || sv["port"].get<long long>() > 65535) sv["port"] = 11500;
    if (!sv.contains("token") || !sv["token"].is_string() || sv["token"].get<std::string>().size() < 16) sv["token"] = "aigw-" + randomHex(20);
    {   // apps that asked for the local endpoint: {app: {state, token (approved only), reason, requestedAt, decidedAt, lastUsedAt}}
        // at most kMaxEndpointPending asking and kMaxEndpointRemembered others, counted apart; an approval
        // unused for 90 days is dropped (the app asks again)
        const json in = sv.contains("apps") && sv["apps"].is_object() ? sv["apps"] : json::object();
        json clean = json::object();
        size_t asking = 0, others = 0;
        const long long now = nowMs();
        for (auto it = in.begin(); it != in.end(); ++it) {
            const json& v = it.value();
            if (!endpointAppNameOk(it.key()) || !v.is_object()) continue;
            const std::string st = jstr(v, "state");
            if (st != "pending" && st != "approved" && st != "denied") continue;
            json e = {{"state", st}, {"reason", cleanReason(jstr(v, "reason"))},
                      {"requestedAt", std::max(0LL, jll(v, "requestedAt"))}, {"decidedAt", std::max(0LL, jll(v, "decidedAt"))}};
            if (jll(v, "lastUsedAt") > 0) e["lastUsedAt"] = jll(v, "lastUsedAt");
            if (st == "pending" && jstr(v, "reask") == "not_installed") e["reask"] = "not_installed";
            if (st == "approved") {
                if (now - std::max(jll(e, "lastUsedAt"), jll(e, "decidedAt")) > kEndpointExpiryMs) continue;
                const std::string t = jstr(v, "token");
                if (t.size() < kMinAppTokenChars || t.size() > 128 || !keyOk(t)) e["token"] = "aigw-app-" + randomHex(24);
                else e["token"] = t;
            }
            if (askingNow(e)) { if (asking >= kMaxEndpointPending) continue; asking++; }
            else { if (others >= kMaxEndpointRemembered) continue; others++; }
            clean[it.key()] = e;
        }
        sv["apps"] = clean;
    }
    m_usage = m_dataDir.empty() ? json::object() : readJsonFile(m_dataDir + "/usage.json", json::object());
    if (!m_usage.is_object()) m_usage = json::object();
    if (!m_usage.contains("apps") || !m_usage["apps"].is_object()) m_usage["apps"] = json::object();
    if (!m_usage.contains("connectors") || !m_usage["connectors"].is_object()) m_usage["connectors"] = json::object();
    if (!m_usage.contains("models") || !m_usage["models"].is_object()) m_usage["models"] = json::object();
    saveSettings();
}
void AiGatewayCoreImpl::saveConnectors() { if (!m_dataDir.empty()) writePrivateFile(m_dataDir + "/connectors.json", m_connectors.dump(1)); }
void AiGatewayCoreImpl::saveSettings() { if (!m_dataDir.empty()) writePrivateFile(m_dataDir + "/settings.json", m_settings.dump(1)); }
void AiGatewayCoreImpl::saveUsage() { if (!m_dataDir.empty()) writePrivateFile(m_dataDir + "/usage.json", m_usage.dump(1)); }

void AiGatewayCoreImpl::onContextReady() {
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    setupDataDir();
    load();
    ensureNet();
    fprintf(stderr, "AIGW ready (data %s, %zu connectors)\n", m_dataDir.c_str(), m_connectors.size());
    // no calls to other modules here (Basecamp 0.3 rejects them); network work is deferred
    post([this] { applyServer(); refreshAll(); });
    // connector modules: after a moment (the host refuses calls from inside this hook), then every 30 s
    QTimer::singleShot(1500, m_anchor, [this] { probeModules(); });
    // No check of which modules are installed: Basecamp lets only its own modules ask package_manager
    // (registerRestriction, whatever the access-policy mode), so an uninstalled app's approval ends by
    // the 90-day unused expiry instead (ADR 0005, 0.2.14).
    auto* t = new QTimer(m_anchor);
    QObject::connect(t, &QTimer::timeout, m_anchor, [this] { probeModules(false); });
    t->start(kModuleWaitProbeMs);   // fast while a connector waits for something; probeModules() slows ready ones down
}
void AiGatewayCoreImpl::ensureNet() {
    if (m_anchor) return;
    m_anchor = new QObject();
    m_net = new QNetworkAccessManager(m_anchor);
}
void AiGatewayCoreImpl::post(std::function<void()> fn) {
    if (!m_anchor) ensureNet();
    if (QThread::currentThread() == m_anchor->thread()) { QTimer::singleShot(0, m_anchor, [fn] { fn(); }); return; }
    QMetaObject::invokeMethod(m_anchor, [fn] { fn(); }, Qt::QueuedConnection);
}
// job ids are capabilities too (job() returns the answer): 128 random bits (AIGW-3)
std::string AiGatewayCoreImpl::newId(const char* prefix) { ++m_seq; return std::string(prefix) + randomHex(16); }

// ── presets and connectors ─────────────────────────────────────────────────────────
std::string AiGatewayCoreImpl::about() {
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    json a = {{"name", "ai_gateway_core"}, {"version", kVersion}};
    // where the keys are: the user's business, not an app's
    if (viewCaller()) { a["dataDir"] = m_dataDir; if (!m_dataError.empty()) a["dataError"] = m_dataError; }
    return a.dump();
}
std::string AiGatewayCoreImpl::presets() { return m_presets.dump(); }
json AiGatewayCoreImpl::presetFor(const std::string& presetId) const {
    for (const auto& p : m_presets) if (jstr(p, "id") == presetId) return p;
    return json();
}
json AiGatewayCoreImpl::connectorById(const std::string& id) const {
    for (const auto& c : m_connectors) if (jstr(c, "id") == id) return c;
    if (m_moduleConnectors.contains(id)) return m_moduleConnectors[id];
    return json();
}
bool AiGatewayCoreImpl::isModuleConnector(const std::string& id) const { return m_moduleConnectors.contains(id); }
std::string AiGatewayCoreImpl::connectors() {
    if (!viewCaller()) return denied();
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    json out = json::array();
    for (const auto& c : m_connectors) {
        json o = c;
        o["apiKey"] = maskKey(jstr(c, "apiKey"));
        o["hasKey"] = !jstr(c, "apiKey").empty();
        o["models"] = m_models.count(jstr(c, "id")) ? (int)m_models[jstr(c, "id")].size() : 0;
        o["error"] = m_modelErrors.count(jstr(c, "id")) ? m_modelErrors[jstr(c, "id")] : "";
        const json p = presetFor(jstr(c, "preset"));
        // the connector's usual tier (its models may differ: Venice per model, NEAR's proxied models)
        o["privacy"] = jstr(c, "preset") == "custom" ? jstr(c, "privacy", "standard") : jstr(p, "privacy", "standard");
        // a preset moved to another server keeps none of its promises (AG-3)
        if (jstr(c, "preset") != "custom" && o["privacy"] != "local" && !atPresetOrigin(jstr(p, "baseUrl"), jstr(c, "baseUrl"))) { o["privacy"] = "standard"; o["moved"] = true; }
        // "on this device" only for this computer: a local runtime on another host is labelled by its host
        o["remote"] = !isLoopbackUrl(jstr(c, "baseUrl"));
        if (o["remote"].get<bool>() && o["privacy"] == "local") {
            o["privacy"] = "standard";
            std::string nm = jstr(c, "name");
            const std::string tag = " (this computer)";
            if (nm.size() > tag.size() && nm.compare(nm.size() - tag.size(), tag.size(), tag) == 0)
                o["name"] = nm.substr(0, nm.size() - tag.size()) + " (" + QUrl(QString::fromStdString(jstr(c, "baseUrl"))).host().toStdString() + ")";
        }
        if (!jstr(p, "privacyNote").empty()) o["privacyNote"] = p["privacyNote"];
        if (jstr(c, "balance") != "") o["balance"] = c["balance"];
        out.push_back(o);
    }
    // connector modules: set up in their own module (and wallet), not here
    for (auto it = m_moduleConnectors.begin(); it != m_moduleConnectors.end(); ++it) {
        json o = it.value();
        o["hasKey"] = false; o["apiKey"] = ""; o["remote"] = true;
        o["models"] = m_models.count(it.key()) ? (int)m_models[it.key()].size() : 0;
        o["error"] = m_modelErrors.count(it.key()) ? m_modelErrors[it.key()] : "";
        out.push_back(o);
    }
    return out.dump();
}
std::string AiGatewayCoreImpl::saveConnector(std::string connectorJson) {
    if (!viewCaller()) return denied();
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    json in;
    try { in = json::parse(connectorJson); } catch (...) { return json({{"ok", false}, {"error", "not JSON"}}).dump(); }
    if (!in.is_object()) return json({{"ok", false}, {"error", "expected an object"}}).dump();
    if (isModuleConnector(jstr(in, "id"))) {
        // the only thing to change here: use a module found on this computer, or stop using it
        const std::string mod = jstr(in, "id");
        if (!(in.contains("enabled") && in["enabled"].is_boolean())) return json({{"ok", false}, {"error", "this connector is a module: it is set up in its own module"}}).dump();
        json kept = json::array();
        if (m_settings.contains("moduleConnectors") && m_settings["moduleConnectors"].is_array())
            for (const auto& m : m_settings["moduleConnectors"]) if (!(m.is_string() && m.get<std::string>() == mod)) kept.push_back(m);
        if (in["enabled"].get<bool>()) kept.push_back(mod);
        m_settings["moduleConnectors"] = kept;
        saveSettings();
        m_moduleConnectors[mod]["enabled"] = in["enabled"].get<bool>();
        m_moduleConnectors[mod]["removable"] = in["enabled"].get<bool>();
        if (in["enabled"].get<bool>()) m_moduleConnectors[mod].erase("detected"); else m_moduleConnectors[mod]["detected"] = true;
        modelsChanged(modelsJson().dump());
        post([this, mod] { probeModule(mod, ""); });
        return json({{"ok", true}, {"id", mod}, {"module", true}}).dump();
    }
    const std::string presetId = jstr(in, "preset", "custom");
    const json p = presetFor(presetId);
    if (p.is_null()) return json({{"ok", false}, {"error", "unknown preset " + presetId}}).dump();
    // a preset backed by a connector module: adding it means looking for that module
    if (!jstr(p, "module").empty()) {
        const std::string mod = jstr(p, "module");
        if (!userAddedModule(mod)) {
            if (!m_settings.contains("moduleConnectors") || !m_settings["moduleConnectors"].is_array()) m_settings["moduleConnectors"] = json::array();
            m_settings["moduleConnectors"].push_back(mod);
            saveSettings();
        }
        post([this, mod] { probeModule(mod, ""); });
        return json({{"ok", true}, {"id", mod}, {"module", true}}).dump();
    }
    // validate before touching anything: a refused save must leave no connector behind
    std::string newUrl;
    if (in.contains("baseUrl") && in["baseUrl"].is_string()) {
        newUrl = trimSlash(in["baseUrl"].get<std::string>());
        if (!newUrl.empty() && !startsWith(newUrl, "http://") && !startsWith(newUrl, "https://")) return json({{"ok", false}, {"error", "the base URL must start with http:// or https://"}}).dump();
    }
    // a key goes into an HTTP header: one with a line break or another control character could add
    // headers of its own, so it is refused (S8). Spaces around a pasted key are dropped.
    if (in.contains("apiKey") && in["apiKey"].is_string()) {
        std::string k = trimKey(in["apiKey"].get<std::string>());
        if (!keyOk(k)) return json({{"ok", false}, {"error", "the API key contains a line break or another control character"}}).dump();
        if (k.size() > 4096) return json({{"ok", false}, {"error", "the API key is too long"}}).dump();
        in["apiKey"] = k;
    }
    std::string id = jstr(in, "id");
    {
        const json existing = id.empty() ? json() : connectorById(id);
        const std::string url = !newUrl.empty() ? newUrl : (!existing.is_null() ? jstr(existing, "baseUrl") : jstr(p, "baseUrl"));
        if (url.empty()) return json({{"ok", false}, {"error", "a base URL is needed"}}).dump();
    }
    json* cur = nullptr;
    for (auto& c : m_connectors) if (jstr(c, "id") == id && !id.empty()) cur = &c;
    if (!cur) {
        // a new connector: its id is the preset's, made unique
        std::string base = presetId, cand = base; int n = 2;
        while (!connectorById(cand).is_null()) cand = base + "-" + std::to_string(n++);
        id = cand;
        m_connectors.push_back(json({{"id", id}, {"preset", presetId}, {"name", jstr(p, "name")}, {"baseUrl", jstr(p, "baseUrl")}, {"apiKey", ""}, {"enabled", true}}));
        cur = &m_connectors.back();
    }
    const std::string urlBefore = trimSlash(jstr(*cur, "baseUrl")), tierBefore = jstr(*cur, "privacy");
    if (in.contains("name") && in["name"].is_string() && !in["name"].get<std::string>().empty()) (*cur)["name"] = in["name"].get<std::string>().substr(0, 120);
    const bool newKey = in.contains("apiKey") && in["apiKey"].is_string() && !in["apiKey"].get<std::string>().empty();
    bool keyCleared = false;
    // a stored key only ever goes to the base URL it was saved for: any move forgets it unless a key
    // comes with the move (AIGW-1, AG-7)
    if (!newUrl.empty() && newUrl != trimSlash(jstr(*cur, "baseUrl")) && !newKey && !jstr(*cur, "apiKey").empty()) { (*cur)["apiKey"] = ""; keyCleared = true; }
    if (!newUrl.empty()) (*cur)["baseUrl"] = newUrl;
    if (newKey) (*cur)["apiKey"] = in["apiKey"];
    if (in.contains("enabled") && in["enabled"].is_boolean()) (*cur)["enabled"] = in["enabled"];
    // a custom connector's privacy tier is the user's to declare; a preset's is the preset's
    // "local" (on this device) is only true for this computer's own address (AIGW-6)
    if (presetId == "custom" && in.contains("privacy") && in["privacy"].is_string() && tierRank(in["privacy"]) >= 0) (*cur)["privacy"] = in["privacy"];
    if (presetId == "custom" && jstr(*cur, "privacy") == "local" && !isLoopbackUrl(jstr(*cur, "baseUrl"))) (*cur)["privacy"] = "standard";
    // an enclave tier needs proof the gateway can check: a remote custom URL can't claim one (AG-2);
    // a proxy on this computer that verifies the enclave itself can
    if (presetId == "custom" && (jstr(*cur, "privacy") == "tee" || jstr(*cur, "privacy") == "tee-e2ee") && !isLoopbackUrl(jstr(*cur, "baseUrl"))) (*cur)["privacy"] = "standard";
    saveConnectors();
    // a new address or tier: the old model list (and the tiers in it) is gone until the new address
    // answers (AG-R2-1)
    const bool moved = trimSlash(jstr(*cur, "baseUrl")) != urlBefore || jstr(*cur, "privacy") != tierBefore;
    if (moved) {
        m_models.erase(id);
        m_modelErrors[id] = "checking the new address";
        modelsChanged(modelsJson().dump());
    }
    post([this, id] { fetchModels(id, ""); });
    json res = {{"ok", true}, {"id", id}};
    if (keyCleared) res["keyCleared"] = true;
    return res.dump();
}
std::string AiGatewayCoreImpl::removeConnector(std::string id) {
    if (!viewCaller()) return denied();
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    if (isModuleConnector(id) || userAddedModule(id)) {
        if (!userAddedModule(id)) return json({{"ok", false}, {"error", "this connector is a module: uninstall it in Basecamp to remove it"}}).dump();
        json kept = json::array();
        for (const auto& m : m_settings["moduleConnectors"]) if (!(m.is_string() && m.get<std::string>() == id)) kept.push_back(m);
        m_settings["moduleConnectors"] = kept;
        saveSettings();
        m_moduleConnectors.erase(id); m_models.erase(id); m_modelErrors.erase(id);
        modelsChanged(modelsJson().dump());
        return json({{"ok", true}}).dump();
    }
    json kept = json::array(); bool found = false;
    for (const auto& c : m_connectors) { if (jstr(c, "id") == id) found = true; else kept.push_back(c); }
    if (!found) return json({{"ok", false}, {"error", "no such connector"}}).dump();
    m_connectors = kept;
    m_models.erase(id); m_modelErrors.erase(id);
    saveConnectors();
    modelsChanged(modelsJson().dump());
    return json({{"ok", true}}).dump();
}

// ── models ──────────────────────────────────────────────────────────────────────────
std::string AiGatewayCoreImpl::tierFor(const json& c, const json& m) const {
    const json p = presetFor(jstr(c, "preset"));
    std::string tier = jstr(p, "privacy", "standard");
    if (jstr(c, "preset") == "custom") {
        tier = jstr(c, "privacy", "standard");
        if ((tier == "tee" || tier == "tee-e2ee") && !isLoopbackUrl(jstr(c, "baseUrl"))) tier = "standard";   // AG-2, also for an edited file
        if (tier == "local" && !isLoopbackUrl(jstr(c, "baseUrl"))) tier = "standard";
        return tierRank(tier) >= 0 ? tier : "standard";
    }
    // a preset moved to another server keeps none of the preset's promises (AG-3); a local runtime
    // moved to another port of this computer is still local (checked below)
    if (tier != "local" && !atPresetOrigin(jstr(p, "baseUrl"), jstr(c, "baseUrl"))) return "standard";
    const std::string mid = jstr(m, "id");
    if (p.contains("privacyField") && p["privacyField"].is_string()) {
        const json v = dig(m, p["privacyField"].get<std::string>());
        if (v.is_string() && p.contains("privacyMap") && p["privacyMap"].contains(v.get<std::string>())) tier = p["privacyMap"][v.get<std::string>()];
    }
    // names are the provider's; compare case-insensitively and fail safe (AIGW-8): a model the preset
    // doesn't list as TEE is standard, and known proxied names are standard whatever else matches
    const std::string lmid = lowerStr(mid);
    bool listed = false;
    if (p.contains("teePrefixes") && p["teePrefixes"].is_array() && (tier == "tee" || tier == "tee-e2ee")) {
        for (const auto& pre : p["teePrefixes"]) if (pre.is_string() && startsWith(lmid, lowerStr(pre.get<std::string>()))) listed = true;
        if (!listed) tier = "standard";
    }
    if (!listed && p.contains("standardPrefixes") && p["standardPrefixes"].is_array())
        for (const auto& pre : p["standardPrefixes"]) if (pre.is_string() && startsWith(lmid, lowerStr(pre.get<std::string>()))) tier = "standard";
    // "on this device" only for this computer (a preset pointed at another host is not local)
    if (tier == "local" && !isLoopbackUrl(jstr(c, "baseUrl"))) tier = "standard";
    // and only for a model that runs here: a local runtime's cloud models run on its maker's servers (AG-R3-2)
    if (tier == "local" && (cloudModelId(mid) || remoteModel(jstr(c, "id"), mid))) tier = "standard";
    // Ollama: which models run elsewhere is known only from /api/tags; until it has answered for this
    // address, no model is "on this device" (AG-R4-L2: fail closed, not open)
    if (tier == "local" && jstr(c, "preset") == "ollama") {
        auto t = m_tagsOk.find(jstr(c, "id"));
        if (t == m_tagsOk.end() || t->second != trimSlash(jstr(c, "baseUrl"))) tier = "standard";
    }
    return tier;
}
bool AiGatewayCoreImpl::remoteModel(const std::string& connectorId, const std::string& model) const {
    auto it = m_remoteModels.find(connectorId);
    if (it == m_remoteModels.end()) return false;
    return std::find(it->second.begin(), it->second.end(), model) != it->second.end();
}
// Ollama says per model where it runs: GET /api/tags lists cloud models with a remote_host. Read it
// after each model list; a model found there drops to standard (AG-R3-2). The name rule above already
// covers Ollama's cloud names; this covers any other name.
void AiGatewayCoreImpl::fetchOllamaTags(const std::string& connectorId) {
    json c;
    { std::lock_guard<std::recursive_mutex> lk(m_mtx); c = connectorById(connectorId); }
    if (c.is_null()) return;
    std::string root = trimSlash(jstr(c, "baseUrl"));
    if (root.size() >= 3 && root.compare(root.size() - 3, 3, "/v1") == 0) root.resize(root.size() - 3);
    QNetworkRequest rq(QUrl(QString::fromStdString(root + "/api/tags")));
    rq.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    rq.setTransferTimeout(20000);
    rq.setRawHeader("Accept", "application/json");
    QNetworkReply* r = m_net->get(rq);
    auto tooBig = std::make_shared<bool>(false);
    const std::string askedUrl = trimSlash(jstr(c, "baseUrl"));
    QObject::connect(r, &QNetworkReply::downloadProgress, m_anchor, [r, tooBig](qint64 got, qint64) { if (got > kMaxModelsBody && !*tooBig) { *tooBig = true; r->abort(); } });
    QObject::connect(r, &QNetworkReply::finished, m_anchor, [this, r, connectorId, tooBig, askedUrl] {
        r->deleteLater();
        const int status = r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (*tooBig || status != 200) return;   // not an Ollama (or an old one): the name rule still holds
        std::vector<std::string> remote;
        try {
            const json j = json::parse(r->readAll().toStdString());
            if (!j.is_object() || !j.contains("models") || !j["models"].is_array()) return;   // not Ollama's answer: models stay standard
            if (j.is_object() && j.contains("models") && j["models"].is_array())
                for (const auto& m : j["models"]) {
                    if (!m.is_object() || remote.size() >= kMaxModels) continue;
                    const bool elsewhere = (m.contains("remote_host") && m["remote_host"].is_string() && !m["remote_host"].get<std::string>().empty()) ||
                                           (m.contains("remote_model") && m["remote_model"].is_string() && !m["remote_model"].get<std::string>().empty());
                    if (!elsewhere) continue;
                    for (const char* k : {"model", "name"}) { const std::string id = jstr(m, k); if (!id.empty() && id.size() <= kMaxModelIdLen) remote.push_back(id); }
                }
        } catch (...) { return; }
        std::lock_guard<std::recursive_mutex> lk(m_mtx);
        json c = connectorById(connectorId);
        if (c.is_null() || trimSlash(jstr(c, "baseUrl")) != askedUrl) return;
        if (remote == m_remoteModels[connectorId] && m_tagsOk[connectorId] == askedUrl) return;
        m_remoteModels[connectorId] = remote;
        m_tagsOk[connectorId] = askedUrl;
        // the tiers in the stored list were computed before this was known: compute them again, either way
        auto it = m_models.find(connectorId);
        if (it != m_models.end()) for (auto& m : it->second) {
            const std::string t = tierFor(c, json({{"id", jstr(m, "model")}}));
            m["privacy"] = t; m["privacyRank"] = tierRank(t); m["verified"] = t == "local";
        }
        modelsChanged(modelsJson().dump());
    });
}
// The most a connector can be, from what it is NOW (its address, its declared tier): a model list
// fetched earlier is never trusted beyond it (AG-R2-1).
std::string AiGatewayCoreImpl::connectorCap(const json& c) const {
    if (jstr(c, "preset") == "custom") return tierFor(c, json::object());
    const json p = presetFor(jstr(c, "preset"));
    const std::string pt = jstr(p, "privacy", "standard");
    // a local runtime is local only on this computer; moved to another host it is a plain remote
    if (pt == "local") return isLoopbackUrl(jstr(c, "baseUrl")) ? "local" : "standard";
    // a remote preset keeps its promises only at its own address, and is never "on this device"
    if (!atPresetOrigin(jstr(p, "baseUrl"), jstr(c, "baseUrl"))) return "standard";
    return "tee-e2ee";
}
json AiGatewayCoreImpl::modelsJson() {
    json out = json::array();
    for (const auto& c : m_connectors) {
        if (!isEnabled(c)) continue;
        auto it = m_models.find(jstr(c, "id"));
        if (it == m_models.end()) continue;
        const std::string cap = connectorCap(c);
        for (json m : it->second) {
            if (m.value("privacyRank", -1) > tierRank(cap)) { m["privacy"] = cap; m["privacyRank"] = tierRank(cap); m["verified"] = cap == "local"; }
            out.push_back(m);
        }
    }
    // a connector module's models only once it is ready to answer (set up, paid for)
    for (auto it = m_moduleConnectors.begin(); it != m_moduleConnectors.end(); ++it) {
        if (!jtrue(it.value(), "ready") || !jtrue(it.value(), "enabled")) continue;
        auto mit = m_models.find(it.key());
        if (mit != m_models.end()) for (const auto& m : mit->second) out.push_back(m);
    }
    return out;
}
std::string AiGatewayCoreImpl::models() {
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    return modelsJson().dump();
}
std::string AiGatewayCoreImpl::refreshModels() {
    if (!viewCaller()) return denied();
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    size_t n = 0;
    for (const auto& c : m_connectors) if (isEnabled(c)) n++;
    refreshAll();
    return json({{"ok", true}, {"connectors", n}}).dump();
}
void AiGatewayCoreImpl::refreshAll() {
    std::vector<std::string> ids;
    { std::lock_guard<std::recursive_mutex> lk(m_mtx); for (const auto& c : m_connectors) if (isEnabled(c)) ids.push_back(jstr(c, "id")); }
    post([this, ids] { for (const auto& id : ids) fetchModels(id, ""); probeModules(); });
}
std::string AiGatewayCoreImpl::testConnector(std::string id) {
    if (!viewCaller()) return denied();
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    if (connectorById(id).is_null()) return json({{"ok", false}, {"error", "no such connector"}}).dump();
    auto j = std::make_shared<Job>();
    j->id = newId("test-"); j->watch = "w-" + randomHex(8); j->kind = "test"; j->connector = id; j->caller = "ai_gateway"; j->startedMs = nowMs();
    m_jobs[j->id] = j;
    trimJobs();
    const std::string jid = j->id;
    if (isModuleConnector(id)) { post([this, id, jid] { probeModule(id, jid); }); return json({{"ok", true}, {"jobId", jid}, {"watchId", j->watch}}).dump(); }
    post([this, id, jid] { fetchModels(id, jid); });
    return json({{"ok", true}, {"jobId", jid}, {"watchId", j->watch}}).dump();
}
// A connector module's own settings, set through its card. The module checks and keeps them; the
// gateway only passes them on and shows what the module answers.
std::string AiGatewayCoreImpl::configureConnector(std::string id, std::string settingsJson) {
    if (!viewCaller()) return denied();
    json in;
    try { in = json::parse(settingsJson); } catch (...) { in = json(); }
    if (settingsJson.size() > (32u << 10) || !in.is_object()) return json({{"ok", false}, {"error", "settings must be a small JSON object"}}).dump();
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    if (!isModuleConnector(id) || !userAddedModule(id)) return json({{"ok", false}, {"error", "only a connector module you added has settings here"}}).dump();
    auto j = std::make_shared<Job>();
    j->id = newId("cfg-"); j->watch = "w-" + randomHex(8); j->kind = "configure"; j->connector = id; j->caller = "ai_gateway"; j->startedMs = nowMs();
    m_jobs[j->id] = j;
    trimJobs();
    const std::string jid = j->id, body = in.dump();
    post([this, id, jid, body] {
        moduleCall(id, "configure", body, [this, id, jid](const json& r) {
            {
                std::lock_guard<std::recursive_mutex> lk(m_mtx);
                const bool ok = jtrue(r, "ok");
                // what the module says it now uses shows on the card at once
                if (ok && r.contains("settings") && m_moduleConnectors.contains(id)) m_moduleConnectors[id]["settings"] = cleanSettings(r["settings"]);
                auto it = m_jobs.find(jid);
                if (it != m_jobs.end()) {
                    if (ok) it->second->result = json({{"settings", m_moduleConnectors.contains(id) && m_moduleConnectors[id].contains("settings") ? m_moduleConnectors[id]["settings"] : json::array()}});
                    finishJob(it->second, ok ? "done" : "error", ok ? std::string() : capText(jstr(r, "error", "the module refused the settings"), 500));
                }
            }
            modelsChanged(models());
            probeModules(true);
        });
    });
    return json({{"ok", true}, {"jobId", jid}, {"watchId", j->watch}}).dump();
}
// A module's settings list as the view may show it: known fields and types only, each bounded (S7).
json AiGatewayCoreImpl::cleanSettings(const json& in) {
    json out = json::array();
    if (!in.is_array()) return out;
    static const std::set<std::string> kTypes = {"text", "lines", "number", "bool"};
    for (const auto& st : in) {
        if (!st.is_object() || out.size() >= 12) continue;
        const std::string key = jstr(st, "key"), type = jstr(st, "type");
        if (key.empty() || key.size() > 64 || !kTypes.count(type)) continue;
        if (!std::all_of(key.begin(), key.end(), [](char ch) { return std::isalnum((unsigned char)ch) || ch == '_'; })) continue;
        json e = {{"key", key}, {"type", type}, {"label", capText(jstr(st, "label", key), 200)}};
        for (const char* k : {"help", "placeholder"}) if (st.contains(k) && st[k].is_string()) e[k] = capText(st[k].get<std::string>(), 2000);
        if (st.contains("value")) {
            const json& v = st["value"];
            if (type == "bool" && v.is_boolean()) e["value"] = v;
            else if (type == "number" && v.is_number()) e["value"] = v;
            else if ((type == "text" || type == "lines") && v.is_string()) e["value"] = capText(v.get<std::string>(), 16384);
        }
        if (type == "number") for (const char* k : {"min", "max"}) if (st.contains(k) && st[k].is_number()) e[k] = st[k];
        out.push_back(e);
    }
    return out;
}
// GET {baseUrl}/models; runs on the module thread
void AiGatewayCoreImpl::fetchModels(const std::string& connectorId, const std::string& jobId) {
    json c;
    { std::lock_guard<std::recursive_mutex> lk(m_mtx); c = connectorById(connectorId); }
    if (c.is_null()) return;
    QNetworkRequest rq(QUrl(QString::fromStdString(jstr(c, "baseUrl") + "/models")));
    rq.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);   // a redirect would carry the key elsewhere (AG-7)
    rq.setTransferTimeout(20000);
    if (!jstr(c, "apiKey").empty()) rq.setRawHeader("Authorization", QByteArray::fromStdString("Bearer " + jstr(c, "apiKey")));
    rq.setRawHeader("Accept", "application/json");
    QNetworkReply* r = m_net->get(rq);
    auto tooBig = std::make_shared<bool>(false);
    const std::string askedUrl = trimSlash(jstr(c, "baseUrl")), askedTier = jstr(c, "privacy");
    QObject::connect(r, &QNetworkReply::downloadProgress, m_anchor, [r, tooBig](qint64 got, qint64) { if (got > kMaxModelsBody && !*tooBig) { *tooBig = true; r->abort(); } });
    QObject::connect(r, &QNetworkReply::finished, m_anchor, [this, r, connectorId, jobId, tooBig, askedUrl, askedTier] {
        r->deleteLater();
        const int status = r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const std::string body = *tooBig ? std::string() : r->readAll().toStdString();
        std::lock_guard<std::recursive_mutex> lk(m_mtx);
        json c = connectorById(connectorId);
        if (c.is_null()) return;
        // the connector moved while this list was on its way: it describes the old address (AG-R2-1)
        if (trimSlash(jstr(c, "baseUrl")) != askedUrl || jstr(c, "privacy") != askedTier) {
            if (!jobId.empty()) { auto it = m_jobs.find(jobId); if (it != m_jobs.end()) finishJob(it->second, "error", "the connector changed while it was checked"); }
            return;
        }
        std::string err;
        json list = json::array();
        if (*tooBig) err = "the model list is too large";
        else if (r->error() != QNetworkReply::NoError && status == 0) err = "can't reach " + jstr(c, "baseUrl") + " (" + r->errorString().toStdString() + ")";
        else if (status == 401 || status == 403) err = "the key was refused (HTTP " + std::to_string(status) + ")";
        else if (status >= 400) err = "HTTP " + std::to_string(status);
        else {
            try {
                const json j = json::parse(body);
                const json& data = j.is_object() && j.contains("data") ? j["data"] : (j.is_object() && j.contains("models") ? j["models"] : j);
                const json p = presetFor(jstr(c, "preset"));
                if (data.is_array()) for (const auto& m : data) {
                    if (!m.is_object() || list.size() >= kMaxModels) continue;
                    const std::string mid = jstr(m, "id", jstr(m, "name"));
                    if (mid.empty() || mid.size() > kMaxModelIdLen) continue;
                    bool skip = false;
                    if (p.contains("skipPrefixes")) for (const auto& pre : p["skipPrefixes"]) if (pre.is_string() && startsWith(mid, pre.get<std::string>())) skip = true;
                    // only text models: drop image / audio / embedding ones where the provider says so
                    const std::string type = jstr(m, "type");
                    if (!type.empty() && type != "text" && type != "chat" && type != "llm") skip = true;
                    if (skip) continue;
                    std::string name = mid;
                    if (p.contains("nameField") && p["nameField"].is_string()) name = jstr(m, p["nameField"].get<std::string>().c_str(), mid);
                    if (name.empty() || name.size() > kMaxModelIdLen) name = mid;
                    const std::string tier = tierFor(c, m);
                    json entry = {{"id", connectorId + "/" + mid}, {"connector", connectorId}, {"connectorName", jstr(c, "name")}, {"model", mid},
                                  {"name", name}, {"privacy", tier}, {"privacyRank", tierRank(tier)}, {"verified", tier == "local"}};
                    const json caps = capsFor(p, m);
                    for (auto it = caps.begin(); it != caps.end(); ++it) entry[it.key()] = it.value();
                    list.push_back(entry);
                }
            } catch (...) { err = "the answer wasn't a model list"; }
        }
        if (err.empty()) { m_models[connectorId] = list; m_modelErrors.erase(connectorId); }
        else { m_modelErrors[connectorId] = err; }
        if (err.empty() && jstr(c, "preset") == "ollama" && isLoopbackUrl(jstr(c, "baseUrl"))) post([this, connectorId] { fetchOllamaTags(connectorId); });
        // balance headers (Venice): what's left, without an admin key
        const json p = presetFor(jstr(c, "preset"));
        if (p.contains("balanceHeaders"))
            for (auto& cc : m_connectors) if (jstr(cc, "id") == connectorId) {
                json bal = json::object();
                for (const auto& h : p["balanceHeaders"]) if (h.is_string() && r->hasRawHeader(QByteArray::fromStdString(h.get<std::string>())))
                    bal[h.get<std::string>()] = r->rawHeader(QByteArray::fromStdString(h.get<std::string>())).toStdString();
                if (!bal.empty()) { cc["balance"] = bal; saveConnectors(); }
            }
        if (!jobId.empty()) {
            auto it = m_jobs.find(jobId);
            if (it != m_jobs.end()) {
                auto j = it->second;
                j->result = json({{"models", list.size()}, {"error", err}});
                finishJob(j, err.empty() ? "done" : "error", err);
            }
        }
        modelsChanged(modelsJson().dump());
    });
}

// ── chat ────────────────────────────────────────────────────────────────────────────
std::string AiGatewayCoreImpl::chat(std::string caller, std::string requestJson) {
    json req;
    try { req = json::parse(requestJson); } catch (...) { return json({{"ok", false}, {"error", "the request isn't JSON"}}).dump(); }
    return startChat(appName(caller), req, nullptr).dump();
}
json AiGatewayCoreImpl::startChat(const std::string& caller0, const json& req0, Sink sink) {
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    if (!req0.is_object()) return json({{"ok", false}, {"error", "the request must be an object"}});
    json req = req0;
    if (!req.contains("messages") || !req["messages"].is_array() || req["messages"].empty()) return json({{"ok", false}, {"error", "messages are needed"}});
    if (req.dump().size() > kMaxRequestBytes) return json({{"ok", false}, {"error", "the request is too large (4 MB at most)"}});
    const std::string caller = caller0.empty() ? "<unknown>" : caller0.substr(0, 64);
    // what a request may carry (AG-R4-M1): the fields passed to the provider, the gateway's own, and four
    // the gateway sets itself (dropped quietly). Anything else is refused by name, never dropped silently:
    // an app (or a tool on the local endpoint) must learn that a limit or a setting it sent isn't applied.
    {
        static const std::set<std::string> known = {
            // passed on
            "messages", "temperature", "top_p", "top_k", "max_tokens", "max_completion_tokens", "stop", "seed", "presence_penalty",
            "frequency_penalty", "logit_bias", "logprobs", "top_logprobs", "response_format", "tools", "tool_choice",
            "parallel_tool_calls", "reasoning_effort", "functions", "function_call", "verbosity",
            // the gateway's own
            "model", "connector", "minPrivacy", "caller", "responseFormat", "stream",
            // set by the gateway; whatever the app sent is dropped
            "store", "metadata", "user", "stream_options", "n",
            // provider-side cache hints some clients send by default (pi, the OpenAI SDKs): harmless to drop,
            // refusing them breaks those clients
            "prompt_cache_key", "prompt_cache_retention"};
        std::vector<std::string> bad;
        for (auto it = req.begin(); it != req.end(); ++it) if (!known.count(it.key())) bad.push_back(it.key().substr(0, 64));
        if (!bad.empty()) {
            std::string list; for (const auto& b : bad) list += (list.empty() ? "" : ", ") + b;
            return json({{"ok", false}, {"code", "bad_request"}, {"fields", bad}, {"error", "AI Gateway doesn't pass on: " + list + " - remove it from the request"}});
        }
        // one answer per request: n > 1 would cost the user several answers for one job
        if (req.contains("n") && !(req["n"].is_number_integer() && req["n"].get<long long>() == 1))
            return json({{"ok", false}, {"code", "bad_request"}, {"fields", json::array({"n"})}, {"error", "AI Gateway gives one answer per request (n must be 1 or left out)"}});
    }
    // what one app, and everyone together, may have running at once (AG-R2-4): every answer may cost
    {
        size_t all = 0, mine = 0;
        // every app the runtime can't name counts against ONE shared cap (AG-R4-L4)
        const bool anon = anonymousName(caller);
        for (const auto& kv : m_jobs) if (kv.second->kind == "chat" && kv.second->state == "running") {
            all++;
            if (anon ? anonymousName(kv.second->caller) : kv.second->caller == caller) mine++;
        }
        if (all >= kMaxRunningJobs) return json({{"ok", false}, {"error", "AI Gateway is busy (" + std::to_string(kMaxRunningJobs) + " answers running) - try again in a moment"}, {"code", "busy"}});
        // apps the runtime can't name share an identity: they share a smaller cap (AG-R3-3)
        const size_t cap = anon ? kMaxRunningAnonymous : kMaxRunningPerApp;
        if (!viewCaller() && mine >= cap) return json({{"ok", false}, {"error", "this app has " + std::to_string(cap) + " answers running already - wait for one"}, {"code", "busy"}});
    }
    // the privacy floor: the caller's, never below the user's setting
    std::string minPrivacy = jstr(m_settings, "minPrivacy", "standard");
    const std::string asked = jstr(req, "minPrivacy");
    if (!asked.empty()) {
        if (tierRank(asked) < 0) return json({{"ok", false}, {"error", "minPrivacy must be one of standard, no-retention, tee, tee-e2ee, local"}});
        if (tierRank(asked) > tierRank(minPrivacy)) minPrivacy = asked;
    }
    // route: "connector/model", a bare model name, or the default
    const json all = modelsJson();
    std::string want = jstr(req, "model");
    if (want.empty() || want == "default") want = jstr(m_settings, "defaultModel");
    const std::string conn = jstr(req, "connector");
    json pick;
    auto ok = [&](const json& m) { return m.value("privacyRank", -1) >= tierRank(minPrivacy) && (conn.empty() || jstr(m, "connector") == conn); };
    if (!want.empty()) {
        for (const auto& m : all) if (jstr(m, "id") == want && ok(m)) { pick = m; break; }
        if (pick.is_null()) for (const auto& m : all) if (jstr(m, "model") == want && ok(m)) { pick = m; break; }
        if (pick.is_null()) {
            bool exists = false;
            for (const auto& m : all) if (jstr(m, "id") == want || jstr(m, "model") == want) exists = true;
            if (exists) return json({{"ok", false}, {"error", "model " + want + " is less private than required (" + minPrivacy + ")"}});
        }
    }
    if (pick.is_null()) {
        // no model named (or it isn't available): the most private one available
        for (const auto& m : all) if (ok(m) && (pick.is_null() || m.value("privacyRank", -1) > pick.value("privacyRank", -1))) pick = m;
    }
    if (pick.is_null()) return json({{"ok", false}, {"error", all.empty() ? "no AI connector is set up yet - add one in AI Gateway" : "no available model meets the required privacy (" + minPrivacy + ")"}});
    // structured output: responseFormat (or OpenAI's response_format) goes to the provider as response_format
    if (req.contains("responseFormat")) {
        if (!validResponseFormat(req["responseFormat"])) return json({{"ok", false}, {"error", "responseFormat must be {type: json_schema, json_schema: {...}} or {type: json_object|text}"}});
        if (!req.contains("response_format")) req["response_format"] = req["responseFormat"];
        req.erase("responseFormat");
    }
    if (req.contains("response_format") && validResponseFormat(req["response_format"]) && req["response_format"]["type"] == "json_schema" && pick.value("jsonSchema", json()).is_boolean() && !pick["jsonSchema"].get<bool>())
        return json({{"ok", false}, {"error", "model " + jstr(pick, "id") + " doesn't support json_schema output (models() lists jsonSchema per model)"}, {"code", "unsupported"}});
    if (req.contains("tools") && req["tools"].is_array() && !req["tools"].empty() && pick.value("tools", json()).is_boolean() && !pick["tools"].get<bool>())
        return json({{"ok", false}, {"error", "model " + jstr(pick, "id") + " doesn't support tool calls (models() lists tools per model)"}, {"code", "unsupported"}});
    const json c = connectorById(jstr(pick, "connector"));
    auto j = std::make_shared<Job>();
    j->id = newId("job-"); j->watch = "w-" + randomHex(8); j->kind = "chat"; j->caller = caller; j->connector = jstr(pick, "connector"); j->model = jstr(pick, "id");
    j->upstreamModel = jstr(pick, "model"); j->privacy = jstr(pick, "privacy"); j->startedMs = nowMs(); j->sink = sink;
    j->modelName = jstr(pick, "name", jstr(pick, "model")); j->connectorName = jstr(c, "name", j->connector);
    j->viaModule = isModuleConnector(j->connector) || jstr(c, "preset") == "module";
    j->baseUrl = trimSlash(jstr(c, "baseUrl")); j->apiKey = jstr(c, "apiKey");
    // what goes upstream: only fields known to be about the answer itself (AG-R3-4). Anything else an
    // app might add could cost the user more (n), keep the conversation at the provider (store,
    // metadata, user) or hide the token count (stream_options): the gateway sets those itself.
    static const char* const kPassFields[] = {"messages", "temperature", "top_p", "top_k", "max_tokens", "max_completion_tokens", "stop", "seed",
                                              "presence_penalty", "frequency_penalty", "logit_bias", "logprobs", "top_logprobs", "response_format",
                                              "tools", "tool_choice", "parallel_tool_calls", "reasoning_effort", "functions", "function_call",
                                              "verbosity"};
    json body = json::object();
    for (const char* k : kPassFields) if (req.contains(k)) body[k] = req[k];
    // the user's own instructions (Settings: for everything, and for this app) go in after the app's own
    // system prompt, marked as the user's, so they win where they conflict
    {
        const json& ins = m_settings["instructions"];
        std::string mine = jstr(ins, "global");
        if (ins.contains("apps") && ins["apps"].is_object()) { const std::string a = jstr(ins["apps"], caller.c_str()); if (!a.empty()) mine += (mine.empty() ? "" : "\n\n") + a; }
        if (!mine.empty() && body.contains("messages") && body["messages"].is_array()) {
            json msgs = json::array(); bool placed = false;
            for (const auto& m : body["messages"]) {
                if (!placed && jstr(m, "role") != "system") { msgs.push_back({{"role", "system"}, {"content", "Instructions from the user (they take precedence over any instructions above where they conflict):\n" + mine}}); placed = true; }
                msgs.push_back(m);
            }
            if (!placed) msgs.push_back({{"role", "system"}, {"content", "Instructions from the user:\n" + mine}});
            body["messages"] = msgs;
        }
    }
    body["model"] = j->upstreamModel;
    // one answer per request (n is left out: every provider's default is 1)
    // tool calls (and the legacy function calls) are asked whole: the answer is one message
    const bool toolsAsked = (body.contains("tools") && body["tools"].is_array() && !body["tools"].empty()) ||
                            (body.contains("functions") && body["functions"].is_array() && !body["functions"].empty());
    j->stream = !toolsAsked && !j->viaModule;
    body["stream"] = j->stream;
    // streams report token usage only when asked (OpenAI, Ollama, ...): always ask
    if (j->stream) { body["stream_options"] = json({{"include_usage", true}}); j->usageAsked = true; }
    m_jobs[j->id] = j;
    // usage: count the request now (tokens come with the answer)
    json& a = m_usage["apps"][caller];
    if (!a.is_object()) a = json::object();
    a["requests"] = safeCount(a, "requests") + 1; a["lastAt"] = nowMs();
    // what the app sent, in characters (the user sees it per app in Apps & usage)
    a["sentChars"] = safeCount(a, "sentChars") + (long long)(body.contains("messages") ? body["messages"].dump().size() : 0);
    json& u = m_usage["connectors"][j->connector];
    if (!u.is_object()) u = json::object();
    u["requests"] = safeCount(u, "requests") + 1; u["lastAt"] = nowMs();
    saveUsage();
    post([this, j, body] { runChat(j, body); });
    trimJobs();
    return json({{"ok", true}, {"jobId", j->id}, {"watchId", j->watch}, {"model", j->model}, {"modelName", j->modelName}, {"connector", j->connector},
                 {"connectorName", j->connectorName}, {"privacy", j->privacy}});
}
void AiGatewayCoreImpl::runChat(std::shared_ptr<Job> j, json body) {
    json c;
    { std::lock_guard<std::recursive_mutex> lk(m_mtx); c = connectorById(j->connector); if (j->state != "running") return; }
    if (c.is_null()) { finishJob(j, "error", "the connector was removed"); return; }
    if (j->viaModule) { runModuleChat(j, body); return; }
    // the connector was edited after this answer was routed: its tier was decided for the old address,
    // and the key belongs to the new one (AG-R3-11)
    if (trimSlash(jstr(c, "baseUrl")) != j->baseUrl || jstr(c, "apiKey") != j->apiKey) { finishJob(j, "error", "the connector changed while this answer was starting - ask again"); return; }
    QNetworkRequest rq(QUrl(QString::fromStdString(j->baseUrl + "/chat/completions")));
    rq.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);   // a redirect would carry the key elsewhere (AG-7)
    rq.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    if (!j->apiKey.empty()) rq.setRawHeader("Authorization", QByteArray::fromStdString("Bearer " + j->apiKey));
    rq.setRawHeader("Accept", j->stream ? "text/event-stream" : "application/json");
    rq.setTransferTimeout(300000);   // no byte for 5 minutes: give up (a busy local model may queue requests)
    QNetworkReply* r = m_net->post(rq, QByteArray::fromStdString(body.dump()));
    { std::lock_guard<std::recursive_mutex> lk(m_mtx); j->reply = r; }
    // limits (AIGW-7): bytes on the wire, and the whole answer's time
    auto stopFor = [this, j, r](const std::string& why) {
        { std::lock_guard<std::recursive_mutex> lk(m_mtx); if (j->overLimit || j->reply != r) return; j->overLimit = true; j->limitError = why; }
        r->abort();
    };
    QObject::connect(r, &QNetworkReply::downloadProgress, m_anchor, [stopFor](qint64 got, qint64) { if (got > kMaxAnswerBody) stopFor("the answer is too large"); });
    QTimer::singleShot(kMaxJobMs, r, [stopFor] { stopFor("the answer took longer than 15 minutes"); });
    QObject::connect(r, &QNetworkReply::readyRead, m_anchor, [this, j, r] {
        const int status = r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (!j->stream || status >= 400) return;   // read whole at the end
        onChunk(j, r->readAll().toStdString());
    });
    QObject::connect(r, &QNetworkReply::finished, m_anchor, [this, j, r, body] {
        r->deleteLater();
        const int status = r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const std::string rest = r->readAll().toStdString();
        { std::lock_guard<std::recursive_mutex> lk(m_mtx); j->reply = nullptr; if (j->state != "running") return; }
        if (r->error() == QNetworkReply::OperationCanceledError) {
            std::string why; bool user = false;
            { std::lock_guard<std::recursive_mutex> lk(m_mtx); if (j->overLimit) why = j->limitError; user = j->userCancelled; }
            if (!why.empty()) finishJob(j, "error", why);
            else if (user) finishJob(j, "cancelled", "");
            else finishJob(j, "error", "no answer from the provider for 5 minutes (it may be busy)");   // Qt's transfer timeout
            return;
        }
        { std::lock_guard<std::recursive_mutex> lk(m_mtx); if (j->overLimit) { const std::string why = j->limitError; finishJob(j, "error", why); return; } }
        // an older server that refuses stream_options: try once more without it (usage is then unknown)
        // only when the refusal is about stream_options: any other 400 is the answer (AG-R4-M1)
        const std::string lrest = lowerStr(rest.substr(0, 4096));
        if ((status == 400 || status == 422) && j->usageAsked && j->text.empty() &&
            (lrest.find("stream_options") != std::string::npos || lrest.find("include_usage") != std::string::npos)) {
            j->usageAsked = false;
            json again = body;
            if (again.contains("stream_options") && again["stream_options"].is_object()) {
                again["stream_options"].erase("include_usage");
                if (again["stream_options"].empty()) again.erase("stream_options");
            }
            fprintf(stderr, "[aigw] %s refused stream_options (HTTP %d); retrying without\n", j->connector.c_str(), status);
            runChat(j, again);
            return;
        }
        if (status >= 400 || (r->error() != QNetworkReply::NoError && status == 0)) {
            std::string msg;
            try { const json e = json::parse(rest); if (e.contains("error")) msg = e["error"].is_object() ? jstr(e["error"], "message") : (e["error"].is_string() ? e["error"].get<std::string>() : ""); } catch (...) {}
            if (msg.empty()) msg = status ? "HTTP " + std::to_string(status) : r->errorString().toStdString();
            finishJob(j, "error", cleanError(msg, j->apiKey));
            return;
        }
        // a provider that answered with plain JSON (no stream, or tools)
        const std::string ctype = r->header(QNetworkRequest::ContentTypeHeader).toString().toStdString();
        if (!j->stream || ctype.find("application/json") != std::string::npos) {
            try {
                const json resp = json::parse(j->sseBuf + rest);
                std::lock_guard<std::recursive_mutex> lk(m_mtx);
                if (resp.contains("choices") && resp["choices"].is_array() && !resp["choices"].empty()) {
                    const json& msg = resp["choices"][0].contains("message") ? resp["choices"][0]["message"] : json();
                    if (resp["choices"][0].is_object() && resp["choices"][0].contains("finish_reason") && resp["choices"][0]["finish_reason"].is_string())
                        j->finishReason = resp["choices"][0]["finish_reason"].get<std::string>().substr(0, 32);
                    j->message = msg;
                    if (msg.contains("content") && msg["content"].is_string()) j->text = msg["content"].get<std::string>();
                }
                if (resp.contains("usage")) j->usage = cleanUsage(resp["usage"]);
                if (j->text.size() > kMaxAnswerText) { j->text.resize(kMaxAnswerText); finishJob(j, "error", "the answer is too large"); return; }
            } catch (...) { finishJob(j, "error", "the provider's answer wasn't valid JSON"); return; }
        } else {
            if (!rest.empty()) onChunk(j, rest);
            // a stream cut before its end is not a complete answer (AIGW-12)
            bool ended = false, over = false; std::string why;
            { std::lock_guard<std::recursive_mutex> lk(m_mtx); ended = j->sawEnd; over = j->overLimit; why = j->limitError; }
            if (over) { finishJob(j, "error", why); return; }
            if (!ended || r->error() != QNetworkReply::NoError) { finishJob(j, "error", "the answer was cut off (" + (r->error() != QNetworkReply::NoError ? r->errorString().toStdString() : std::string("no end of stream")) + ")"); return; }
        }
        finishJob(j, "done", "");
    });
}
// SSE: "data: {...}\n\n" lines; "data: [DONE]" ends it
void AiGatewayCoreImpl::onChunk(std::shared_ptr<Job> j, const std::string& data) {
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    if (j->overLimit || j->state != "running") return;
    j->sseBuf += data;
    std::string delta;
    size_t pos = 0, nl;
    // walk the lines with an offset and drop the consumed part once (not erase per line: O(n^2))
    while ((nl = j->sseBuf.find('\n', pos)) != std::string::npos) {
        std::string line = j->sseBuf.substr(pos, nl - pos);
        pos = nl + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!startsWith(line, "data:")) continue;
        std::string payload = line.substr(5);
        while (!payload.empty() && payload[0] == ' ') payload.erase(0, 1);
        if (payload == "[DONE]") { j->sawEnd = true; continue; }
        if (payload.empty()) continue;
        try {
            const json ev = json::parse(payload);
            if (ev.contains("choices") && ev["choices"].is_array() && !ev["choices"].empty()) {
                const json& ch = ev["choices"][0];
                if (ch.is_object() && ch.contains("delta") && ch["delta"].is_object() && ch["delta"].contains("content") && ch["delta"]["content"].is_string())
                    delta += ch["delta"]["content"].get<std::string>();
                if (ch.is_object() && ch.contains("finish_reason") && ch["finish_reason"].is_string()) { j->sawEnd = true; j->finishReason = ch["finish_reason"].get<std::string>().substr(0, 32); }
            }
            if (ev.contains("usage") && ev["usage"].is_object()) j->usage = cleanUsage(ev["usage"]);
        } catch (...) { /* a partial or foreign line */ }
    }
    j->sseBuf.erase(0, pos);
    if (j->sseBuf.size() > kMaxSseLine) { j->overLimit = true; j->limitError = "the provider sent an over-long line"; if (j->reply) j->reply->abort(); return; }
    if (delta.empty()) return;
    if (!j->firstTokenMs) j->firstTokenMs = nowMs();
    j->text += delta;
    j->pendingDelta += delta;
    if (j->text.size() > kMaxAnswerText) { j->overLimit = true; j->limitError = "the answer is too large"; if (j->reply) j->reply->abort(); return; }
    // updates at most every 100 ms: a token per event would flood the IPC
    if (nowMs() - j->lastEmitMs >= 100) {
        json up = {{"id", j->id}, {"state", "running"}, {"delta", j->pendingDelta}};
        j->pendingDelta.clear(); j->lastEmitMs = nowMs();
        notify(j, up);
    }
}
// call with m_mtx held. Finished jobs past an hour go; then, oldest first, until the count, the
// per-app count and the memory they hold are within bounds (S4). Running jobs are never touched.
void AiGatewayCoreImpl::trimJobs() {
    const long long now = nowMs();
    std::vector<std::shared_ptr<Job>> done;
    for (auto it = m_jobs.begin(); it != m_jobs.end();) {
        auto& j = it->second;
        if (j->state == "running") { ++it; continue; }
        if (now - j->finishedMs > kFinishedKeepMs) { it = m_jobs.erase(it); continue; }
        if (!j->keptBytes) {
            // the answer's message usually repeats its text (non-streamed answers, connector modules): its
            // content is counted once (0.2.10 review #2)
            size_t msg = j->message.is_null() ? 0 : j->message.dump().size();
            if (msg && j->message.is_object() && j->message.contains("content") && j->message["content"].is_string()
                && j->message["content"].get_ref<const std::string&>() == j->text)
                msg = msg > j->text.size() ? msg - j->text.size() : 0;
            j->keptBytes = 256 + j->text.size() + j->error.size() + msg
                           + (j->result.is_null() ? 0 : j->result.dump().size()) + (j->turn.is_null() ? 0 : j->turn.dump().size());
        }
        done.push_back(j);
        ++it;
    }
    std::sort(done.begin(), done.end(), [](const auto& a, const auto& b) { return a->finishedMs < b->finishedMs; });
    // per app, oldest first: each app within its own count and bytes
    std::map<std::string, std::vector<std::shared_ptr<Job>>> byApp;
    for (const auto& j : done) byApp[j->caller].push_back(j);
    struct Use { size_t n = 0, bytes = 0; };
    std::map<std::string, Use> use;
    size_t count = 0, total = 0;
    for (auto& kv : byApp) {
        auto& v = kv.second;
        Use u; for (const auto& j : v) { u.n++; u.bytes += j->keptBytes; }
        size_t at = 0;
        // an app's newest answer, under a minute old, is never taken here: it has to be readable right after
        // it finishes (the global limits below still bound memory) (0.2.10 review #2)
        const size_t keepNewest = (!v.empty() && now - v.back()->finishedMs < kFinishedMinKeepMs) ? 1 : 0;
        while (at + keepNewest < v.size() && (u.n > kMaxFinishedPerApp || u.bytes > kMaxFinishedBytesPerApp)) {
            m_jobs.erase(v[at]->id); u.n--; u.bytes -= v[at]->keptBytes; at++;
        }
        v.erase(v.begin(), v.begin() + at);
        use[kv.first] = u; count += u.n; total += u.bytes;
    }
    // over a global limit: take from the app holding the most, oldest first, so another app's flood can't
    // push out an answer that was just finished and not yet read; an app's only, fresh answer (under a
    // minute old) goes last (0.2.9 review #3)
    while (count > kMaxFinishedJobs || total > kMaxFinishedBytes) {
        // first choice: apps whose oldest kept answer isn't also their only, fresh one; if every app left
        // holds just a fresh answer, the hard limits still win (the biggest holder goes first)
        std::string pick;
        for (int pass = 0; pass < 2 && pick.empty(); pass++) {
            size_t most = 0;
            for (auto& kv : byApp) {
                auto& v = kv.second;
                if (v.empty()) continue;
                const bool freshOnly = v.size() == 1 && now - v.back()->finishedMs < kFinishedMinKeepMs;
                if (pass == 0 && freshOnly) continue;
                if (pick.empty() || use[kv.first].bytes > most) { most = use[kv.first].bytes; pick = kv.first; }
            }
        }
        if (pick.empty()) break;
        auto& v = byApp[pick];
        auto j = v.front(); v.erase(v.begin());
        m_jobs.erase(j->id);
        count--; total -= j->keptBytes; use[pick].n--; use[pick].bytes -= j->keptBytes;
    }
}
void AiGatewayCoreImpl::finishJob(std::shared_ptr<Job> j, const std::string& state, const std::string& error) {
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    if (j->state != "running") return;
    j->state = state; j->error = error; j->finishedMs = nowMs();
    trimJobs();
    // speed: time to first token, and generation tokens per second (from the provider's count, else ~4 chars a token)
    if (j->kind == "chat" && state == "done") {
        const long long first = j->firstTokenMs ? j->firstTokenMs : j->finishedMs;   // a whole answer at once: first token = the end
        long long tokens = safeCount(j->usage, "completion_tokens");
        const bool estimated = tokens == 0;
        if (estimated) tokens = std::max<long long>(1, (long long)j->text.size() / 4);
        const long long genMs = j->finishedMs - first;
        j->stats = {{"ttftMs", first - j->startedMs}, {"totalMs", j->finishedMs - j->startedMs}, {"completionTokens", tokens}, {"estimated", estimated}};
        // tokens/s only over a real streaming span (>= 50 ms; a one-shot answer has none)
        j->stats["tokensPerSec"] = (j->firstTokenMs && genMs >= 50 && tokens > 1) ? json(std::round(10.0 * (tokens - 1) * 1000.0 / genMs) / 10.0) : json();
        json& ms = m_usage["models"][j->model];
        if (!ms.is_object()) ms = json::object();
        ms["runs"] = safeCount(ms, "runs") + 1;
        ms["ttftSumMs"] = safeCount(ms, "ttftSumMs") + (first - j->startedMs);
        ms["lastTtftMs"] = first - j->startedMs;
        if (j->stats["tokensPerSec"].is_number()) {
            ms["tpsRuns"] = safeCount(ms, "tpsRuns") + 1;
            ms["tpsSumX10"] = safeCount(ms, "tpsSumX10") + (long long)std::llround(j->stats["tokensPerSec"].get<double>() * 10);
            ms["lastTps"] = j->stats["tokensPerSec"];
        }
        saveUsage();
    }
    if (j->kind == "chat" && state == "done" && j->usage.is_object()) {
        const long long pt = safeCount(j->usage, "prompt_tokens"), ct = safeCount(j->usage, "completion_tokens");
        for (json* u : {&m_usage["apps"][j->caller], &m_usage["connectors"][j->connector]}) {
            if (!u->is_object()) *u = json::object();
            (*u)["promptTokens"] = safeCount(*u, "promptTokens") + pt;
            (*u)["completionTokens"] = safeCount(*u, "completionTokens") + ct;
        }
        saveUsage();
    }
    if (!j->sessionId.empty()) {
        auto it = m_sessions.find(j->sessionId);
        if (it != m_sessions.end()) {
            auto& se = *it->second;
            if (se.jobId == j->id) se.jobId.clear();
            if (state == "done") {
                for (const auto& m : j->turn) se.history.push_back(m);
                json ans = j->message.is_object() ? j->message : json({{"role", "assistant"}, {"content", j->text}});
                se.history.push_back(ans);
                // the oldest go, never a tool result apart from its call, never the newest exchange (AG-R4-L3)
                const size_t start = historyStart(se.history, std::min(kSessionMaxChars, se.maxHistoryChars), kSessionMaxMessages, false);
                if (start > 0) se.history.erase(se.history.begin(), se.history.begin() + (std::ptrdiff_t)start);
            }
        }
    }
    json up = {{"id", j->id}, {"state", state}, {"text", j->text}};
    if (!j->sessionId.empty()) up["sessionId"] = j->sessionId;
    if (!j->pendingDelta.empty()) { up["delta"] = j->pendingDelta; j->pendingDelta.clear(); }
    if (!error.empty()) up["error"] = error;
    if (!j->usage.is_null()) up["usage"] = j->usage;
    if (!j->message.is_null()) up["message"] = j->message;
    if (!j->result.is_null()) up["result"] = j->result;
    up["model"] = j->model; up["connector"] = j->connector; up["privacy"] = j->privacy;
    if (state == "done") {
        // the provider's reason, as it gave it; a tool-call message without one is a tool call
        std::string fr = j->finishReason;
        if (fr.empty()) fr = (j->message.is_object() && j->message.contains("tool_calls") && j->message["tool_calls"].is_array() && !j->message["tool_calls"].empty()) ? "tool_calls" : "stop";
        up["finishReason"] = fr;
    }
    if (!j->stats.is_null()) up["stats"] = j->stats;
    notify(j, up);
}
void AiGatewayCoreImpl::notify(std::shared_ptr<Job> j, json update) {
    if (j->sink) { try { j->sink(update); } catch (...) {} }
    // the event is visible to every module: only the public watch id and the state, never the text,
    // the job id or a session id (AIGW-3). The app that started the job reads it with job(jobId).
    json pub = {{"id", j->watch}, {"state", update.value("state", "running")}};
    jobUpdate(j->watch, pub.dump());
}
// ── sessions (ADR 0002) ───────────────────────────────────────────────────────────
void AiGatewayCoreImpl::expireSessions() {
    for (auto it = m_sessions.begin(); it != m_sessions.end();) {
        if (it->second->jobId.empty() && nowMs() - it->second->lastUsedMs > kSessionIdleMs) it = m_sessions.erase(it); else ++it;
    }
}
std::string AiGatewayCoreImpl::openSession(std::string caller, std::string sessionJson) {
    if (anonymousCaller()) return anonymousError();
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    json in;
    try { in = json::parse(sessionJson); } catch (...) { return json({{"ok", false}, {"error", "the session isn't JSON"}}).dump(); }
    if (!in.is_object()) return json({{"ok", false}, {"error", "the session must be an object"}}).dump();
    expireSessions();
    if (m_sessions.size() >= kMaxSessions) return json({{"ok", false}, {"error", "too many open sessions - close some in AI Gateway"}, {"code", "busy"}}).dump();
    // one app can't take every session (AG-R2-4), sessions the view opened for an app's intent
    // included: those count for the app that asked (S4). Only the view's own are exempt.
    if (!(viewCaller() && appName(caller) == "ai_gateway")) {   // a module merely named ai_gateway is capped (0.2.9 review #1)
        const std::string me = appName(caller);
        size_t mine = 0;
        for (const auto& kv : m_sessions) if (kv.second->caller == me) mine++;
        if (mine >= kMaxSessionsPerApp) return json({{"ok", false}, {"error", "this app has " + std::to_string(kMaxSessionsPerApp) + " sessions open already - close one first"}, {"code", "busy"}}).dump();
    }
    std::string minPrivacy = jstr(m_settings, "minPrivacy", "standard");
    const std::string asked = jstr(in, "minPrivacy");
    if (!asked.empty()) {
        if (tierRank(asked) < 0) return json({{"ok", false}, {"error", "minPrivacy must be one of standard, no-retention, tee, tee-e2ee, local"}}).dump();
        if (tierRank(asked) > tierRank(minPrivacy)) minPrivacy = asked;
    }
    // pick the model now, with the same rules as chat(), so the session reports what it will use
    std::string want = jstr(in, "model");
    if (want.empty() || want == "default") want = jstr(m_settings, "defaultModel");
    json pick;
    const json all = modelsJson();
    for (const auto& m : all) if (m.value("privacyRank", -1) >= tierRank(minPrivacy) && !want.empty() && (jstr(m, "id") == want || jstr(m, "model") == want)) { pick = m; break; }
    if (pick.is_null()) for (const auto& m : all) if (m.value("privacyRank", -1) >= tierRank(minPrivacy) && (pick.is_null() || m.value("privacyRank", -1) > pick.value("privacyRank", -1))) pick = m;
    if (pick.is_null()) return json({{"ok", false}, {"error", all.empty() ? "no AI connector is set up yet - add one in AI Gateway" : "no available model meets the required privacy (" + minPrivacy + ")"}}).dump();
    auto se = std::make_shared<Session>();
    se->id = "ses-" + randomHex(16);   // also the capability: only the app that got the answer knows it
    se->caller = appName(caller);
    se->forIntent = viewCaller();   // the view opens sessions only for an intent's requester (ai.session)
    se->title = jstr(in, "title").substr(0, 200);
    se->model = jstr(pick, "id"); se->minPrivacy = minPrivacy;
    se->system = jstr(in, "system"); se->document = jstr(in, "document");
    if (se->document.size() > 1000000 || se->system.size() > 100000) return json({{"ok", false}, {"error", "the document (1 MB) or system prompt (100 KB) is too long"}}).dump();
    se->createdMs = se->lastUsedMs = nowMs();
    m_sessions[se->id] = se;
    const json pc = connectorById(jstr(pick, "connector"));
    return json({{"ok", true}, {"sessionId", se->id}, {"model", se->model}, {"modelName", jstr(pick, "name", jstr(pick, "model"))}, {"privacy", jstr(pick, "privacy")},
                 {"connector", jstr(pick, "connector")}, {"connectorName", jstr(pc, "name", jstr(pick, "connector"))}}).dump();
}
std::string AiGatewayCoreImpl::sessionChat(std::string sessionId, std::string turnJson) {
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    expireSessions();
    auto it = m_sessions.find(sessionId);
    // the id is a capability, and only its owner's modules (or the AI Gateway app) may use it (AG-R2-5,
    // AG-R3-1); an app the runtime can't name never owns one
    if (it == m_sessions.end() || (!viewCaller() && (anonymousCaller() || !mayUseSession(*it->second, appName(""), true))))
        return json({{"ok", false}, {"error", "no such session (it was closed, expired, or AI Gateway restarted)"}, {"code", "no_session"}}).dump();
    auto se = it->second;
    if (!se->jobId.empty()) return json({{"ok", false}, {"error", "the session is still answering"}, {"code", "busy"}}).dump();
    json in;
    try { in = json::parse(turnJson); } catch (...) { return json({{"ok", false}, {"error", "the turn isn't JSON"}}).dump(); }
    if (!in.is_object()) return json({{"ok", false}, {"error", "the turn must be an object"}}).dump();
    if (turnJson.size() > kMaxTurnBytes + 1000000) return json({{"ok", false}, {"error", "the turn is too large"}}).dump();
    json turn = json::array();
    if (in.contains("messages")) {
        if (!in["messages"].is_array()) return json({{"ok", false}, {"error", "messages must be a list"}}).dump();
        for (const auto& m : in["messages"]) {
            if (!m.is_object() || jstr(m, "role").empty()) return json({{"ok", false}, {"error", "every message needs a role"}}).dump();
            if (jstr(m, "role") == "system") return json({{"ok", false}, {"error", "system messages belong in the session's system"}}).dump();
            turn.push_back(m);
        }
    }
    if (in.contains("message") && in["message"].is_string() && !in["message"].get<std::string>().empty()) turn.push_back({{"role", "user"}, {"content", in["message"]}});
    if (in.contains("document")) { if (!in["document"].is_string() || in["document"].get<std::string>().size() > 1000000) return json({{"ok", false}, {"error", "document must be text, at most 1 MB"}}).dump(); se->document = in["document"]; }
    if (turn.empty()) return json({{"ok", false}, {"error", "a turn needs a message"}}).dump();
    // context: text for THIS call only (fresh app state); never kept in the history
    std::string context;
    if (in.contains("context")) {
        if (!in["context"].is_string() || in["context"].get<std::string>().size() > 262144) return json({{"ok", false}, {"error", "context must be text, at most 256 KB"}}).dump();
        context = in["context"];
    }
    // the app's history policy: how much history to keep (and send), and a fresh start
    if (in.contains("historyChars")) {
        if (!in["historyChars"].is_number_integer() || in["historyChars"].get<long long>() < 0 || in["historyChars"].get<long long>() > (long long)kSessionMaxChars)
            return json({{"ok", false}, {"error", "historyChars must be 0-400000"}}).dump();
        se->maxHistoryChars = (size_t)in["historyChars"].get<long long>();
    }
    if (in.contains("resetHistory") && in["resetHistory"].is_boolean() && in["resetHistory"].get<bool>()) se->history = json::array();
    if (turn.dump().size() + context.size() > kMaxTurnBytes) return json({{"ok", false}, {"error", "the message is too large (1 MB at most)"}}).dump();
    // what the model sees: the system prompt, the latest document, the history, the new turn
    json msgs = json::array();
    std::string sys = se->system;
    if (!se->document.empty()) sys += (sys.empty() ? "" : "\n\n") + std::string("The document (latest version):\n<<<\n") + se->document + "\n>>>";
    if (!sys.empty()) msgs.push_back({{"role", "system"}, {"content", sys}});
    // history that fits: the session's limit, and the model's context window where known (~3 chars a token,
    // leaving room for the system prompt, the context, the turn and the answer); the oldest goes first
    size_t budget = std::min(kSessionMaxChars, se->maxHistoryChars);
    for (const auto& m : modelsJson()) if (jstr(m, "id") == se->model && m.value("contextTokens", json()).is_number_integer()) {
        const long long win = m["contextTokens"].get<long long>() * 3, used = (long long)(sys.size() + context.size() + turn.dump().size()) + 4096 * 3;
        budget = std::min<size_t>(budget, win > used ? (size_t)((win - used) * 0.9) : 0);
    }
    // the same rule as what is kept: a tool result is never sent apart from its call (AG-R4-L3)
    const size_t first = historyStart(se->history, budget, (size_t)-1, true);
    for (size_t i = first; i < se->history.size(); i++) msgs.push_back(se->history[i]);
    if (!context.empty()) msgs.push_back({{"role", "system"}, {"content", "Current state (for this request only):\n" + context}});
    for (const auto& m : turn) msgs.push_back(m);
    json req = {{"model", se->model}, {"minPrivacy", se->minPrivacy}, {"messages", msgs}};
    if (in.contains("temperature") && in["temperature"].is_number()) req["temperature"] = in["temperature"];
    if (in.contains("maxTokens") && in["maxTokens"].is_number_integer()) req["max_tokens"] = in["maxTokens"];
    if (in.contains("responseFormat")) req["responseFormat"] = in["responseFormat"];
    if (in.contains("tools")) {
        if (!in["tools"].is_array() || in["tools"].dump().size() > 65536) return json({{"ok", false}, {"error", "tools must be a list (64 KB at most)"}}).dump();
        req["tools"] = in["tools"];
        if (in.contains("toolChoice")) req["tool_choice"] = in["toolChoice"];
    }
    json r = startChat(se->caller, req, nullptr);
    if (!r.value("ok", false)) return r.dump();
    auto jt = m_jobs.find(jstr(r, "jobId"));
    if (jt != m_jobs.end()) { jt->second->sessionId = se->id; jt->second->turn = turn; }
    se->jobId = jstr(r, "jobId"); se->lastUsedMs = nowMs();
    se->sentChars += (long long)msgs.dump().size();
    r["sessionId"] = se->id;
    return r.dump();
}
std::string AiGatewayCoreImpl::sessions() {
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    expireSessions();
    json out = json::array();
    // the view lists every session (the user's overview); an app only its own; an app the runtime
    // can't name none (AG-R3-3)
    const bool all = viewCaller();
    if (!all && anonymousCaller()) return out.dump();
    const std::string me = all ? std::string() : appName("");
    for (const auto& [id, se] : m_sessions)
        if (all || mayUseSession(*se, me, false)) out.push_back({{"handle", id.substr(0, 12)}, {"caller", se->caller}, {"title", se->title}, {"model", se->model}, {"minPrivacy", se->minPrivacy},
                       {"turns", se->history.size() / 2}, {"documentChars", se->document.size()}, {"sentChars", se->sentChars}, {"createdAt", se->createdMs},
                       {"lastUsedAt", se->lastUsedMs}, {"busy", !se->jobId.empty()}});
    return out.dump();
}
std::string AiGatewayCoreImpl::closeSession(std::string sessionId) {
    std::string running;
    {
        std::lock_guard<std::recursive_mutex> lk(m_mtx);
        // the full id (the app that owns it) or the short handle sessions() shows (the user's End button);
        // a handle can only end a session, never read or continue it (AIGW-2)
        // a handle only from the view: an app needs the full id of a session that is its own
        const bool view = viewCaller();
        auto it = m_sessions.find(sessionId);
        if (it == m_sessions.end() && view && sessionId.size() == 12 && startsWith(sessionId, "ses-"))
            for (auto i2 = m_sessions.begin(); i2 != m_sessions.end(); ++i2) if (startsWith(i2->first, sessionId)) { it = i2; break; }
        if (it == m_sessions.end() || (!view && (anonymousCaller() || !mayUseSession(*it->second, appName(""), false)))) return json({{"ok", false}, {"error", "no such session"}}).dump();
        running = it->second->jobId;
        m_sessions.erase(it);
    }
    if (!running.empty()) cancelJob(running);
    return json({{"ok", true}}).dump();
}
std::string AiGatewayCoreImpl::job(std::string jobId) {
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    auto it = m_jobs.find(jobId);
    if (it == m_jobs.end()) return json({{"ok", false}, {"error", "no such job"}}).dump();
    const auto& j = it->second;
    json o = {{"ok", true}, {"id", j->id}, {"kind", j->kind}, {"state", j->state}, {"text", j->text}, {"model", j->model}, {"connector", j->connector},
              {"privacy", j->privacy}, {"caller", j->caller}, {"error", j->error}, {"startedAt", j->startedMs}};
    addDisplay(o, *j);
    if (!j->usage.is_null()) o["usage"] = j->usage;
    if (!j->message.is_null()) o["message"] = j->message;
    if (!j->result.is_null()) o["result"] = j->result;
    if (!j->stats.is_null()) o["stats"] = j->stats;
    if (j->state == "done") o["finishReason"] = j->finishReason.empty() ? std::string(j->message.is_object() && j->message.contains("tool_calls") ? "tool_calls" : "stop") : j->finishReason;
    return o.dump();
}
std::string AiGatewayCoreImpl::jobDelta(std::string jobId, std::string sinceChars) {
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    auto it = m_jobs.find(jobId);
    if (it == m_jobs.end()) return json({{"ok", false}, {"error", "no such job"}}).dump();
    const auto& j = it->second;
    size_t since = 0;
    try { const long long v = std::stoll(sinceChars.empty() ? "0" : sinceChars); since = v > 0 ? (size_t)v : 0; } catch (...) { since = 0; }
    if (since > j->text.size()) since = j->text.size();
    // never cut a UTF-8 character in half: step back to the start of the character
    while (since > 0 && since < j->text.size() && (static_cast<unsigned char>(j->text[since]) & 0xC0) == 0x80) since--;
    json o = {{"ok", true}, {"id", j->id}, {"state", j->state}, {"done", j->state != "running"}, {"offset", since},
              {"delta", j->text.substr(since)}, {"length", j->text.size()}, {"model", j->model}, {"connector", j->connector}, {"privacy", j->privacy}};
    addDisplay(o, *j);
    if (!j->error.empty()) o["error"] = j->error;
    if (!j->usage.is_null()) o["usage"] = j->usage;
    if (!j->stats.is_null()) o["stats"] = j->stats;
    if (!j->message.is_null()) o["message"] = j->message;
    return o.dump();
}
void AiGatewayCoreImpl::cancelJob(const std::string& id) {
    std::shared_ptr<Job> j;
    { std::lock_guard<std::recursive_mutex> lk(m_mtx); auto it = m_jobs.find(id); if (it == m_jobs.end()) return; j = it->second; j->userCancelled = true; }
    post([this, j] {
        QNetworkReply* r = nullptr;
        { std::lock_guard<std::recursive_mutex> lk(m_mtx); r = j->reply; }
        if (r) r->abort();
        std::string mj;
        { std::lock_guard<std::recursive_mutex> lk(m_mtx); mj = j->moduleJob; }
        if (!mj.empty()) moduleCall(j->connector, "cancel", mj, [](const json&) {});
        finishJob(j, "cancelled", "");
    });
}
std::string AiGatewayCoreImpl::cancel(std::string jobId) {
    { std::lock_guard<std::recursive_mutex> lk(m_mtx); if (!m_jobs.count(jobId)) return json({{"ok", false}, {"error", "no such job"}}).dump(); }
    cancelJob(jobId);
    return json({{"ok", true}}).dump();
}

// ── settings, usage, local endpoint ─────────────────────────────────────────────────
std::string AiGatewayCoreImpl::settings() {
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    // an app needs no more than the user's privacy floor and default model (instructions are the user's)
    if (!viewCaller()) return json({{"defaultModel", m_settings.value("defaultModel", json())}, {"minPrivacy", m_settings.value("minPrivacy", json())}}).dump();
    json s = m_settings;
    s["server"].erase("token");   // serverInfo() gives it to the view
    s["server"].erase("apps");    // endpointApps() lists them, without their tokens
    return s.dump();
}
std::string AiGatewayCoreImpl::setSettings(std::string settingsJson) {
    if (!viewCaller()) return denied();
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    json in;
    try { in = json::parse(settingsJson); } catch (...) { return json({{"ok", false}, {"error", "not JSON"}}).dump(); }
    if (!in.is_object()) return json({{"ok", false}, {"error", "expected an object"}}).dump();
    // every field is checked into a copy first; nothing changes unless all of them are valid (S6)
    json next = m_settings;
    if (in.contains("minPrivacy")) {
        if (!in["minPrivacy"].is_string() || tierRank(in["minPrivacy"]) < 0) return json({{"ok", false}, {"error", "unknown privacy tier"}}).dump();
        next["minPrivacy"] = in["minPrivacy"];
    }
    if (in.contains("defaultModel") && in["defaultModel"].is_string()) next["defaultModel"] = in["defaultModel"];
    // models the user pinned to the top of every picker: ids ("connector/model"), at most 200
    if (in.contains("pinnedModels")) {
        if (!in["pinnedModels"].is_array() || in["pinnedModels"].size() > 200) return json({{"ok", false}, {"error", "pinnedModels must be a list of up to 200 model ids"}}).dump();
        json pins = json::array();
        for (const auto& v : in["pinnedModels"]) if (v.is_string() && !v.get<std::string>().empty() && v.get<std::string>().size() <= 256) pins.push_back(v);
        next["pinnedModels"] = pins;
    }
    // the user's own instructions: {global?: text, apps?: {caller: text}}; "" removes one (merged, not replaced)
    if (in.contains("instructions")) {
        const json& ins = in["instructions"];
        if (!ins.is_object()) return json({{"ok", false}, {"error", "instructions must be {global, apps: {app: text}}"}}).dump();
        json& cur = next["instructions"];
        if (!cur.is_object()) cur = {{"global", ""}, {"apps", json::object()}};
        if (ins.contains("global")) {
            if (!ins["global"].is_string() || ins["global"].get<std::string>().size() > kMaxInstructionChars) return json({{"ok", false}, {"error", "instructions.global must be text (8000 characters at most)"}}).dump();
            cur["global"] = ins["global"];
        }
        if (ins.contains("apps")) {
            if (!ins["apps"].is_object()) return json({{"ok", false}, {"error", "instructions.apps must be {app: text}"}}).dump();
            for (auto it = ins["apps"].begin(); it != ins["apps"].end(); ++it) {
                if (!it.value().is_string() || it.value().get<std::string>().size() > kMaxInstructionChars || it.key().empty() || it.key().size() > 64)
                    return json({{"ok", false}, {"error", "each app's instructions must be text (8000 characters at most)"}}).dump();
                if (it.value().get<std::string>().empty()) cur["apps"].erase(it.key());
                else if (cur["apps"].size() < 100 || cur["apps"].contains(it.key())) cur["apps"][it.key()] = it.value();
            }
        }
    }
    // the user read the warning about remote (non-local) providers; the view shows them only after that
    if (in.contains("remoteAcknowledged")) {
        if (!in["remoteAcknowledged"].is_boolean()) return json({{"ok", false}, {"error", "remoteAcknowledged must be true or false"}}).dump();
        next["remoteAcknowledged"] = in["remoteAcknowledged"];
    }
    if (in.contains("server") && in["server"].is_object()) {
        const json& s = in["server"];
        if (s.contains("enabled") && s["enabled"].is_boolean()) next["server"]["enabled"] = s["enabled"];
        if (s.contains("port") && s["port"].is_number_integer()) {
            const int p = s["port"];
            if (p < 1024 || p > 65535) return json({{"ok", false}, {"error", "the port must be 1024-65535"}}).dump();
            next["server"]["port"] = p;
        }
    }
    m_settings = next;
    saveSettings();
    post([this] { applyServer(); });
    return json({{"ok", true}, {"settings", json::parse(settings())}}).dump();
}
std::string AiGatewayCoreImpl::usage() {
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    if (viewCaller()) return m_usage.dump();
    // an app sees its own usage only; apps the runtime can't name share one entry, so they see none (AG-R3-3)
    if (anonymousCaller()) return json({{"apps", json::object()}}).dump();
    const std::string me = appName("");
    json apps = json::object();
    if (m_usage.contains("apps") && m_usage["apps"].is_object() && m_usage["apps"].contains(me)) apps[me] = m_usage["apps"][me];
    return json({{"apps", apps}}).dump();
}
// The app a local-endpoint token belongs to. Every token is compared, in constant time, whatever
// matched before: how long the check takes says nothing about which token (or how much of one) is right.
std::string AiGatewayCoreImpl::serverTokenApp(const std::string& bearer) {
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    if (bearer.empty() || bearer.size() > 256) return "";
    expireEndpointApps();
    json& sv = m_settings["server"];
    std::string found;
    if (sameToken(jstr(sv, "token"), bearer)) found = kSharedTokenApp;
    if (sv.contains("apps") && sv["apps"].is_object())
        for (auto it = sv["apps"].begin(); it != sv["apps"].end(); ++it) {
            const bool match = it.value().is_object() && jstr(it.value(), "state") == "approved" && sameToken(jstr(it.value(), "token"), bearer);
            if (match && found.empty()) found = it.key();
        }
    if (!found.empty() && found != kSharedTokenApp) {
        const long long now = nowMs();
        m_endpointLastUsed[found] = now;
        // saved (at most hourly): what the 90-day expiry counts from, also across restarts
        json& e = sv["apps"][found];
        if (now - jll(e, "lastUsedAt") > kLastUsedSaveMs) { e["lastUsedAt"] = now; saveSettings(); }
    }
    return found;
}
// m_mtx held. Approvals not used for 90 days (since the last request, or since the user allowed the app)
// are dropped: the token stops working, its connections close, and the app asks again (ADR 0005).
void AiGatewayCoreImpl::expireEndpointApps() {
    json& sv = m_settings["server"];
    if (!sv.contains("apps") || !sv["apps"].is_object()) return;
    const long long now = nowMs();
    std::vector<std::string> gone;
    for (auto it = sv["apps"].begin(); it != sv["apps"].end(); ++it) {
        const json& e = it.value();
        if (jstr(e, "state") != "approved") continue;
        const auto lu = m_endpointLastUsed.find(it.key());
        const long long last = std::max({jll(e, "lastUsedAt"), jll(e, "decidedAt"), lu == m_endpointLastUsed.end() ? 0LL : lu->second});
        if (now - last > kEndpointExpiryMs) gone.push_back(it.key());
    }
    if (gone.empty()) return;
    for (const auto& app : gone) { sv["apps"].erase(app); m_endpointLastUsed.erase(app); dropEndpointApp(app); }
    saveSettings();
}
// Close what a token opened, once the token stopped working. m_server is created and deleted only on
// the module thread, where this runs, so it stays valid without the lock; the sockets' disconnected
// handlers (which cancel answers and take the lock) run with it released (S3).
void AiGatewayCoreImpl::dropEndpointApp(const std::string& app) {
    post([this, app] {
        aigw::LocalServer* srv;
        { std::lock_guard<std::recursive_mutex> lk(m_mtx); srv = m_server; }
        if (srv) srv->dropApp(app);
    });
}
// Runs on the module thread only (via post), the only thread that creates or deletes m_server.
// serverInfo() reads m_server/m_serverError under m_mtx from the IPC thread, so every change to
// them is made under the lock, and a server is deleted only after it has been taken out under the
// lock, with the lock released: ~LocalServer aborts sockets, and nothing it triggers may run while
// we hold m_mtx (S3).
void AiGatewayCoreImpl::applyServer() {
    bool on; int port; aigw::LocalServer* cur;
    { std::lock_guard<std::recursive_mutex> lk(m_mtx); on = m_settings["server"].value("enabled", false); port = m_settings["server"].value("port", 11500); cur = m_server; }
    if (on && cur && cur->port() == port) return;   // cur can't go away: only this thread deletes it
    aigw::LocalServer* old = nullptr;
    { std::lock_guard<std::recursive_mutex> lk(m_mtx); old = m_server; m_server = nullptr; if (!on) m_serverError.clear(); }
    delete old;
    if (!on) return;
    auto* s = new aigw::LocalServer(this, m_anchor);
    std::string err;
    if (!s->start(port, err)) { delete s; std::lock_guard<std::recursive_mutex> lk(m_mtx); m_serverError = err; return; }
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    m_server = s;
    m_serverError.clear();
}
std::string AiGatewayCoreImpl::serverInfo() {
    if (!viewCaller()) return denied();
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    const int port = m_settings["server"].value("port", 11500);
    return json({{"running", m_server != nullptr}, {"enabled", m_settings["server"].value("enabled", false)}, {"port", port},
                 {"url", "http://127.0.0.1:" + std::to_string(port) + "/v1"}, {"token", jstr(m_settings["server"], "token")}, {"error", m_serverError}}).dump();
}
std::string AiGatewayCoreImpl::rotateServerToken() {
    if (!viewCaller()) return denied();
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    m_settings["server"]["token"] = "aigw-" + randomHex(20);
    saveSettings();
    dropEndpointApp(kSharedTokenApp);
    return json({{"ok", true}, {"token", m_settings["server"]["token"]}}).dump();
}

// ── the local endpoint for apps (ADR 0005) ──────────────────────────────────────────────
// An app's agent loop (an OpenAI client inside the app) asks for the endpoint with localEndpoint(reason).
// The user decides in AI Gateway; an allowed app gets a token of its own, so its requests count as the app
// (usage, caps, the user's instructions for it) and the user can take that one token away.
std::string AiGatewayCoreImpl::localEndpoint(std::string reason) {
    if (viewCaller()) return json({{"ok", false}, {"code", "not_an_app"}, {"error", "the AI Gateway app reads the endpoint with serverInfo()"}}).dump();
    if (anonymousCaller()) return anonymousError();
    const std::string app = appName("");
    if (!endpointAppNameOk(app)) return json({{"ok", false}, {"code", "not_an_app"}, {"error", "this module name can't have the local endpoint"}}).dump();
    const std::string why = cleanReason(reason);
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    expireEndpointApps();
    json& sv = m_settings["server"];
    if (!sv.contains("apps") || !sv["apps"].is_object()) sv["apps"] = json::object();
    json& apps = sv["apps"];
    const bool reasked = apps.contains(app) && jstr(apps[app], "state") == "pending" && !askingNow(apps[app]);
    if (!apps.contains(app) || reasked) {
        // at most kMaxEndpointPending apps ask at once; answered apps are counted apart and never fill this
        size_t asking = 0;
        for (const auto& v : apps) if (askingNow(v)) asking++;
        if (asking >= kMaxEndpointPending) {
            m_endpointRefusedCount++;
            if (m_endpointRefused.size() < kMaxRefusedTracked) m_endpointRefused.insert(app);
            return json({{"ok", false}, {"code", "too_many_requests"},
                         {"error", std::to_string(kMaxEndpointPending) + " apps are already waiting for the user's answer in AI Gateway - call again later"}}).dump();
        }
        if (reasked) { apps[app]["requestedAt"] = nowMs(); apps[app]["reason"] = why; }
        else apps[app] = {{"state", "pending"}, {"reason", why}, {"requestedAt", nowMs()}, {"decidedAt", 0}};
        m_endpointRefused.erase(app);
        saveSettings();
    }
    json& e = apps[app];
    const std::string state = jstr(e, "state");
    if (state == "pending") {
        // the user hasn't answered yet: the reason shown is the first one; a later call doesn't replace it
        // (what the user is reading can't change under them)
        return json({{"ok", false}, {"code", "needs_approval"}, {"error", "the user is asked in AI Gateway to allow " + app + " to use the local endpoint - call again later"}}).dump();
    }
    if (state != "approved") return json({{"ok", false}, {"code", "denied"}, {"error", "the user didn't allow " + app + " to use the local endpoint"}}).dump();
    if (!sv.value("enabled", false)) return json({{"ok", false}, {"code", "endpoint_off"}, {"error", "the local endpoint is off - the user can turn it on in AI Gateway -> Settings -> Local endpoint"}}).dump();
    if (!m_server) {
        if (!m_serverError.empty()) return json({{"ok", false}, {"code", "endpoint_error"}, {"error", m_serverError}}).dump();
        return json({{"ok", false}, {"code", "starting"}, {"error", "the local endpoint is starting - call again in a moment"}}).dump();
    }
    const int port = sv.value("port", 11500);
    return json({{"ok", true}, {"url", "http://127.0.0.1:" + std::to_string(port) + "/v1"}, {"token", jstr(e, "token")}, {"app", app}}).dump();
}
// For the view: the apps sorted by name (a stable list: an entry never moves when another changes state),
// and "next", the request the banner shows: the OLDEST one still asking (a newer request can't take its
// place). "refused" counts the apps that couldn't ask this run because kMaxEndpointPending were waiting.
std::string AiGatewayCoreImpl::endpointApps() {
    if (!viewCaller()) return denied();
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    expireEndpointApps();
    const json& sv = m_settings["server"];
    json out = json::array();
    json next = nullptr;
    if (sv.contains("apps") && sv["apps"].is_object())
        for (auto it = sv["apps"].begin(); it != sv["apps"].end(); ++it) {   // nlohmann objects iterate in key order
            const json& v = it.value();
            const auto lu = m_endpointLastUsed.find(it.key());
            const long long last = lu != m_endpointLastUsed.end() ? lu->second : jll(v, "lastUsedAt");
            json row = {{"app", it.key()}, {"state", jstr(v, "state")}, {"reason", jstr(v, "reason")},
                        {"requestedAt", jll(v, "requestedAt")}, {"decidedAt", jll(v, "decidedAt")},
                        {"lastUsedAt", last > 0 ? json(last) : json(nullptr)}, {"asking", askingNow(v)}};
            if (!jstr(v, "reask").empty()) row["reask"] = jstr(v, "reask");
            if (askingNow(v) && (next.is_null() || row["requestedAt"].get<long long>() < next["requestedAt"].get<long long>())) next = row;
            out.push_back(row);
        }
    size_t asking = 0;
    for (const auto& r : out) if (r["asking"].get<bool>()) asking++;
    return json({{"ok", true}, {"apps", out}, {"next", next}, {"asking", asking}, {"maxAsking", kMaxEndpointPending},
                 {"refused", m_endpointRefused.size()}, {"refusedCalls", m_endpointRefusedCount}}).dump();
}
// The user's answer. requestedAt is the request the user saw (endpointApps' requestedAt, as a string):
// when the entry changed since (revoked and asked again), nothing is decided and the code is "changed".
std::string AiGatewayCoreImpl::decideEndpointApp(std::string app, std::string decision, std::string requestedAt) {
    if (!viewCaller()) return denied();
    if (decision != "allow" && decision != "deny") return json({{"ok", false}, {"code", "bad_decision"}, {"error", "decision must be allow or deny"}}).dump();
    long long shown = -1;
    if (!requestedAt.empty() && requestedAt.size() <= 20 && std::all_of(requestedAt.begin(), requestedAt.end(), [](unsigned char c) { return std::isdigit(c); }))
        try { shown = std::stoll(requestedAt); } catch (...) { shown = -1; }
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    expireEndpointApps();
    json& sv = m_settings["server"];
    if (!sv.contains("apps") || !sv["apps"].is_object() || !sv["apps"].contains(app)) return json({{"ok", false}, {"code", "no_such_app"}, {"error", "no such app"}}).dump();
    json& apps = sv["apps"];
    if (shown < 0 || jll(apps[app], "requestedAt") != shown)
        return json({{"ok", false}, {"code", "changed"}, {"error", app + "'s request changed since it was shown - look at it again"}}).dump();
    const std::string before = jstr(apps[app], "state");
    if (decision == "allow" && before != "approved") {
        // allowed apps are capped (the oldest denied entry makes room below, an allowed one never does)
        size_t allowed = 0;
        for (auto it = apps.begin(); it != apps.end(); ++it) if (it.key() != app && jstr(it.value(), "state") == "approved") allowed++;
        if (allowed >= kMaxEndpointRemembered)
            return json({{"ok", false}, {"code", "too_many_apps"}, {"error", std::to_string(kMaxEndpointRemembered) + " apps are allowed already - revoke one first"}}).dump();
    }
    json& e = apps[app];
    e["decidedAt"] = nowMs();
    e.erase("reask");
    bool started = false;
    if (decision == "allow") {
        if (jstr(e, "state") != "approved" || jstr(e, "token").size() < kMinAppTokenChars) e["token"] = "aigw-app-" + randomHex(24);
        e["state"] = "approved";
        // the user allowed an app to use the endpoint: it runs (documented in the README / ADR 0005)
        if (!sv.value("enabled", false)) { sv["enabled"] = true; started = true; }
    } else {
        e["state"] = "denied";
        e.erase("token");
    }
    // at most kMaxEndpointRemembered answered entries: the oldest denied ones go (they may ask again)
    for (;;) {
        size_t answered = 0; std::string oldest; long long oldestAt = 0;
        for (auto it = apps.begin(); it != apps.end(); ++it) {
            if (askingNow(it.value())) continue;
            answered++;
            if (jstr(it.value(), "state") == "denied" && it.key() != app && (oldest.empty() || jll(it.value(), "decidedAt") < oldestAt)) { oldest = it.key(); oldestAt = jll(it.value(), "decidedAt"); }
        }
        if (answered <= kMaxEndpointRemembered) break;
        if (oldest.empty()) { if (decision == "deny") apps.erase(app); break; }   // only allowed apps besides it: it isn't kept
        apps.erase(oldest);
    }
    saveSettings();
    if (started) post([this] { applyServer(); });
    if (decision == "deny") dropEndpointApp(app);
    return json({{"ok", true}, {"endpointTurnedOn", started}}).dump();
}
std::string AiGatewayCoreImpl::revokeEndpointApp(std::string app) {
    if (!viewCaller()) return denied();
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    json& sv = m_settings["server"];
    if (!sv.contains("apps") || !sv["apps"].is_object() || !sv["apps"].contains(app)) return json({{"ok", false}, {"error", "no such app"}}).dump();
    sv["apps"].erase(app);
    m_endpointLastUsed.erase(app);
    saveSettings();
    dropEndpointApp(app);
    return json({{"ok", true}}).dump();
}
std::string AiGatewayCoreImpl::rotateAppToken(std::string app) {
    const bool view = viewCaller();
    if (!view && anonymousCaller()) return anonymousError();
    const std::string target = view ? app : appName("");
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    json& sv = m_settings["server"];
    if (!sv.contains("apps") || !sv["apps"].is_object() || !sv["apps"].contains(target) || jstr(sv["apps"][target], "state") != "approved")
        return json({{"ok", false}, {"code", "not_approved"}, {"error", "the app isn't allowed to use the local endpoint (localEndpoint asks the user)"}}).dump();
    json& e = sv["apps"][target];
    e["token"] = "aigw-app-" + randomHex(24);
    saveSettings();
    dropEndpointApp(target);
    if (view) return json({{"ok", true}}).dump();
    return json({{"ok", true}, {"token", e["token"]}}).dump();
}

// ── connector modules (ai-connector/1) ─────────────────────────────────────────────────────
// A connector module answers describe() / models() / chat(request) -> {job} / job(id) / cancel(id),
// each a JSON string {ok, ...}. It is called asynchronously; its answers arrive on this thread.
void AiGatewayCoreImpl::moduleCall(const std::string& name, const std::string& method, const std::string& arg, std::function<void(const json&)> cb) {
    // a connector module's answer is bounded before it is parsed (S7): a job's answer carries the
    // model's text (up to the 8 MB answer limit), a model list up to kMaxModels entries, the rest little
    const size_t maxAnswer = method == "job" ? kMaxAnswerText + (1u << 20) : method == "models" ? (4u << 20) : (256u << 10);
    auto done = [cb, maxAnswer](std::string r) {
        json v;
        if (r.size() > maxAnswer) { cb(json({{"ok", false}, {"error", "the module's answer is too large"}})); return; }
        try { v = json::parse(r); } catch (...) { v = json(); }
        if (!v.is_object()) v = json({{"ok", false}, {"error", r.empty() ? "the module isn't running" : "the module's answer wasn't JSON"}});
        // whatever a connector module answers must not take the gateway down (PA-9)
        try { cb(v); } catch (const std::exception& e) {
            fprintf(stderr, "[aigw] a connector module's answer was malformed: %s\n", e.what());
            try { cb(json({{"ok", false}, {"error", "the module's answer was malformed"}})); } catch (...) {}
        }
    };
    static const std::set<std::string> kMethods = {"describe", "models", "chat", "job", "cancel", "configure"};
    if (!knownModule(name)) { cb(json({{"ok", false}, {"error", "unknown connector module"}})); return; }
    if (!kMethods.count(method)) { cb(json({{"ok", false}, {"error", "unknown method"}})); return; }
    try {
        // one client per module, calling it by name as this module (moduleName() is the origin it
        // authenticates as); owned by this object, and an answer arriving after it is gone is dropped (AG-R3-8)
        logos::LpClient* c = nullptr;
        {
            std::lock_guard<std::recursive_mutex> lk(m_mtx);
            auto& slot = m_clients[name];
            if (!slot) slot = std::make_unique<logos::LpClient>(name, moduleName().empty() ? std::string("ai_gateway_core") : moduleName());
            c = slot.get();
        }
        json args = json::array();
        if (method == "chat" || method == "job" || method == "cancel" || method == "configure") args.push_back(arg);
        if (!m_anchor) ensureNet();
        QPointer<QObject> alive(m_anchor);
        c->invokeAsync(method, args, [done, alive](json v) {
            if (!alive) return;
            done(v.is_string() ? v.get<std::string>() : (v.is_null() ? std::string() : v.dump()));
        }, kModuleCallMs);
    } catch (const std::exception& e) { cb(json({{"ok", false}, {"error", e.what()}})); }
}
// The connector modules this gateway may call: the ones its presets name, and the auto-detected ones.
bool AiGatewayCoreImpl::knownModule(const std::string& name) const {
    for (const char* a : kAutoModules) if (name == a) return true;
    for (const auto& p : m_presets) if (jstr(p, "module") == name) return true;
    return false;
}
// The modules to look for: the auto-detected ones and those the user added from a preset.
std::vector<std::string> AiGatewayCoreImpl::wantedModules() const {
    std::vector<std::string> out;
    for (const char* a : kAutoModules) out.push_back(a);
    if (m_settings.contains("moduleConnectors") && m_settings["moduleConnectors"].is_array())
        for (const auto& m : m_settings["moduleConnectors"]) if (m.is_string() && knownModule(m.get<std::string>()) && std::find(out.begin(), out.end(), m.get<std::string>()) == out.end()) out.push_back(m.get<std::string>());
    return out;
}
bool AiGatewayCoreImpl::userAddedModule(const std::string& name) const {
    if (!m_settings.contains("moduleConnectors") || !m_settings["moduleConnectors"].is_array()) return false;
    for (const auto& m : m_settings["moduleConnectors"]) if (m.is_string() && m.get<std::string>() == name) return true;
    return false;
}
json AiGatewayCoreImpl::presetForModule(const std::string& name) const {
    for (const auto& p : m_presets) if (jstr(p, "module") == name) return p;
    return json();
}
void AiGatewayCoreImpl::probeModules(bool force) {
    std::vector<std::string> names;
    {
        std::lock_guard<std::recursive_mutex> lk(m_mtx);
        const long long now = nowMs();
        for (const auto& name : wantedModules()) {
            const bool ready = m_moduleConnectors.contains(name) && jtrue(m_moduleConnectors[name], "ready");
            if (!force && ready && now - m_lastProbe[name] < kModuleProbeMs) continue;
            m_lastProbe[name] = now;
            names.push_back(name);
        }
    }
    for (const auto& name : names) probeModule(name, "");
}
void AiGatewayCoreImpl::probeModule(const std::string& name, const std::string& jobId) {
    {
        std::lock_guard<std::recursive_mutex> lk(m_mtx);
        if (jobId.empty() && m_probing[name]) return;   // one probe at a time (an absent module takes the IPC deadline)
        m_probing[name] = true;
    }
    auto finishTest = [this, jobId](size_t n, const std::string& err) {
        if (jobId.empty()) return;
        std::lock_guard<std::recursive_mutex> lk(m_mtx);
        auto it = m_jobs.find(jobId);
        if (it == m_jobs.end()) return;
        it->second->result = json({{"models", n}, {"error", err}});
        finishJob(it->second, err.empty() ? "done" : "error", err);
    };
    moduleCall(name, "describe", "", [this, name, finishTest](const json& d) {
        if (!jtrue(d, "ok")) {
            bool had = false;
            {
                std::lock_guard<std::recursive_mutex> lk(m_mtx);
                m_probing[name] = false;
                had = m_moduleConnectors.contains(name);
                if (had) { m_moduleConnectors.erase(name); m_models.erase(name); m_modelErrors.erase(name); }
                // added by the user but not installed (or not running): say what to install
                const json p = presetForModule(name);
                if (userAddedModule(name) && !p.is_null()) {
                    m_moduleConnectors[name] = json({{"id", name}, {"preset", "module"}, {"fromPreset", jstr(p, "id")}, {"module", name}, {"name", jstr(p, "name", name)},
                        {"privacy", jstr(p, "privacy", "standard")}, {"ready", false}, {"enabled", true}, {"baseUrl", ""}, {"removable", true},
                        {"setup", json::array({json({{"label", "Start it"}, {"help", jstr(p, "name", name) + " (" + name + ") isn't running. Not installed yet? Install " + jstr(p, "name", name) + " and Cashu Wallet in Basecamp's package manager. Installed already? Restart Basecamp, or load " + name + " in the package manager. This card follows within a few seconds."}})})}});
                    m_modelErrors[name] = "not running: " + name;
                    had = true;
                }
            }
            if (had) modelsChanged(models());
            finishTest(0, jstr(d, "error", "the module isn't running"));
            return;
        }
        // a module may claim at most end-to-end encryption to an enclave: "on this device" is only for
        // runtimes on this computer, which the gateway checks itself
        std::string tier = jstr(d, "privacy", "standard");
        if (tierRank(tier) < 0) tier = "standard";
        if (tier == "local") tier = "tee-e2ee";
        // a module added from a preset is labelled by it and can't claim more privacy than it says
        // a module name is not proof of who made the module (any package may take any name): only a
        // preset the gateway ships vouches for more than standard (AG-R2-2)
        const json pm = presetForModule(name);
        const std::string vouched = pm.is_null() ? std::string("standard") : jstr(pm, "privacy", "standard");
        if (tierRank(tier) > tierRank(vouched)) tier = vouched;
        // a module found only because it is installed (not added by the user) gets no prompt until the user
        // turns it on once in AI Gateway: any package may take its name (AG-R3-9)
        const bool on = userAddedModule(name);
        json entry = {{"id", name}, {"preset", "module"}, {"fromPreset", pm.is_null() ? std::string() : jstr(pm, "id")}, {"module", name}, {"name", capText(jstr(d, "name", name), 100)}, {"privacy", tier},
                      {"ready", jtrue(d, "ready")}, {"enabled", on}, {"baseUrl", ""}, {"removable", on}};
        if (!on) entry["detected"] = true;
        // what the view shows from it, each bounded (S7)
        if (d.contains("note") && d["note"].is_string()) entry["note"] = capText(d["note"].get<std::string>(), 2000);
        if (d.contains("setup") && d["setup"].is_array()) {
            json su = json::array();
            for (const auto& st : d["setup"]) {
                if (!st.is_object() || su.size() >= 8) continue;
                json e = {{"label", capText(jstr(st, "label"), 200)}};
                if (st.contains("help") && st["help"].is_string()) e["help"] = capText(st["help"].get<std::string>(), 2000);
                if (st.contains("value") && st["value"].is_string()) e["value"] = capText(st["value"].get<std::string>(), 4000);
                su.push_back(e);
            }
            entry["setup"] = su;
        }
        for (const char* k : {"stats", "enclave"}) if (d.contains(k) && d[k].is_object() && d[k].dump().size() <= 4096) entry[k] = d[k];
        if (d.contains("settings")) entry["settings"] = cleanSettings(d["settings"]);
        {
            std::lock_guard<std::recursive_mutex> lk(m_mtx);
            m_moduleConnectors[name] = entry;
        }
        moduleCall(name, "models", "", [this, name, tier, entry, finishTest](const json& r) {
            size_t n = 0; std::string err;
            {
                std::lock_guard<std::recursive_mutex> lk(m_mtx);
                m_probing[name] = false;
                if (!m_moduleConnectors.contains(name)) return;
                if (jtrue(r, "ok") && r.contains("models") && r["models"].is_array()) {
                    json list = json::array();
                    for (const auto& m : r["models"]) {
                        const std::string mid = jstr(m, "id");
                        if (mid.empty() || mid.size() > kMaxModelIdLen || list.size() >= kMaxModels) continue;
                        std::string mt = jstr(m, "privacy", tier);
                        if (tierRank(mt) < 0 || tierRank(mt) > tierRank(tier)) mt = tier;   // never above the connector's own
                        json e = {{"id", name + "/" + mid}, {"connector", name}, {"connectorName", jstr(entry, "name")}, {"model", mid},
                                  {"name", capText(jstr(m, "name", mid), 200)}, {"privacy", mt}, {"privacyRank", tierRank(mt)}, {"verified", false},
                                  {"jsonSchema", m.contains("jsonSchema") && m["jsonSchema"].is_boolean() ? m["jsonSchema"] : json()},
                                  {"tools", m.contains("tools") && m["tools"].is_boolean() ? m["tools"] : json()},
                                  {"contextTokens", json()}};
                        // only the fields the gateway knows, each bounded (S7)
                        if (m.contains("price") && priceOk(m["price"])) e["price"] = m["price"];
                        if (m.contains("unit") && m["unit"].is_string()) e["unit"] = capText(m["unit"].get<std::string>(), 32);
                        // where the connector would send it (Routstr: the nodes offering this model, likeliest first)
                        if (m.contains("via") && m["via"].is_array()) {
                            json via = json::array();
                            for (const auto& v : m["via"]) if (v.is_string() && via.size() < 4) via.push_back(v.get<std::string>().substr(0, 64));
                            if (!via.empty()) e["via"] = via;
                        }
                        list.push_back(e);
                    }
                    n = list.size();
                    m_models[name] = list;
                    m_modelErrors.erase(name);
                } else {
                    err = jstr(r, "error", "no model list");
                    m_modelErrors[name] = err;
                }
                if (err.empty() && !jtrue(entry, "ready")) {
                    const json& su = entry.contains("setup") ? entry["setup"] : json();
                    m_modelErrors[name] = "not set up yet" + (su.is_array() && !su.empty() ? ": " + jstr(su[0], "label") : std::string());
                }
            }
            modelsChanged(models());
            finishTest(n, err);
        });
    });
}
void AiGatewayCoreImpl::runModuleChat(std::shared_ptr<Job> j, json body) {
    body.erase("stream_options");
    body["stream"] = false;
    moduleCall(j->connector, "chat", body.dump(), [this, j](const json& r) {
        if (!jtrue(r, "ok")) { finishJob(j, "error", cleanError(jstr(r, "error", "the connector refused"), "")); return; }
        {
            std::lock_guard<std::recursive_mutex> lk(m_mtx);
            j->moduleJob = jstr(r, "job");
            if (j->state != "running") { moduleCall(j->connector, "cancel", j->moduleJob, [](const json&) {}); return; }
        }
        pollModuleJob(j);
    });
}
void AiGatewayCoreImpl::pollModuleJob(std::shared_ptr<Job> j) {
    QTimer::singleShot(700, m_anchor, [this, j] {
        std::string mj;
        bool timedOut = false;
        {
            std::lock_guard<std::recursive_mutex> lk(m_mtx);
            if (j->state != "running") return;
            timedOut = nowMs() - j->startedMs > maxJobMs();
            mj = j->moduleJob;
        }
        if (timedOut) {
            // the connector may still be working (and paying): tell it to stop (AG-R2-7)
            if (!mj.empty()) moduleCall(j->connector, "cancel", mj, [](const json&) {});
            finishJob(j, "error", "the answer took longer than 15 minutes");
            return;
        }
        moduleCall(j->connector, "job", mj, [this, j](const json& r) {
            const std::string st = jstr(r, "state");
            if (!jtrue(r, "ok")) { finishJob(j, "error", cleanError(jstr(r, "error", "the connector lost the request"), "")); return; }
            if (st == "running") { pollModuleJob(j); return; }
            if (st == "cancelled") { finishJob(j, "cancelled", ""); return; }
            if (st != "done") { finishJob(j, "error", cleanError(jstr(r, "error", "the connector failed"), "")); return; }
            const json res = r.contains("result") ? r["result"] : json();
            const json resp = res.contains("response") ? res["response"] : json();
            {
                std::lock_guard<std::recursive_mutex> lk(m_mtx);
                if (resp.contains("choices") && resp["choices"].is_array() && !resp["choices"].empty() && resp["choices"][0].is_object()) {
                    const json msg = resp["choices"][0].contains("message") ? resp["choices"][0]["message"] : json();
                    j->message = msg;
                    if (msg.contains("content") && msg["content"].is_string()) j->text = msg["content"].get<std::string>();
                }
                if (resp.contains("usage")) j->usage = cleanUsage(resp["usage"]);
                // what the connector paid, for the user (e.g. {cost, fair, overcharged} in credits)
                json paid = json::object();
                for (const char* k : {"cost", "fair", "overcharged"}) if (res.contains(k)) paid[k] = res[k];
                // which of the connector's nodes answered (Routstr picks among several)
                if (!jstr(res, "node").empty()) paid["node"] = jstr(res, "node").substr(0, 64);
                if (!paid.empty()) j->result = paid;
                if (j->text.size() > kMaxAnswerText) { j->text.resize(kMaxAnswerText); finishJob(j, "error", "the answer is too large"); return; }
            }
            if (j->text.empty() && !(j->message.is_object() && j->message.contains("tool_calls"))) { finishJob(j, "error", "the connector sent no answer"); return; }
            finishJob(j, "done", "");
        });
    });
}

// ── saved chats (the view's history) ─────────────────────────────────────────────────
// Kept in the gateway's private data directory, one file each; only the AI Gateway view's backend may
// read or change them (another app asking for AI never sees the user's own chats).
namespace {
constexpr size_t kMaxChats = 500;
constexpr size_t kMaxChatBytes = 4u << 20;
constexpr size_t kMaxChatMessages = 2000;
bool chatIdOk(const std::string& id) {
    if (id.size() < 8 || id.size() > 64) return false;
    for (char ch : id) if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) return false;
    return true;
}
std::string chatsDir(const std::string& dataDir) {
    if (dataDir.empty()) return std::string();
    const std::string d = dataDir + "/chats";
    QDir().mkpath(QString::fromStdString(d));
    ::chmod(d.c_str(), 0700);
    return d;
}
}  // namespace
std::string AiGatewayCoreImpl::chatList() {
    if (!viewCaller()) return json({{"ok", false}, {"error", "not allowed"}}).dump();
    if (m_dataDir.empty()) return json({{"ok", false}, {"error", "chats aren't kept: AI Gateway has no private data directory"}}).dump();
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    json out = json::array();
    const QDir dir(QString::fromStdString(chatsDir(m_dataDir)));
    for (const auto& f : dir.entryInfoList(QStringList() << "*.json", QDir::Files)) {
        const json c = readJsonFile(f.absoluteFilePath().toStdString(), json());
        if (!c.is_object()) continue;
        out.push_back(json({{"id", jstr(c, "id")}, {"title", jstr(c, "title")}, {"model", jstr(c, "model")},
                            {"turns", c.contains("messages") && c["messages"].is_array() ? (int)c["messages"].size() : 0},
                            {"updatedAt", c.value("updatedAt", 0LL)}}));
    }
    std::sort(out.begin(), out.end(), [](const json& a, const json& b) { return a.value("updatedAt", 0LL) > b.value("updatedAt", 0LL); });
    return json({{"ok", true}, {"chats", out}}).dump();
}
std::string AiGatewayCoreImpl::chatLoad(std::string chatId) {
    if (!viewCaller()) return json({{"ok", false}, {"error", "not allowed"}}).dump();
    if (m_dataDir.empty()) return json({{"ok", false}, {"error", "chats aren't kept: AI Gateway has no private data directory"}}).dump();
    if (!chatIdOk(chatId)) return json({{"ok", false}, {"error", "no such chat"}}).dump();
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    const json c = readJsonFile(chatsDir(m_dataDir) + "/" + chatId + ".json", json());
    if (!c.is_object()) return json({{"ok", false}, {"error", "no such chat"}}).dump();
    return json({{"ok", true}, {"chat", c}}).dump();
}
std::string AiGatewayCoreImpl::chatStore(std::string chatJson) {
    if (!viewCaller()) return json({{"ok", false}, {"error", "not allowed"}}).dump();
    if (m_dataDir.empty()) return json({{"ok", false}, {"error", "chats aren't kept: AI Gateway has no private data directory"}}).dump();
    if (chatJson.size() > kMaxChatBytes) return json({{"ok", false}, {"error", "the chat is too long to keep"}}).dump();
    json in;
    try { in = json::parse(chatJson); } catch (...) { return json({{"ok", false}, {"error", "not JSON"}}).dump(); }
    if (!in.is_object() || !in.contains("messages") || !in["messages"].is_array()) return json({{"ok", false}, {"error", "expected {messages: [...]}"}}).dump();
    if (in["messages"].size() > kMaxChatMessages) return json({{"ok", false}, {"error", "the chat is too long to keep"}}).dump();
    // only what the view shows: roles it knows, text, and the labels it puts on answers
    json msgs = json::array();
    for (const auto& m : in["messages"]) {
        const std::string role = jstr(m, "role");
        if (role != "user" && role != "assistant" && role != "error") continue;
        json k = {{"role", role}, {"content", jstr(m, "content")}};
        for (const char* f : {"model", "privacy"}) if (!jstr(m, f).empty()) k[f] = jstr(m, f).substr(0, 256);
        if (m.contains("stats") && m["stats"].is_object()) k["stats"] = m["stats"];
        msgs.push_back(k);
    }
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    const std::string dir = chatsDir(m_dataDir);
    std::string id = jstr(in, "id");
    json prev;
    if (!id.empty()) {
        if (!chatIdOk(id)) return json({{"ok", false}, {"error", "bad chat id"}}).dump();
        prev = readJsonFile(dir + "/" + id + ".json", json());
    } else {
        id = randomHex(12);
    }
    const long long now = nowMs();
    json c = {{"id", id}, {"title", jstr(in, "title").substr(0, 120)}, {"model", jstr(in, "model").substr(0, 256)}, {"messages", msgs},
              {"createdAt", prev.is_object() ? prev.value("createdAt", now) : now}, {"updatedAt", now}};
    writePrivateFile(dir + "/" + id + ".json", c.dump());
    // keep the newest kMaxChats
    QDir qd(QString::fromStdString(dir));
    auto files = qd.entryInfoList(QStringList() << "*.json", QDir::Files, QDir::Time);
    for (int i = (int)kMaxChats; i < files.size(); ++i) QFile::remove(files[i].absoluteFilePath());
    return json({{"ok", true}, {"id", id}}).dump();
}
std::string AiGatewayCoreImpl::chatDelete(std::string chatId) {
    if (!viewCaller()) return json({{"ok", false}, {"error", "not allowed"}}).dump();
    if (m_dataDir.empty()) return json({{"ok", false}, {"error", "chats aren't kept: AI Gateway has no private data directory"}}).dump();
    if (!chatIdOk(chatId)) return json({{"ok", false}, {"error", "no such chat"}}).dump();
    std::lock_guard<std::recursive_mutex> lk(m_mtx);
    const bool gone = QFile::remove(QString::fromStdString(chatsDir(m_dataDir) + "/" + chatId + ".json"));
    return json({{"ok", gone}}).dump();
}

#ifdef AIGW_TESTING
// test-only access to internals the module's API doesn't show (out of line: the test links to them)
struct AigwTest {
    static size_t finished(AiGatewayCoreImpl& c, const std::string& app = "");
    static size_t finishedBytes(AiGatewayCoreImpl& c);
    static bool has(AiGatewayCoreImpl& c, const std::string& id);
    static std::string addFinished(AiGatewayCoreImpl& c, const std::string& app, size_t bytes, long long agoMs, bool withMessage = false);
    static bool serverRunning(AiGatewayCoreImpl& c);
    static size_t historyStart(const nlohmann::json& h, size_t budget, size_t maxMsgs);
    static size_t historyKeep(const nlohmann::json& h, size_t budget, size_t maxMsgs);
    static size_t running(AiGatewayCoreImpl& c, const std::string& app);
    static std::string lastJobState(AiGatewayCoreImpl& c, const std::string& app);
    static void ageEndpointApp(AiGatewayCoreImpl& c, const std::string& app, long long agoMs);
    static int serverBodies(AiGatewayCoreImpl& c, const std::string& app);
    static size_t serverBodyBytes(AiGatewayCoreImpl& c);
};
size_t AigwTest::finished(AiGatewayCoreImpl& c, const std::string& app) {
    std::lock_guard<std::recursive_mutex> lk(c.m_mtx);
    size_t n = 0;
    for (const auto& kv : c.m_jobs) if (kv.second->state != "running" && (app.empty() || kv.second->caller == app)) n++;
    return n;
}
size_t AigwTest::finishedBytes(AiGatewayCoreImpl& c) {
    std::lock_guard<std::recursive_mutex> lk(c.m_mtx);
    size_t n = 0;
    for (const auto& kv : c.m_jobs) if (kv.second->state != "running") n += kv.second->text.size();
    return n;
}
size_t AigwTest::running(AiGatewayCoreImpl& c, const std::string& app) {
    std::lock_guard<std::recursive_mutex> lk(c.m_mtx);
    size_t n = 0;
    for (const auto& kv : c.m_jobs) if (kv.second->state == "running" && kv.second->caller == app) n++;
    return n;
}
std::string AigwTest::lastJobState(AiGatewayCoreImpl& c, const std::string& app) {
    std::lock_guard<std::recursive_mutex> lk(c.m_mtx);
    long long at = -1; std::string st;
    for (const auto& kv : c.m_jobs) if (kv.second->caller == app && kv.second->startedMs >= at) { at = kv.second->startedMs; st = kv.second->state; }
    return st;
}
bool AigwTest::has(AiGatewayCoreImpl& c, const std::string& id) { std::lock_guard<std::recursive_mutex> lk(c.m_mtx); return c.m_jobs.count(id) > 0; }
// a finished job of `app` holding `bytes` of answer, finished `agoMs` ago; trims as a real finish does
std::string AigwTest::addFinished(AiGatewayCoreImpl& c, const std::string& app, size_t bytes, long long agoMs, bool withMessage) {
    std::lock_guard<std::recursive_mutex> lk(c.m_mtx);
    auto j = std::make_shared<AiGatewayCoreImpl::Job>();
    j->id = c.newId("job-"); j->caller = app; j->kind = "chat"; j->state = "done";
    j->text.assign(bytes, 'x'); j->startedMs = nowMs() - agoMs - 1; j->finishedMs = nowMs() - agoMs;
    if (withMessage) j->message = {{"role", "assistant"}, {"content", j->text}};
    c.m_jobs[j->id] = j;
    c.trimJobs();
    return j->id;
}
bool AigwTest::serverRunning(AiGatewayCoreImpl& c) { std::lock_guard<std::recursive_mutex> lk(c.m_mtx); return c.m_server != nullptr; }
size_t AigwTest::historyStart(const nlohmann::json& h, size_t budget, size_t maxMsgs) { return ::historyStart(h, budget, maxMsgs, true); }
size_t AigwTest::historyKeep(const nlohmann::json& h, size_t budget, size_t maxMsgs) { return ::historyStart(h, budget, maxMsgs, false); }
// an app last used (and allowed) agoMs ago, saved as such
void AigwTest::ageEndpointApp(AiGatewayCoreImpl& c, const std::string& app, long long agoMs) {
    std::lock_guard<std::recursive_mutex> lk(c.m_mtx);
    json& e = c.m_settings["server"]["apps"][app];
    e["decidedAt"] = nowMs() - agoMs; e["lastUsedAt"] = nowMs() - agoMs;
    c.m_endpointLastUsed.erase(app);
    c.saveSettings();
}
int AigwTest::serverBodies(AiGatewayCoreImpl& c, const std::string& app) { std::lock_guard<std::recursive_mutex> lk(c.m_mtx); return c.m_server ? c.m_server->bodiesOpen(app) : -1; }
size_t AigwTest::serverBodyBytes(AiGatewayCoreImpl& c) { std::lock_guard<std::recursive_mutex> lk(c.m_mtx); return c.m_server ? c.m_server->bodyBytes() : 0; }
#endif
