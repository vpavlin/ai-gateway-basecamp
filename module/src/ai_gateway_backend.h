#pragma once

#include "rep_ai_gateway_source.h"
#include "logos_module_context.h"

// Runs as the core module ai_gateway_backend ("backend": "module"); Basecamp lets only the AI Gateway
// view call it. It forwards the view's calls to ai_gateway_core without waiting on any of them, and
// relays the core's events (jobUpdate / modelsChanged), so the view needs no core access.
class AiGatewayBackend : public AiGatewaySimpleSource,
                         public LogosModuleContext
{
public:
    void call(QString id, QString method, QString argsJson) override;

protected:
    void onContextReady() override;

private:
    qint64 m_openAt = 0;  // calls wait until then (see onContextReady)
};
