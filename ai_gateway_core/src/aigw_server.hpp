#pragma once
// LocalServer - the gateway as an OpenAI endpoint for tools outside Basecamp (ADR 0001): HTTP/1.1 on
// 127.0.0.1 only, a Bearer token, GET /v1/models, POST /v1/chat/completions (streamed as SSE when the
// request asks for it), GET /health. One request per connection (Connection: close). Basecamp ships
// Qt Network but not Qt HttpServer, so this is a small QTcpServer.
// A request counts for the app whose token it carries (an app's own token from localEndpoint(), or the
// user's shared token: "local endpoint").
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <QPointer>
#include <QTcpSocket>

class QObject;
class QTcpServer;
class AiGatewayCoreImpl;

namespace aigw {
class LocalServer {
public:
    LocalServer(AiGatewayCoreImpl* core, QObject* parent);
    ~LocalServer();
    bool start(int port, std::string& error);
    int port() const { return m_port; }
    // close every connection that authenticated as this app (its token was revoked or rotated)
    void dropApp(const std::string& app);
private:
    struct BodySlot { std::string app; size_t bytes = 0; bool held = false; };
    void accept();
    void releaseBody(BodySlot& b);
    AiGatewayCoreImpl* m_core;
    QTcpServer* m_srv;
    int m_port = 0;
    int m_open = 0;   // open connections (capped)
    struct Waiting { QPointer<QTcpSocket> sock; qint64 since = 0; };
    std::deque<Waiting> m_waiting;   // connections whose headers haven't passed the checks yet, oldest first (and when they came)
    struct Admitted { QPointer<QTcpSocket> sock; std::string app; };
    std::deque<Admitted> m_admitted;   // connections that passed the checks, and the app their token belongs to
    // connections that passed the checks but whose body hasn't all arrived: at most kMaxBodiesPerApp per
    // app (or the shared token) and kMaxBodyBytes promised (Content-Length) across all of them, so a
    // token holder that trickles bodies can't hold the slots or the memory (0.2.12 review #6)
    std::map<std::string, int> m_bodiesOpen;
#ifdef AIGW_TESTING
public:
    int bodiesOpen(const std::string& app) const { auto it = m_bodiesOpen.find(app); return it == m_bodiesOpen.end() ? 0 : it->second; }
    size_t bodyBytes() const { return m_bodyBytes; }
private:
#endif
    size_t m_bodyBytes = 0;
};
}  // namespace aigw
