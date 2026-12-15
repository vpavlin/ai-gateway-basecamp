#pragma once
// FAKE caller identity (test-only): logos::currentCaller(), settable by the test. Mirrors the SDK's
// LogosCaller (logos-cpp-sdk cpp/logos_caller.h): kind + name.
#include <string>
namespace logos {
enum class CallerKind { Unknown, Host, Module, Derived, Operator };
struct LogosCaller {
    CallerKind kind = CallerKind::Module;
    std::string name = "ai_gateway_backend";
    std::string instance, parent, leaf;
    bool isUnknown() const { return kind == CallerKind::Unknown; }
    bool isHost() const { return kind == CallerKind::Host; }
    bool isDerived() const { return kind == CallerKind::Derived; }
    bool isOperator() const { return kind == CallerKind::Operator; }
    bool isModule() const { return kind == CallerKind::Module; }
    bool isModule(const std::string& n) const { return kind == CallerKind::Module && name == n; }
};
inline LogosCaller& fakeCaller() { static LogosCaller c; return c; }
inline const LogosCaller& currentCaller() { return fakeCaller(); }
}
