#pragma once
// FAKE caller identity (test-only): logos::currentCaller(), settable by the test.
#include <string>
namespace logos {
struct LogosCaller {
    std::string name = "ai_gateway_backend";
    bool isModule(const std::string& n) const { return name == n; }
};
inline LogosCaller& fakeCaller() { static LogosCaller c; return c; }
inline const LogosCaller& currentCaller() { return fakeCaller(); }
}
