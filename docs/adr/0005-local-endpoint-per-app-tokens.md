# ADR 0005: The local endpoint for apps: per-app tokens, asked for and revocable

Status: accepted, 2026-12-15 (core 0.2.12, view 0.4.7). Asked for by an app that runs coding agents
(pi, OpenCode) inside Basecamp: their agent loops speak the OpenAI API, not the Logos module API, so they
need the gateway's local endpoint.

## Context

The local endpoint (ADR 0001) had one token, the user's. It is for tools outside Basecamp that the user
sets up by hand (an editor, a script): the user copies the token from Settings. An app inside Basecamp
can't read it (`serverInfo()` answers the AI Gateway app only), and it shouldn't:

- Every request with the shared token counts as "local endpoint". The user's per-app instructions, the
  per-app limits and the per-app usage would all stop working for that app.
- The user couldn't take access away from one app. A new token breaks every tool that has the old one.
- An app that leaks the token (a log, a crash report, a config file in its data directory) leaks access
  for every tool.
- The user never decided anything: an app would get the endpoint just by asking the core for it.

## Decision

- **`localEndpoint(reason)`**, for any module the runtime names (not the host, not an unknown caller, not
  the gateway's own names). The user is asked once; the answer is remembered.
  - Approved: `{ok:true, url:"http://127.0.0.1:<port>/v1", token, app}`.
  - Otherwise `{ok:false, code, error}`:
    - `needs_approval`: the AI Gateway view shows "<app> wants to use AI through the local endpoint:
      <reason>" with Allow / Deny. Call again later (polling every few seconds is fine).
    - `denied`: the user said no. It stays no until the user removes ("Forget") the entry in Settings.
    - `endpoint_off`: the user turned the endpoint off. The user can turn it on in AI Gateway ->
      Settings -> Local endpoint.
    - `starting`: on, not listening yet. Call again in a moment.
    - `endpoint_error`: it can't listen (`error` says why, e.g. the port is taken).
    - `anonymous`, `not_an_app`: the gateway can't tell who is asking, or the name is reserved.
    - `busy`: 20 apps already wait for the user's answer.
  - The reason is what the user reads, so it is cleaned: valid UTF-8 only, no control characters, no
    bidi overrides or invisible characters, whitespace collapsed, 200 characters at most.
- **A token per app.** `aigw-app-` + 192 random bits (the OS CSPRNG). It is saved in `settings.json`
  (0600, in the 0700 data directory) under the app's name. Only that app gets it, from `localEndpoint()`;
  `settings()` and `endpointApps()` never carry tokens, not even for the view.
- **A request with an app's token counts as that app,** exactly like its own `chat()` calls: usage, the
  4-running-answers cap, the finished-answer limits, the user's instructions for the app, the user's privacy
  floor. The shared token still works and counts as "local endpoint".
- **Allowing an app turns the endpoint on** when it was off. The user just said yes to an app using it,
  and an approval that leads to `endpoint_off` would only send the user back to Settings. The prompt says
  so beforehand ("The endpoint is off: allowing turns it on"). Turning the endpoint off later is respected:
  apps then get `endpoint_off`.
- **Revoke** (`revokeEndpointApp`, view only) forgets the app and its token. **Rotate** (`rotateAppToken`)
  gives the app a new one: an app may rotate its own and gets the new token; the view may rotate any
  app's and isn't given it. Either way, and also for a new shared token:
  - the old token is refused from then on (401);
  - connections that authenticated with it are closed at once, which cancels their running answers;
  - a request whose body was still arriving is checked again when the body is complete.
- **Token checks** compare the bearer against every token, each in constant time and without stopping at
  a match. The Host / Origin checks (no browsers, no DNS rebinding) come first, as before.
- **Requests the endpoint accepts** cover what OpenCode (AI SDK `openai-compatible`) and pi
  (`pi-ai` `openai-completions`) send by default: `stream_options`, `store`, `user`, `prompt_cache_key`,
  `prompt_cache_retention` (dropped; the gateway sets these itself), and `max_completion_tokens`,
  `tool_choice`, `parallel_tool_calls`, `reasoning_effort`, `verbosity` (passed on). Fields that are
  specific to one provider are still refused by name (400, `fields`): for pi, `enable_thinking`,
  `chat_template_kwargs`, `thinking`, `tool_stream`, `priority`, `provider` (only sent when a pi model's
  compat settings ask for them); for the AI SDK, whatever the user puts in `providerOptions`.

## Why not hand out the shared token

The shared token belongs to the user's own tools. Giving it to apps would make every app the same app,
with no attribution, no per-app limits or instructions, and no way to cut one app off without cutting off
all of them. A per-app token costs a map lookup per request and a short list in Settings.

## Limits

- Like every per-app rule here, the app is the module name the runtime reports (ADR 0003, "Accepted,
  documented limits"). A package that ships a module with another app's name gets that app's token.
- Anything running as the user can read `settings.json`, and so the tokens. The endpoint protects the
  user's models from web pages and from other users of the computer, not from the user's own processes.
- An app that has its token can pass it to anything it runs (that is the point: its agent processes).
  The user's control is the app as a whole: revoke it.
