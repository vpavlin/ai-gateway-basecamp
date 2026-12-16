# ADR 0006: Connector modules stay optional dependencies

Status: accepted (spike, 2026-12-16). Checked against the source of Basecamp 0.4.2 (`12e3506`),
liblogos `af19e51` and capability_module `0edae0e`, the versions that Basecamp release ships.

## Question

Someone who installs AI Gateway to use Venice shouldn't get Routstr, Cashu Wallet and Tor with it.
Can connectors be installed only when someone wants them? Would it be better to reverse the
dependency, so each connector depends on the gateway and registers itself with it?

## What Basecamp 0.4.2 does

1. **Optional dependencies are offered during installation, ticked by default.** On a first
   install the dialog lists the optional packages with their own dependencies, and new ones start
   selected (`PackageCoordinator.cpp`: `selectNew = !installed`, `OptionalDependencyPreview`).
   Leaving Routstr ticked brings in Cashu Wallet and Tor. Unticking it installs the gateway alone.
2. **Loading a module also starts the optional dependencies that are installed.** The rest are
   skipped without an error (`CoreModuleManager::loadPreflighted` → `LoadPolicy::RequiredAndOptional`).
   So an optional dependency already means "start it when it is installed".
3. **Nothing else starts a core module.** A core module only starts as a dependency of something
   that is loading. There is no autostart; see logos-basecamp#275. Gateway 0.2.0 dropped the
   dependency and Routstr then never ran (fixed again in 0.2.1).
4. **A call to a module that isn't running doesn't start it.** capability_module refuses it:
   "unknown target … no token registered".
5. **Installing a connector while the gateway runs doesn't start the connector.** After a change,
   Basecamp only restarts the modules that the change stopped. A new connector stopped nothing,
   so it waits for a Basecamp restart or a manual Load in the Package Manager.
6. **Modules can't install packages.** Basecamp blocks every module from calling package_manager.
7. **The declaration is the permission when the access policy is on** (`--access-policy enforce`;
   upstream plans deny-by-default). A module may call another module only if it declares it, as
   a required or an optional dependency (`module_manager.cpp`, `derivedAllowedCallersFor`).

## Decision

Keep connectors as **optional dependencies of ai_gateway_core**. Don't reverse the dependency.

- If the dependency were reversed, the connector could call the gateway, but under an enforced
  policy the gateway could not call the connector (point 7), and nothing would start the
  connector (point 3).
- The optional dependency is the mechanism Basecamp has for this case. It starts the connector
  when it's installed, and it grants the permission. What falls short is the experience around
  it, which is Basecamp's to fix.

## Follow-ups

- **Upstream (Basecamp):**
  - Let a manifest mark an optional package as offered but not pre-selected, or leave optional
    packages unticked by default.
  - Start a newly installed package straight away when a running module lists it as an optional
    dependency (point 5).
  - Support #275 (autostart).
  - Longer term: a "provides capability X" declaration, so a consumer can accept any installed
    provider without naming it.
- **Gateway:**
  - The Routstr card already explains how to install it and that a restart or a Load is needed.
  - Each new connector still needs a gateway release. Its name has to be declared, and the
    builder wants a contract for it. All connectors speak ai-connector/1, so one shared contract
    file (`dependency_overrides`) would let us declare connector names ahead of time at little
    cost.

## Later: connectors picked through intents

Václav's direction (2026-12-16): connectors will do more than set a URL (privacy protocols,
payments, their own setup), so in the end they should be picked by the person, not wired at
build time. Basecamp 0.4.2 already has most of the parts:
- `intents_module` lets backends and core modules ask and provide;
- the chooser lists catalog providers that aren't installed, with an Install affordance;
- Basecamp starts the provider the person picks.

Still missing: a lasting, revocable grant created by the choice (#598), starting the provider
whenever the requester loads, a way to see and revoke it (#612), resuming the request after an
install, and catalog `provides` for core-module providers. Proposed upstream in
~/drafts/basecamp-extensions-proposal.md. Until that lands, connectors stay optional dependencies
as decided above.
