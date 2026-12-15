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
// Per call, as in the SDK: the caller exists only while a dispatched call runs. A method the test calls
// directly is such a call (it sees fakeCaller()); anything that runs from the event loop (the local
// endpoint, network answers, timers) has no caller and sees Unknown. The test's pump()/waitUntil()
// raise this depth while they process events.
inline int& fakeLoopDepth() { static int d = 0; return d; }
struct FakeEventLoop { FakeEventLoop() { fakeLoopDepth()++; } ~FakeEventLoop() { fakeLoopDepth()--; } };
inline const LogosCaller& currentCaller() {
    static const LogosCaller unknown = [] { LogosCaller c; c.kind = CallerKind::Unknown; c.name.clear(); return c; }();
    return fakeLoopDepth() > 0 ? unknown : fakeCaller();
}
}
