#include "ai_gateway_backend.h"

#include <QMetaObject>
#include <QPointer>

namespace {
const char* kCore = "ai_gateway_core";
constexpr int kTimeoutMs = 20000;

// A method name the view may ask for: letters, digits and '_' only.
bool plainName(const QString& m)
{
    if (m.isEmpty() || m.size() > 64) return false;
    for (QChar c : m)
        if (!(c.isLetterOrNumber() || c == QLatin1Char('_'))) return false;
    return true;
}

// The core answers JSON text; hand the view that text as it is.
QString asText(const nlohmann::json& v)
{
    if (v.is_null()) return QString();
    if (v.is_string()) return QString::fromStdString(v.get<std::string>());
    return QString::fromStdString(v.dump());
}
}

logos::LpClient& AiGatewayBackend::core()
{
    if (!m_core) m_core = std::make_unique<logos::LpClient>(kCore, moduleName());
    return *m_core;
}

void AiGatewayBackend::relay(const char* event)
{
    QPointer<AiGatewaySimpleSource> self(this);
    const QString name = QString::fromLatin1(event);
    auto sub = core().subscribe(event, [self, name](nlohmann::json data) {
        const QString text = QString::fromStdString(data.dump());
        QMetaObject::invokeMethod(self, [self, name, text] {
            if (self) emit self->moduleEvent(name, text);
        }, Qt::QueuedConnection);
    });
    if (name == QLatin1String("jobUpdate")) m_jobUpdate = std::move(sub);
    else m_modelsChanged = std::move(sub);
}

void AiGatewayBackend::onContextReady()
{
    relay("jobUpdate");
    relay("modelsChanged");
}

void AiGatewayBackend::call(QString id, QString method, QString argsJson)
{
    QPointer<AiGatewaySimpleSource> self(this);
    auto answer = [self, id](const QString& result) {
        QMetaObject::invokeMethod(self, [self, id, result] {
            if (self) emit self->reply(id, result);
        }, Qt::QueuedConnection);
    };
    auto args = nlohmann::json::parse(argsJson.toStdString(), nullptr, false);
    if (!plainName(method) || !args.is_array()) {
        answer(QStringLiteral("{\"ok\":false,\"error\":\"bad call\"}"));
        return;
    }
    core().invokeAsync(method.toStdString(), args,
                       [answer](nlohmann::json v) { answer(asText(v)); }, kTimeoutMs);
}
