#pragma once

#include <memory>

#include "rep_ai_gateway_source.h"
#include "logos_module_context.h"
#include "logos_lp_client.h"

// Runs as the core module ai_gateway_backend ("backend": "module"); Basecamp lets only the AI
// Gateway view call it. It forwards the view's calls to ai_gateway_core without waiting on any of
// them, and relays the core's jobUpdate / modelsChanged events, so the view needs no core access.
class AiGatewayBackend : public AiGatewaySimpleSource,
                         public LogosModuleContext
{
public:
    void call(QString id, QString method, QString argsJson) override;

protected:
    void onContextReady() override;

private:
    logos::LpClient& core();
    void relay(const char* event);
    std::unique_ptr<logos::LpClient> m_core;
    logos::LpSubscription m_jobUpdate;
    logos::LpSubscription m_modelsChanged;
};
