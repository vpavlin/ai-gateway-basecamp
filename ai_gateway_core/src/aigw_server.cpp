#include "aigw_server.hpp"
#include "ai_gateway_core_impl.h"

#include <QHostAddress>
#include <QPointer>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QDateTime>

#include <algorithm>
#include <cctype>
#include <ctime>
#include <memory>
#include <vector>

using json = nlohmann::json;

namespace aigw {
namespace {
constexpr size_t kMaxRequest = 4u << 20;   // 4 MiB: long prompts, not uploads
constexpr size_t kMaxHeader = 16u << 10;     // request line + headers
constexpr int kMaxConnections = 256;         // a same-user process can't exhaust file descriptors; enough that a flood
                                             // needs hundreds of connections inside a client's send gap (0.2.9 review #5)
constexpr int kHeaderTimeoutMs = 5000;       // the headers must arrive within 5 s
constexpr int kReadTimeoutMs = 30000;        // the whole request within 30 s (no slowloris)
constexpr int kMaxBodiesPerApp = 8;          // bodies still on their way, per token's app
constexpr size_t kMaxBodyBytes = 64u << 20;  // bytes promised by the bodies still on their way, all apps together

std::string lower(std::string s) { std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); }); return s; }
void send(QTcpSocket* s, int status, const char* reason, const std::string& ctype, const std::string& body) {
    std::string h = "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\nContent-Type: " + ctype +
                    "\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
    s->write(h.data(), (qint64)h.size());
    s->write(body.data(), (qint64)body.size());
    s->disconnectFromHost();
}
void sendError(QTcpSocket* s, int status, const char* reason, const std::string& msg, const char* type) {
    send(s, status, reason, "application/json", json({{"error", {{"message", msg}, {"type", type}}}}).dump());
}
// one OpenAI chat.completion(.chunk) object
json chunkObj(const std::string& id, const std::string& model, const json& delta, const json& finish) {
    return json({{"id", id}, {"object", "chat.completion.chunk"}, {"created", (long long)std::time(nullptr)}, {"model", model},
                 {"choices", json::array({json({{"index", 0}, {"delta", delta}, {"finish_reason", finish}})})}});
}
}  // namespace

LocalServer::LocalServer(AiGatewayCoreImpl* core, QObject* parent) : m_core(core), m_srv(new QTcpServer(parent)) {}
// Every accepted socket and its handlers capture this server: close them all now, before this object
// goes away, so a connection still open (or still sending) can't call into a freed server (AG-R2-3).
LocalServer::~LocalServer() {
    m_srv->close();
    const auto socks = m_srv->findChildren<QTcpSocket*>();
    for (QTcpSocket* s : socks) {
        s->abort();                                          // its disconnected handler cancels a running answer
        QObject::disconnect(s, nullptr, nullptr, nullptr);   // then nothing of it reaches this server again
        delete s;
    }
    delete m_srv;
    m_srv = nullptr;
}

// A token stops working at once (revoked or rotated): what it opened is closed too. Each socket's
// disconnected handler cancels the answer it was waiting for.
void LocalServer::dropApp(const std::string& app) {
    std::vector<QTcpSocket*> gone;
    for (auto it = m_admitted.begin(); it != m_admitted.end();) {
        if (!it->sock) { it = m_admitted.erase(it); continue; }
        if (it->app == app) { gone.push_back(it->sock.data()); it = m_admitted.erase(it); continue; }
        ++it;
    }
    for (QTcpSocket* s : gone) { s->abort(); s->deleteLater(); }
}

void LocalServer::releaseBody(BodySlot& b) {
    if (!b.held) return;
    b.held = false;
    m_bodyBytes -= std::min(m_bodyBytes, b.bytes);
    auto it = m_bodiesOpen.find(b.app);
    if (it != m_bodiesOpen.end() && --it->second <= 0) m_bodiesOpen.erase(it);
}

bool LocalServer::start(int port, std::string& error) {
    if (!m_srv->listen(QHostAddress::LocalHost, (quint16)port)) { error = "can't listen on 127.0.0.1:" + std::to_string(port) + " (" + m_srv->errorString().toStdString() + ")"; return false; }
    m_port = port;
    m_open = 0;
    QObject::connect(m_srv, &QTcpServer::newConnection, m_srv, [this] { accept(); });
    return true;
}

