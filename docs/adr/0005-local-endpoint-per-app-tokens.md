# ADR 0005: The local endpoint for apps: per-app tokens, asked for and revocable

Status: accepted, 2026-12-15 (core 0.2.12, view 0.4.7); amended 2026-12-15 (core 0.2.13, view 0.4.8:
the 0.2.12 review). Asked for by an app that runs coding agents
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
  a name that reads as the gateway's own: lowercased and without `-`, `_`, `.` and spaces, it may not
  start with `aigateway`). The user is asked once; the answer is remembered.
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
    - `too_many_requests`: 20 apps already wait for the user's answer. The view is told how many apps
      were refused this run and shows "N requests couldn't be shown".
  - The first reason is kept while the request waits; asking again doesn't replace it.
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
- **What the user answers is what the user saw.** `endpointApps()` lists the apps sorted by name (an
  entry never moves when another changes state) and names `next`, the OLDEST request still asking: the
  banner shows it, copied, until it is answered or stops asking, so a newer request can't take its place
  under the cursor. Allow names the app ("Allow <app>") and is disabled for about a second after the
  banner's content (or the Settings list's set of apps) changes. `decideEndpointApp(app, decision,
  requestedAt)` carries the `requestedAt` of the request shown; when the entry's differs (revoked and asked
  again), the core decides nothing and answers `code: "changed"`. In the Settings list the answer buttons
  sit on the left and New token / Revoke on the right, and each entry keeps its height across states. Allow
  there shows the same notice as the banner when the endpoint is off (allowing turns it on, so tools that
  hold the shared token work again too).
- **Bounds.** At most 20 requests ask at once, and at most 100 answered entries are remembered, counted
  apart: answered entries never stop a new app from asking. When the answered entries pass 100, the oldest
  denied one is dropped (that app may ask again). An allow that would make more than 100 allowed apps is
  refused (`too_many_apps`): revoke one first.
- **Stale approvals.** An approval unused for 90 days (since its last request, or since it was allowed)
  lapses: its token stops working, its connections close, and the app is asked again. `lastUsedAt` is
  saved at most hourly. This is the only way an approval of an uninstalled app ends. 0.2.12-0.2.13 also asked
  Basecamp's `package_manager` for the installed packages at a start (to re-ask an allowed app that was
  gone, and for display names). Basecamp lets only its own modules call `package_manager` /
  `package_downloader`, whatever the access-policy mode (`registerRestriction` in logos-basecamp
  `app/main.cpp`), so the call was always refused and only logged "access policy denies". 0.2.14
  removed it. A package installed later under the same name inherits an approval younger than 90 days;
  the user sees it under Settings > Apps using the endpoint and can revoke it.
- **Bodies on their way.** A connection that passed the checks but whose body hasn't arrived holds a place:
  at most 8 per token's app (or the shared token), and at most 64 MB of announced bodies (`Content-Length`)
  across all of them. More get 429. A place is given back when the body is in or the connection goes.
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

- **Per-app tokens give consent and attribution, not isolation.** Basecamp doesn't sandbox modules: any
  installed app runs as the user and can read the gateway's `settings.json` (and so every token, the shared
  one included) or `connectors.json`. The user decides which apps may use the endpoint and sees what each
  used; an app that wants to misuse another's token can. Only install apps you trust. The view says so.
- Like every per-app rule here, the app is the module name the runtime reports (ADR 0003, "Accepted,
  documented limits"). A package that ships a module with another app's name gets that app's token.
- Anything running as the user can read `settings.json`, and so the tokens. The endpoint protects the
  user's models from web pages and from other users of the computer, not from the user's own processes.
- An app that has its token can pass it to anything it runs (that is the point: its agent processes).
  The user's control is the app as a whole: revoke it.
