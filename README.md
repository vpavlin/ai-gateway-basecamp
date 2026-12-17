# AI Gateway (Logos Basecamp)

One way in to AI for every Logos app: local models first, then private and decentralised providers.
It is OpenAI-compatible, the user is in control of what is sent, and the privacy of every model is
labelled.

- **`ai_gateway_core`** (core module): connectors, routing, streaming jobs, keys, per-app usage, and
  an optional local OpenAI endpoint.
- **`ai_gateway`** (view): chat, connector onboarding, settings, and the **`ai.ask` / `ai.chat`
  intents** other apps call.

Status: **core 0.2.14, view 0.4.9**, published in vpavlin's Logos Modules catalog for Linux x86_64, Linux arm64 and macOS (Apple Silicon). Remote providers are hidden until the user acknowledges a warning (ADR 0003 covers the security review). Source: https://github.com/vpavlin/ai-gateway-basecamp. Issues: https://github.com/vpavlin/ai-gateway-basecamp/issues
Design: `docs/adr/0001-architecture.md`;
research: `docs/research-providers.md`, `docs/research-private-relay.md`; open questions:
`QUESTIONS.md`.

## Connectors (presets)

| Preset | Where | Privacy tier |
|---|---|---|
| Ollama, llama.cpp server, LM Studio | this computer | On this device |
| Venice | api.venice.ai | per model: No retention (private) / Standard (anonymized) |
| NEAR AI Cloud | cloud-api.near.ai | TEE (open models); Standard (proxied OpenAI/Anthropic/Google) |
| Nillion nilAI | api.nilai.nillion.network | TEE |
| Morpheus | api.mor.org | Standard |
| AkashML | api.akashml.com | Standard |
| Routstr | the Routstr node market, over Tor, paid with Cashu e-cash ([routstr-basecamp](https://github.com/vpavlin/routstr-basecamp), an optional connector module) | Standard |
| Custom | any OpenAI-compatible URL | the user declares it |

**Local first.** "Add a connector" shows the runtimes on this computer. The remote providers (Venice, NEAR
AI, Nillion, Morpheus, AkashML, or a custom URL elsewhere) appear only after the user reads and accepts this,
once: *These run the model on someone else's computer. Each provider makes privacy promises, but none can
guarantee full privacy: your prompts leave this computer, and your IP address, timing, account and payment
can identify you.* Connectors already added stay visible with a "Remote" badge. An app's request says so
when the chosen model is remote.

**Your instructions.** Settings → Your instructions: text for everything, and per app (the built-in chat,
Fileverse, Basecamp Voice…). The core adds it to every request after the app's own system prompt, marked
as the user's, so it wins where they conflict. Apps can't read or change it. When an app asks, the consent
preview shows it as part of what is sent.

**Speed.** Every answer shows its time to first token, tokens per second and total time (`job().stats`).
Apps & usage keeps a per-model average measured on this computer, and the model picker shows it ("≈ 42
tok/s"). Tokens come from the provider's count, or are estimated (≈ 4 characters a token) when it gives none.

**Tested with real accounts:** Venice and Ollama. The others (llama.cpp, LM Studio, NEAR AI, nilAI,
Morpheus, AkashML) follow each provider's documentation and are marked **Experimental: report issues!** in
the app until someone has tried them. Please do, and open an issue with what happened.

Tiers, worst to best: `standard` < `no-retention` < `tee` < `tee-e2ee` < `local`.
- TEE tiers are the provider's claim. Attestation checks come later.
- A caller can require a minimum, and the user sets a floor for every app. The gateway never routes
  below either.

**Trust.** Apps may ask for AI (`models`, `chat`, `job`, sessions of their own); changing connectors and
settings is limited to the AI Gateway app, by module name. The platform doesn't tie a module name to a
package, and every module runs as the same user and can read the gateway's files, keys included. Install
only modules you trust (ADR 0003, "Accepted, documented limits"). Per app: at most 5 open sessions and 4
answers running at once (16 for everyone together).

**Call from a module, not from QML.** The gateway tells apps apart by the calling module's name. A QML
view calling `ai_gateway_core` directly reaches it through the host, which carries no name, so every such
app would be the same app: those callers get no sessions, no usage of their own, and 2 running answers
shared between all of them. Call the core from your app's core or backend module (or use the intents).

**What "On this device" means.** Only a model that runs on this computer: a local runtime's address
must be this computer, and the model must run there. Ollama's cloud models (`…-cloud`, `…:cloud`, or any
model `/api/tags` lists with a `remote_host`) are standard, not local.

**Connector modules found installed** (e.g. `private_ai_core`) are listed but get no prompt until you press
"Use it" on their card once.

**Connector settings.** A connector module may declare settings in its `describe()` answer
(`settings: [{key, label, type: text|lines|number|bool, value, help?, placeholder?, min?, max?}]`).
Its card then has a **Settings** button; Save sends `{key: value}` to the module's `configure(json)`,
which checks and keeps them and answers `{ok, settings}` or `{ok: false, error}`. AI Gateway only shows
and passes them on (Routstr: your own nodes, whether to use the public ones, the most per answer).

## Using it from your app

**From a view (QML): intents.** Declare the intent in your `metadata.json`:

```json
"uses": [ { "intent": "ai.ask" } ]
```

Then call it:

```js
logos.request("ai.ask", { prompt: "Summarize this in three bullet points", content: text, minPrivacy: "no-retention" }, function (res) {
    if (res.ok) show(res.data.text)              // also res.data.model, .connector, .privacy, .usage
    else console.log("no AI:", res.error, res.data && res.data.message)  // unavailable | cancelled | failed | ...; on failed a short reason
})
```

- If AI Gateway isn't installed, Basecamp answers `unavailable` and offers to install it.
- The user sees your app's name and exactly what will be sent, picks the model, and the answer comes
  back to you.
- `ai.chat` takes OpenAI `messages` (plus `minPrivacy`, `model`, `temperature`, `maxTokens`).
- Strings are limited to 64 KB per field (Basecamp's intent rules).

**From a core module: the core API** (no dialog). Declare `ai_gateway_core` as a dependency, then:

- `chat(caller, requestJson)` → `{ok, jobId, model, privacy}`. `requestJson` is an OpenAI chat request
  plus optional `connector` and `minPrivacy`. Only the fields about the answer reach the provider:
  `messages`, `temperature`, `top_p`, `top_k`, `max_tokens`, `max_completion_tokens`, `stop`, `seed`,
  `presence_penalty`, `frequency_penalty`, `logit_bias`, `logprobs`, `top_logprobs`, `response_format`,
  `tools`, `tool_choice`, `parallel_tool_calls`, `reasoning_effort`, and the legacy `functions` /
  `function_call`. `store`, `metadata`, `user` and `stream_options` are the gateway's: whatever you send
  there is dropped. One answer per request: `n` may only be 1. Any other field is refused with
  `{ok: false, code: "bad_request", fields: [...]}`, never dropped silently.
- Read the answer with `job(jobId)`: `{state: running|done|error|cancelled, text, usage, finishReason}`
  (`finishReason` is the provider's: `stop`, `length`, `tool_calls`, ...).
  - Keep `jobId` to yourself: it is what lets you read the answer.
  - `jobUpdate(watchId, {id, state})` events only say that something changed. Every module can see events,
    so they carry no text; react to one by calling `job(jobId)`.

Never wait for an answer inside a single call: inference outlives the 20 s IPC timeout.

**A conversation (chat panel): `ai.session`, then core calls.** Every intent is confirmed by
Basecamp, so a per-message `ai.chat` means a dialog per message. Instead (ADR 0002):

0. Declare it in your view's `metadata.json` (`"uses": [{ "intent": "ai.session" }]`), or Basecamp
   refuses the request with `not_declared`.
1. Ask once with `logos.request("ai.session", { title, purpose, system, document, minPrivacy }, cb)`.
   The user allows it and picks the model; `res.data` is `{sessionId, model, connector, privacy}`.
2. Send each turn from your **core** (or backend) module. The session belongs to your app's name as
   Basecamp gave it to the intent (your view, e.g. `fileverse`). Turns are accepted from that name, from
   `<name>_backend` (a name Basecamp reserves for your app), and from the one module that uses the session
   first: your core, whatever it is called, is bound to it then (only your app gets the session id). Declare `"optional_dependencies": ["ai_gateway_core"]`, then
   call `sessionChat(sessionId, {"message": "…", "document": "<only when it changed>"})` →
   `{ok, jobId}`.
   - The gateway keeps the history and the latest document. Send only what is new.
   - Read the answer with `job(jobId)` (poll it; a `jobUpdate` event for your `watchId` means "look now").
   - `code: "no_session"` means ask again; `code: "busy"` means wait for the answer.
   - **To show the answer as it streams:** poll `jobDelta(jobId, since)` every 0.2-0.5 s. Start with `"0"`, then
     pass back the `length` it returned (UTF-8 bytes). Append each `delta`, and stop when `done` is true.
3. `closeSession(sessionId)` when the panel closes. The user can also end it in Apps & usage.

The document can be up to 1 MB through `sessionChat`, but only 64 KB through the intent.

**Assistants (structured output, tools, per-turn state; ADR 0004).** A `sessionChat` turn may also carry:
- `responseFormat`: `{type:"json_schema", json_schema:{name, schema, strict}}`, sent as OpenAI
  `response_format`. `models()` says per model `jsonSchema`, `tools` and `contextTokens` (`null` = unknown).
- `tools` / `toolChoice`: OpenAI tool calling. The answer's `message.tool_calls` is in `job()`.
- `context`: fresh state for this call only (e.g. installed apps). Never kept in the history.
- `historyChars` (0-400,000) and `resetHistory`: how much conversation is kept. History that doesn't fit the
  model's context window is left out, oldest first.

`chat()` takes `responseFormat` (or OpenAI `response_format`) and `tools` too.

**From outside Basecamp: the local endpoint.** Enable it in Settings. Point any OpenAI client at
`http://127.0.0.1:11500/v1` with the token shown there. It supports `/v1/models` and
`/v1/chat/completions`, streaming included: a request with `stream: true` is always answered as SSE, tool
calls included (`delta.tool_calls`), with the provider's own `finish_reason`. Bodies need a
`Content-Length` (chunked bodies get 411).

**An app that runs its own agent loop (an OpenAI client): ask for the local endpoint (ADR 0005).** Your app
gets a token of its own, so the user decides which apps may use the endpoint, its requests count as your
app (usage, limits, the user's instructions for it), and the user can take it away. That is consent and
attribution, not isolation: Basecamp doesn't sandbox modules, so an app could read another app's token (or
the gateway's settings). Users should only install apps they trust. Call it from your core or backend module:

```
localEndpoint(reason: string) -> JSON string
  {"ok":true, "url":"http://127.0.0.1:11500/v1", "token":"aigw-app-…", "app":"your_module"}
  {"ok":false, "code":"needs_approval" | "denied" | "endpoint_off" | "starting" | "endpoint_error"
                     | "too_many_requests" | "anonymous" | "not_an_app", "error":"…"}
```

1. Call `localEndpoint("Run your coding agents on your own models")`. The reason is shown to the user as
   plain text (200 characters at most). The first reason is kept until the user answers: calling again
   with another reason doesn't change what the user reads.
2. `needs_approval`: AI Gateway shows "<app> wants to use AI through the local endpoint: <reason>" with
   Allow / Deny. Call again every few seconds (or when your user comes back) until it changes.
3. `ok:true`: give `url` and `token` to your OpenAI client (`Authorization: Bearer <token>`). Call
   `localEndpoint` again at each start rather than keeping the token: the user may have revoked or rotated it.
4. A request answered 401 means the token was revoked or replaced: call `localEndpoint` again.

Error codes:
- `denied`: the user said no. It stays no until the user removes the entry in Settings.
- `endpoint_off`: the user turned the endpoint off. Tell them: AI Gateway -> Settings -> Local endpoint.
  (Allowing an app turns the endpoint on if it was off; turning it off later is respected.)
- `starting` (call again in a moment), `endpoint_error` (it can't listen; `error` says why).
- `too_many_requests`: 20 apps are already waiting for the user's answer; call again later. AI Gateway
  tells the user how many requests it couldn't show.
- `anonymous` (call from a core or backend module, not from QML), `not_an_app` (a reserved name: one
  that, lowercased and without `-`, `_`, `.` and spaces, starts with `aigateway`).
- An approval the app hasn't used for 90 days lapses: `needs_approval` again, the old token gets 401. So
  does one for an app that wasn't installed when AI Gateway started (it asks Basecamp's package manager;
  where that doesn't answer, only the 90-day rule applies).

`rotateAppToken("")` gives your app a new token (the old one stops at once). In Settings, under "Apps using
the endpoint", the user sees every app that asked (sorted by name, with its package's display name when
Basecamp knows it), when it last used the endpoint, and can Allow, Deny, Revoke or rotate its token.
Revoking or rotating closes the app's open connections at once. The prompt shows the oldest request first
and doesn't change while it is shown; its Allow button names the app and waits a second after it appears.

The view answers with `decideEndpointApp(app, "allow"|"deny", requestedAt)`, where `requestedAt` is the
request's `requestedAt` from `endpointApps()` as a decimal string; the core answers `code: "changed"` and
decides nothing when the request is no longer that one.

The endpoint holds at most 8 requests per token whose body is still arriving (more get 429), and at most
64 MB of announced bodies in total.

Requests: everything OpenCode and pi send by default works (`stream_options`, `store`, `user`,
`prompt_cache_key`/`_retention` are dropped; `max_completion_tokens`, `tool_choice`,
`parallel_tool_calls`, `reasoning_effort`, `verbosity` are passed on). Provider-specific extras
(`chat_template_kwargs`, `enable_thinking`, `thinking`, …) are refused by name with a 400.

## Build and test

```sh
scripts/test.sh                                   # core vs a fake provider + the view rendered offscreen
(cd ai_gateway_core && nix build .#lgx-portable)  # Basecamp packages (builder 0.3.3, Basecamp 0.3.2)
(cd module && nix build .#lgx-portable)
```

- Verified so far:
  - the core in a real `logosctl` runtime (HTTPS to Venice, a streamed job, and `jobUpdate` events
    as `{arg0, arg1}`);
  - the view in the render harness (an intent round trip and the event path).
  - the Basecamp GUI with Venice, and Fileverse's ai.ask / ai.session integration in Basecamp 0.3.2.
- linux-arm64 and darwin-arm64 are built by GitHub Actions (tags `arm64-*`, `darwin-*`) and merged into one
  `.lgx` per module.

## License

Dual-licensed under either **MIT** ([LICENSE-MIT](LICENSE-MIT)) or **Apache-2.0**
([LICENSE-APACHE](LICENSE-APACHE)) at your option, matching the Logos / Basecamp ecosystem.