// A connection is "waiting" until its headers passed the Host / Origin / token checks. When every slot
// is taken, the oldest waiting connection makes room: idle or half-sent connections (anyone on this
// computer can open them, no token needed) can't lock out the user's own client (AG-R3-5). Connections
// that passed the checks hold the token and are never pushed out.
// What the waiting connections have already sent is read first (a client that sent its headers in the
// same burst passes the checks and stops waiting, AG-R4-L5). Then the oldest still waiting goes, and the
// newcomer always gets a slot: refusing newcomers while slots look "young" let a flood that sends one
// byte per connection lock the user's own client out (0.2.8 diff review).
void LocalServer::accept() {
    while (QTcpSocket* s = m_srv->nextPendingConnection()) {
        // connections already gone (timed out, answered, closed) leave the waiting list on every accept
        m_waiting.erase(std::remove_if(m_waiting.begin(), m_waiting.end(), [](const Waiting& w) { return !w.sock; }), m_waiting.end());
        if (m_open >= kMaxConnections) {
            // read what the waiting connections have sent: the ones that pass the checks stop waiting
            const auto waiting = m_waiting;
            for (const auto& w : waiting) if (w.sock && (w.sock->bytesAvailable() > 0 || w.sock->waitForReadyRead(0))) emit w.sock->readyRead();
            // the ones just answered (401, 403, …) gave their slot back: push someone out only if still full
            // (0.2.10 review #3)
            QTcpSocket* oldest = nullptr;
            while (m_open >= kMaxConnections && !m_waiting.empty() && !oldest) {
                if (m_waiting.front().sock) oldest = m_waiting.front().sock;
                m_waiting.erase(m_waiting.begin());
            }
            if (oldest) { oldest->abort(); oldest->deleteLater(); }
        }
        m_open++;
        // a slot is given back when the socket goes, or as soon as it is answered without passing the checks
        // (it is only closing then; Qt deletes it later, after this burst of accepts) (0.2.10 review #3)
        auto counted = std::make_shared<bool>(true);
        QObject::connect(s, &QObject::destroyed, m_srv, [this, counted] { if (*counted) { *counted = false; m_open--; } });
        m_waiting.push_back(Waiting{QPointer<QTcpSocket>(s), QDateTime::currentMSecsSinceEpoch()});
        auto buf = std::make_shared<std::string>();
        auto handled = std::make_shared<bool>(false);
        auto admitted = std::make_shared<bool>(false);   // headers checked: Host, Origin, token
        auto scanned = std::make_shared<size_t>(0);      // bytes already searched for the end of the headers
        auto hdrEndAt = std::make_shared<size_t>(std::string::npos);
        auto contentLength = std::make_shared<size_t>(0);
        auto method = std::make_shared<std::string>(), path = std::make_shared<std::string>();
        auto chunked = std::make_shared<bool>(false);
        auto bearer = std::make_shared<std::string>(), app = std::make_shared<std::string>();   // the token, and the app it belongs to
        auto body = std::make_shared<BodySlot>();   // its place among the bodies on their way, while it holds one
        // the place is given back when the body is in, or when the socket goes (timeout, drop, client gone)
        QObject::connect(s, &QObject::destroyed, m_srv, [this, body] { releaseBody(*body); });
        QObject::connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
        QTimer::singleShot(kHeaderTimeoutMs, s, [s, handled, admitted] { if (!*handled && !*admitted) { *handled = true; s->abort(); s->deleteLater(); } });
        QTimer::singleShot(kReadTimeoutMs, s, [s, handled] { if (!*handled) { *handled = true; s->abort(); s->deleteLater(); } });
        auto onRead = [this, s, buf, handled, admitted, scanned, hdrEndAt, contentLength, method, path, chunked, counted, bearer, app, body] {
            if (*handled) { s->readAll(); return; }
            // answered before it passed the checks (401, 403, /health, …): it waits no more, so it is
            // never what makes room for a newcomer (0.2.9 review #5)
            struct Unwait { LocalServer* srv; QTcpSocket* s; const bool& handled; const bool& admitted; bool& counted;
                ~Unwait() {
                    if (!handled || admitted) return;
                    for (auto it = srv->m_waiting.begin(); it != srv->m_waiting.end(); ++it) if (it->sock == s) { srv->m_waiting.erase(it); break; }
                    if (counted) { counted = false; srv->m_open--; }
                } }
                unwait{this, s, *handled, *admitted, *counted};
            const QByteArray in = s->readAll();
            buf->append(in.constData(), (size_t)in.size());
            if (*hdrEndAt == std::string::npos) {
                // look for the end of the headers in what is new only (and the 3 bytes before it)
                const size_t from = *scanned >= 3 ? *scanned - 3 : 0;
                const size_t at = buf->find("\r\n\r\n", from);
                *scanned = buf->size();
                if (at == std::string::npos) {
                    if (buf->size() > kMaxHeader) { *handled = true; sendError(s, 431, "Request Header Fields Too Large", "headers too large", "invalid_request_error"); }
                    return;
                }
                if (at > kMaxHeader) { *handled = true; sendError(s, 431, "Request Header Fields Too Large", "headers too large", "invalid_request_error"); return; }
                *hdrEndAt = at;
            }
            const size_t hdrEnd = *hdrEndAt;
            if (!*admitted) {
            // request line + headers, checked before any of the body is waited for
            const std::string head = buf->substr(0, hdrEnd);
            const size_t le = head.find("\r\n");
            const std::string reqLine = head.substr(0, le);
            const size_t sp1 = reqLine.find(' '), sp2 = reqLine.find(' ', sp1 + 1);
            if (sp1 == std::string::npos || sp2 == std::string::npos) { *handled = true; sendError(s, 400, "Bad Request", "bad request line", "invalid_request_error"); return; }
            *method = reqLine.substr(0, sp1);
            *path = reqLine.substr(sp1 + 1, sp2 - sp1 - 1);
            if (path->find('?') != std::string::npos) *path = path->substr(0, path->find('?'));
            size_t cl = 0; std::string auth, host, origin;
            size_t pos = le == std::string::npos ? head.size() : le + 2;
            while (pos < head.size()) {
                size_t e = head.find("\r\n", pos); if (e == std::string::npos) e = head.size();
                const std::string line = head.substr(pos, e - pos);
                const size_t c = line.find(':');
                if (c != std::string::npos) {
                    const std::string k = lower(line.substr(0, c));
                    std::string v = line.substr(c + 1); while (!v.empty() && v[0] == ' ') v.erase(0, 1);
                    if (k == "content-length") { try { cl = (size_t)std::stoull(v); } catch (...) { cl = kMaxRequest + 1; } }
                    if (k == "authorization") auth = v;
                    if (k == "host") host = lower(v);
                    if (k == "origin") origin = v;
                    if (k == "transfer-encoding" && lower(v).find("chunked") != std::string::npos) *chunked = true;
                }
                pos = e + 2;
            }
            // only this computer's own clients: a web page (Origin) or a rebinding DNS name (Host) is refused,
            // as soon as the headers are in (AG-R3-5: never after buffering a body nobody may send)
            const std::string p = std::to_string(m_port);
            if (!(host == "127.0.0.1:" + p || host == "localhost:" + p || host == "[::1]:" + p || host == "127.0.0.1" || host == "localhost")) {
                *handled = true; sendError(s, 403, "Forbidden", "only http://127.0.0.1:" + p + " is served", "invalid_request_error"); return;
            }
            if (!origin.empty()) { *handled = true; sendError(s, 403, "Forbidden", "browser requests are not served", "invalid_request_error"); return; }
            if (*method == "GET" && *path == "/health") { *handled = true; send(s, 200, "OK", "application/json", "{\"ok\":true}"); return; }
            // every other route needs the token
            *bearer = auth.rfind("Bearer ", 0) == 0 ? auth.substr(7) : "";
            *app = m_core->serverTokenApp(*bearer);
            if (app->empty()) { *handled = true; sendError(s, 401, "Unauthorized", "missing or wrong token (AI Gateway -> Settings -> Local endpoint)", "invalid_api_key"); return; }
            if (*chunked) { *handled = true; sendError(s, 411, "Length Required", "chunked request bodies aren't supported: send the body with a Content-Length", "invalid_request_error"); return; }
            if (cl > kMaxRequest) { *handled = true; sendError(s, 413, "Payload Too Large", "request too large", "invalid_request_error"); return; }
            *contentLength = cl;
            // a body still to come holds a place (and its Content-Length in memory) until it is in
            if (buf->size() < hdrEnd + 4 + cl) {
                if (m_bodiesOpen[*app] >= kMaxBodiesPerApp || m_bodyBytes + cl > kMaxBodyBytes) {
                    if (m_bodiesOpen[*app] == 0) m_bodiesOpen.erase(*app);
                    *handled = true;
                    sendError(s, 429, "Too Many Requests", "too many requests are still sending their body - finish those first", "rate_limit_error");
                    return;
                }
                m_bodiesOpen[*app]++;
                m_bodyBytes += cl;
                body->app = *app; body->bytes = cl; body->held = true;
            }
            *admitted = true;
            for (auto it = m_waiting.begin(); it != m_waiting.end(); ++it) if (it->sock == s) { m_waiting.erase(it); break; }
            m_admitted.erase(std::remove_if(m_admitted.begin(), m_admitted.end(), [](const Admitted& a) { return !a.sock; }), m_admitted.end());
            m_admitted.push_back(Admitted{QPointer<QTcpSocket>(s), *app});
            }
            if (buf->size() > hdrEnd + 4 + kMaxRequest) { *handled = true; sendError(s, 413, "Payload Too Large", "request too large", "invalid_request_error"); return; }
            if (buf->size() < hdrEnd + 4 + *contentLength) return;   // wait for the body
            *handled = true;
            releaseBody(*body);
            // the token is checked again once the body is in: one revoked or rotated while the body was
            // on its way no longer counts (dropApp closes such connections too; this is the belt)
            if (m_core->serverTokenApp(*bearer) != *app) { sendError(s, 401, "Unauthorized", "the token was revoked or replaced", "invalid_api_key"); return; }
            const std::string body = buf->substr(hdrEnd + 4, *contentLength);
            const std::string& method_ = *method; const std::string& path_ = *path;
            if (method_ == "GET" && (path_ == "/v1/models" || path_ == "/models")) {
                json data = json::array();
                json models;
                { std::lock_guard<std::recursive_mutex> lk(m_core->m_mtx); models = m_core->modelsJson(); }
                for (const auto& m : models) data.push_back(json({{"id", m.value("id", "")}, {"object", "model"}, {"owned_by", m.value("connector", "")}, {"privacy", m.value("privacy", "")}}));
                send(s, 200, "OK", "application/json", json({{"object", "list"}, {"data", data}}).dump());
                return;
            }
            if (method_ == "POST" && (path_ == "/v1/chat/completions" || path_ == "/chat/completions")) {
                json req;
                try { req = json::parse(body); } catch (...) { sendError(s, 400, "Bad Request", "the body isn't JSON", "invalid_request_error"); return; }
                if (!req.is_object()) { sendError(s, 400, "Bad Request", "the body must be a JSON object", "invalid_request_error"); return; }
                // only a real boolean. A stream is asked for: the answer comes as SSE, also when the core gets it
                // whole (tool calls); an OpenAI client in stream mode reads nothing else (AG-R4-M2)
                const bool stream = req.contains("stream") && req["stream"].is_boolean() && req["stream"].get<bool>();
                QPointer<QTcpSocket> sock(s);
                auto started = std::make_shared<bool>(false);
                auto sentText = std::make_shared<bool>(false);
                auto jid = std::make_shared<std::string>();
                auto modelName = std::make_shared<std::string>();
                // updates arrive on the module thread (the socket's thread)
                auto sink = [sock, stream, started, sentText, jid, modelName](const json& up) {
                    if (!sock) return;
                    const std::string state = up.value("state", "");
                    const std::string finish = up.contains("finishReason") && up["finishReason"].is_string() ? up["finishReason"].get<std::string>() : std::string("stop");
                    if (stream) {
                        auto write = [&](const json& delta, const json& fin) {
                            const std::string d = "data: " + chunkObj(*jid, *modelName, delta, fin).dump() + "\n\n";
                            sock->write(d.data(), (qint64)d.size());
                        };
                        if (!*started) {
                            *started = true;
                            const std::string h = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n";
                            sock->write(h.data(), (qint64)h.size());
                            write(json({{"role", "assistant"}, {"content", ""}}), nullptr);
                        }
                        if (up.contains("delta") && up["delta"].is_string() && !up["delta"].get<std::string>().empty()) {
                            write(json({{"content", up["delta"]}}), nullptr);
                            *sentText = true;
                        }
                        if (state == "done" || state == "error" || state == "cancelled") {
                            if (state == "done") {
                                // an answer the core got whole: its text, then its tool calls, as chunks
                                if (!*sentText && up.contains("text") && up["text"].is_string() && !up["text"].get<std::string>().empty())
                                    write(json({{"content", up["text"]}}), nullptr);
                                const json msg = up.contains("message") && up["message"].is_object() ? up["message"] : json::object();
                                if (msg.contains("tool_calls") && msg["tool_calls"].is_array() && !msg["tool_calls"].empty()) {
                                    json calls = json::array(); int i = 0;
                                    for (json c : msg["tool_calls"]) { if (!c.is_object()) continue; if (!c.contains("index")) c["index"] = i; i++; calls.push_back(c); }
                                    write(json({{"tool_calls", calls}}), nullptr);
                                }
                                if (msg.contains("function_call") && msg["function_call"].is_object()) write(json({{"function_call", msg["function_call"]}}), nullptr);
                            }
                            std::string tail;
                            if (state == "error") tail += "data: " + json({{"error", {{"message", up.value("error", "")}, {"type", "upstream_error"}}}}).dump() + "\n\n";
                            json last = chunkObj(*jid, *modelName, json::object(), state == "done" ? json(finish) : json("error"));
                            if (up.contains("usage")) last["usage"] = up["usage"];
                            tail += "data: " + last.dump() + "\n\ndata: [DONE]\n\n";
                            sock->write(tail.data(), (qint64)tail.size());
                            sock->disconnectFromHost();
                        }
                        return;
                    }
                    if (state == "done") {
                        json msg = up.contains("message") && up["message"].is_object() ? up["message"] : json({{"role", "assistant"}, {"content", up.value("text", "")}});
                        json resp = {{"id", *jid}, {"object", "chat.completion"}, {"created", (long long)std::time(nullptr)}, {"model", *modelName},
                                     {"choices", json::array({json({{"index", 0}, {"message", msg}, {"finish_reason", finish}})})}};
                        if (up.contains("usage")) resp["usage"] = up["usage"];
                        send(sock, 200, "OK", "application/json", resp.dump());
                    } else if (state == "error" || state == "cancelled") {
                        sendError(sock, 502, "Bad Gateway", up.value("error", state), "upstream_error");
                    }
                };
                const json r = m_core->startChat(*app, req, sink);
                if (!r.value("ok", false)) {
                    if (r.value("code", "") == "busy") sendError(s, 429, "Too Many Requests", r.value("error", "busy"), "rate_limit_error");
                    else sendError(s, 400, "Bad Request", r.value("error", "refused"), "invalid_request_error");
                    return;
                }
                *jid = r.value("jobId", ""); *modelName = r.value("model", "");
                // the client went away: stop paying for an answer nobody reads
                QObject::connect(s, &QTcpSocket::disconnected, m_srv, [this, jid] { m_core->cancelJob(*jid); });
                return;
            }
            sendError(s, 404, "Not Found", "unknown route " + method_ + " " + path_, "invalid_request_error");
        };
        // nothing a client sends may take the process down (AIGW-5)
        QObject::connect(s, &QTcpSocket::readyRead, s, [s, handled, onRead] {
            try { onRead(); }
            catch (...) { if (!*handled) *handled = true; sendError(s, 500, "Internal Server Error", "the request couldn't be handled", "server_error"); }
        });
    }
}
}  // namespace aigw
