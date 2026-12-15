# ADR 0003: What the 2026-11-24 security review changed

Status: accepted, 2026-11-24 (core 0.1.4, view 0.1.6). Review: proteus/auditor, 20 findings (3 high, 7 medium,
6 low, 4 info) against core 0.1.2 / view 0.1.4, each with a loopback probe.

## The rule behind the fixes

Basecamp 0.3 does not tell a core module **which module is calling it**, and module events are visible to
**every** module. The core can't tell its own view from another app. So:
- nothing a caller can read may be a secret it shouldn't hold;
- no secret may travel in an event;
- whatever any caller can change must not be able to move the user's keys.

## Fixed

| ID | What changed |
|---|---|
| AIGW-1 (high) | A stored API key is bound to the **origin** (scheme, host, port) it was saved for. Moving a connector to another origin forgets the key unless a new key comes with the move (`keyCleared` in the answer; the view tells the user). |
| AIGW-2 (high) | `sessions()` returns a 12-character **handle**, never the session id. A handle can only close a session (the user's End button), never read or continue it. |
| AIGW-3 (high) | `jobUpdate` carries only `{id: watchId, state}`. The answer is read with `job(jobId)`. The job id is 128 random bits and goes only to the caller, which also gets a public `watchId`. The view polls `job()` while a job runs (400 ms) and at once on an event. |
| AIGW-4 | Token counts from a provider are read as integers in [0, 10⁹]; anything else counts as 0. No more `type_error` abort. |
| AIGW-5 | The local endpoint reads `stream` only as a real boolean, and every request is handled inside a try/catch (a 500, not an abort). |
| AIGW-6 (part) | "On this device" (`local`) is only true for a loopback URL. A custom connector elsewhere can't claim it, and a preset local runtime pointed at another host is standard. |
| AIGW-7 | Limits: `/models` body 8 MiB, 5,000 models, ids and names up to 256; chat body on the wire 16 MiB; the assembled answer 8 MiB; an SSE line 1 MiB; a whole answer 15 minutes. SSE is parsed with an offset (no O(n²)). |
| AIGW-8 | Model-name rules are case-insensitive. NEAR keeps the TEE tier only for a **positive list** of open models it runs itself (`teePrefixes`); everything else, including unknown names, is standard. |
| AIGW-9 | The `ai.session` consent shows the **whole** document (scrolling), exactly what is sent. |
| AIGW-10 | Every `Text` in the view is `Text.PlainText`: provider model names, errors, balance headers and app names can't render rich text or fetch images. |
| AIGW-11 | Local endpoint: `Host` must be 127.0.0.1/localhost on its port; any `Origin` is refused; the request must arrive within 30 s; at most 32 connections. |
| AIGW-12 | A stream that ends without `[DONE]` or a `finish_reason`, or with a network error, is an error ("the answer was cut off"), not `done`. |
| AIGW-13 | A chat request is capped at 4 MB and a session turn at 1 MB. History trimming may drop every old turn. |
| AIGW-14 | `load()` validates every connector and setting field: bad entries are dropped, an unknown tier becomes standard, and the port must be 1024-65535. |
| AIGW-15 | The key mask shows only the last 4 characters, and only for keys of 20 or more characters. |
| AIGW-16 | The temp file is created 0600 with `O_EXCL` before any byte is written. The data dir is 0700 on every path, including `AIGW_CORE_DATA`. |
| AIGW-17 | Random ids, capabilities and tokens come from `QRandomGenerator::system()`. |
| AIGW-18 | The view opens preset links only if they are http(s). |
| AIGW-20 | A local-endpoint request with tools is answered whole, even if it asked to stream. |

Each fix has a test in `ai_gateway_core/test/core_test.cpp` ("security (review 2026-11-24)") or in the view
harness.

## Accepted, documented limits

- **Admin calls are limited by module NAME, not by package** (AIGW-6 remainder, then AG-1 in 0.2.5 and
  AG-R2-2 in 0.2.6). Since 0.2.5 the runtime's caller (`logos::currentCaller()`) decides: only modules
  named `ai_gateway_backend` (AI Gateway's own view; `ai_gateway` too until 0.2.7, see AG-R3-6) and the user at the command line may
  change settings and connectors, read the user's instructions, saved chats and the endpoint token. The
  platform doesn't bind a module name to a package, so **a package that ships a module with one of those
  names gets the same rights**.
  - Every module runs as the same OS user, so any installed module can also read the gateway's files
    (`connectors.json` with the keys, `settings.json` with the endpoint token), whatever the API allows.
    Key masking in `connectors()` is a UI courtesy, not an isolation boundary.
  - So: **install only modules you trust**; the gateway can't protect its keys from another installed
    module. The real fix is platform package identity and per-module file isolation; an upstream ask.
  - What a module name can't buy: a connector module no preset vouches for is `standard`, whatever it
    claims (AG-R2-2); a custom connector can claim an enclave tier only on this computer (AG-2); a moved
    preset is `standard` (AG-3, AG-R2-1).
- **The session is consent once, not per turn** (ADR 0002). The session's app can send any message, and
  replace the document, until the session ends.
- **TEE tiers are the provider's claim** until attestation checks exist.

## Round 3 (core 0.2.7 / view 0.4.4)

| Id | Fix |
|----|-----|
| AG-R3-1 | 0.2.6 refused every `ai.session` turn from a real app: the session is opened for the requester's view name (`fileverse`) and turns come from `fileverse_core` / `fileverse_backend`. A session now belongs to that name and its `_core` and `_backend` modules (chosen over "first caller owns it": deterministic, and the id stays a 128-bit capability). |
| AG-R3-2 | Ollama's cloud models (`-cloud` / `:cloud`, or a `remote_host` in `/api/tags`) are standard, never "On this device" / verified, so a `local` floor never reaches them. The view's "leaves this computer" warning follows the model's tier. |
| AG-R3-3 | Host and unknown callers (a QML app calling the core directly; the host carries no name) can't open or use sessions, see no usage, and share 2 running answers. The local endpoint is attributed as "local endpoint" (cap 4). |
| AG-R3-4 | Only listed request fields go upstream; `n`, `store`, `metadata`, `user` are dropped and `stream_options.include_usage` is always the gateway's. |
| AG-R3-5 | Local endpoint: Host/Origin/token are checked as soon as the headers end (headers capped at 16 KiB, 5 s to arrive, only new bytes scanned). When all 32 slots are taken, the oldest connection that hasn't passed the checks is dropped, so idle connections can't lock the user's client out. |
| AG-R3-6 | A module named `ai_gateway` gets no admin rights (the view calls only as `ai_gateway_backend`). |
| AG-R3-7 | A data directory that fails the owner/0700 checks (also `AIGW_CORE_DATA`) is neither read nor written; `about()` tells the view, which warns that nothing is saved. |
| AG-R3-8 | Connector-module clients are members, cleared in the destructor, and an answer arriving after the core is gone is dropped. |
| AG-R3-9 | An auto-detected connector module (`private_ai_core`) gets no prompt until the user presses "Use it" once. |
| AG-R3-10 | A provider's error reaches apps without the connector's key and cut to 300 characters. |
| AG-R3-11 | A job keeps the URL and key it was routed with; if the connector changes before the request goes out, the answer fails instead of going to the new address. |

Also fixed: the start-up model refresh called the admin `refreshModels()`, which a real runtime refuses
outside a call (no caller): connectors' models were read only once the view asked. The test SDK now gives
code run from the event loop an Unknown caller, as the real one does, which is how this showed up.

## Round 4 (core 0.2.8)

| Finding | Decision |
|---|---|
| AG-R4-M1 | The allowlist dropped fields real clients need: `max_completion_tokens` (the only length cap reasoning models take), `reasoning_effort`, `parallel_tool_calls`, `logit_bias`, `logprobs`, `top_logprobs`, `top_k`, the legacy `functions` / `function_call`. They pass now. Any field not on the list is **refused by name** (`code: bad_request`, `fields`), never dropped silently: an app must learn that a limit it set isn't applied. `store`, `metadata`, `user`, `stream_options` stay the gateway's and are dropped quietly; `n` must be 1 (more would cost several answers for one job). The `stream_options` retry runs only when the 400/422 is about `stream_options`; any other refusal is the answer. |
| AG-R4-M2 | The local endpoint answers `stream: true` as SSE in every case, a tool-call answer included (one chunk with `delta.tool_calls`, each with its `index`, then the real `finish_reason`, then `[DONE]`). The provider's `finish_reason` (`length`, `tool_calls`, ...) is kept on the job and passed on, also in `job()`; it was always `stop`. |
| AG-R4-L1 | `<owner>_core` is not a name Basecamp reserves, so it no longer owns anything. A session is used by its owner and `<owner>_backend` (reserved); a session the view opened for an intent is also bound to the first named module that uses it (the requester's core: only the requester gets the id). Others don't see it in `sessions()` either. A session an app opened itself is never bound by another module. |
| AG-R4-L2 | An Ollama connector's models are standard until `/api/tags` for the same address has answered as Ollama (a `models` list); then local models are local again. Fail closed, not open. |
| AG-R4-L3 | Session history is trimmed in whole exchanges (from a user turn), and what is sent starts at a user turn, so a tool result is never sent without the call it answers. |
| AG-R4-L4 | Callers the runtime can't name are `<host>` / `<unknown>` (names no module can have) and share ONE cap of 2 running answers. Modules called `basecamp` or `unknown` are ordinary apps. |
| AG-R4-L5 | Local endpoint, connection flood: before choosing whom to push out, what waiting connections sent is read (a client whose headers arrived passes the checks and stops waiting); the oldest connection that has sent nothing goes first, and one that has started sending is pushed out only after 0.5 s. Tested: 30/30 requests of the token holder answered under a 4-thread connection flood. |
| nit | A chunked request body gets 411 "send a Content-Length" instead of "the body isn't JSON". |
| also | A busy refusal on the local endpoint is HTTP 429 (was 400). |

## Round 3 audit leftovers and the 0.2.8 diff review (core 0.2.9 / view 0.4.5)

Auditor's round-3 report (`audit-f05ec32`) was written against 0.2.6; S1 (session ownership) and S2
(an untrusted data directory still used) were already fixed by AG-R3-1/AG-R4-L1 and AG-R3-7.

| Finding | Decision |
|---|---|
| S3 | `m_server` / `m_serverError` change only under the lock; a server is taken out under the lock and deleted after it is released (its teardown aborts sockets), on the module thread only. `serverInfo()` always sees a consistent state. |
| S4 | Finished answers are kept for an hour at most and within bounds, oldest first: 200 in all, 50 per app, 64 MB. Sessions the view opens for an app's intent count against that app's cap of 5 (only the view's own are exempt). |
| S5 (view) | The connector editor starts from the saved connector's address and tier, not the preset's: saving after changing only the key moves nothing, lowers no declared tier and keeps the key. |
| S6 | `setSettings()` checks every field into a copy; nothing changes unless all of them are valid. |
| S7 | A connector module's answer is bounded before it is parsed (job 9 MB, models 4 MB, the rest 256 KB); its name (100), note (2000), setup steps (8, each field bounded), stats/enclave (4 KB or dropped), and per model the name (200), unit (32) and price (a number or ≤ 32 characters) are bounded; `tools` / `jsonSchema` must be booleans; unknown model fields are dropped. |
| S8 | An API key with a line break or another control character is refused (it goes into an HTTP header); spaces around a pasted key are trimmed; such a key in `connectors.json` is not loaded. README status updated. |
| diff-1 | Local endpoint flood (regression in 0.2.8): a flood sending one byte per connection made every slot look "young and sending", and the user's newcomer was refused. Now the waiting connections' data is read first, the newcomer always gets a slot, and the oldest connection still waiting goes. Tested with both floods (silent, one byte): 30/30. |
| diff-2 | History trim (regression in 0.2.8): cutting only before a user turn wiped an agent loop's history (one user turn, then tool rounds) and sent a lone tool result. Now a cut may fall before any message that isn't a tool result, the newest exchange always stays, and a call is never separated from its results; the same rule decides what is kept and what is sent. |
| also | `prompt_cache_key` (sent by some clients by default) is dropped quietly instead of refused. |

Accepted limit (S8): an intent's `requesterName` is what the requesting app declares. Another app can make
its intents show under that name in Apps & usage (attribution only): it gets no other app's session id,
and direct calls are counted under the module name the runtime reports.

### 0.2.10 diff review (core 0.2.11)

| Finding | Decision |
|---|---|
| #1 | History: what is **kept** is cut minimally (a history that fits is kept whole, whatever it starts with); what is **sent** prefers to start at a user turn, but only when that drops no tool exchange, so an agent loop keeps its tool context. |
| #2 | Finished answers: an answer's message that repeats its text is counted once; an app's newest answer, under a minute old, is never taken by the per-app cap (the global limits still bound memory). |
| #3 | Flood test now holds 300 connections (more than the 256 slots) before the client asks. It exposed that a socket answered before passing the checks (401, 403) still held its slot until Qt deleted it, after the burst of accepts, so the waiting client could be pushed out: such a socket now gives its slot back at once, and a connection is pushed out only if the slots are still full after the waiting ones were read. 30/30 under every flood shape, also under ASan + UBSan. |
