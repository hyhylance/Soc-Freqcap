# Soc-Freqcap account + AI backend

Python 3.11+ standard library only. From this directory: `python -B -m unittest -v`; then `python server.py --db data/accounts.sqlite3`. Listens only on `127.0.0.1:8338` (`--port` changes the port). An unset provider leaves AI disabled, not simulated. The account API and readiness still run. Files: `server.py` (HTTP), `store.py` (SQLite/auth/quota), `ai.py` (provider and validation), `test_backend.py` (loopback/SQLite tests), this README.

## Contract

Preserve the exact prefix `/socfreq/v1` through the HTTPS reverse proxy. No unprefixed account/AI aliases. JSON UTF-8 only; max body 4096 bytes; `Content-Length` required for JSON; no transfer/content encoding. Responses set `Cache-Control: no-store`. Use `Authorization: Bearer <token>` on authenticated routes. Never log/store the raw token outside protected Android storage. Login sessions are independent, expire after 30 days, and logout revokes only the supplied session. Replaying a revoked/expired token returns 401.

| Method/path (after `/socfreq/v1`) | Request | Success |
|---|---|---|
| `POST /auth/register` | `{"username":"alice","password":"a-long-secret"}` | 201 `{token,user:{username},quota}` |
| `POST /auth/login` | Same | 200 `{token,user:{username},quota}` |
| `POST /auth/logout` | Bearer, empty body | 200 `{"ok":true}` |
| `GET /auth/me` | Bearer | 200 `{user:{username},quota}` |
| `POST /ai/tune` | Bearer, tune JSON below | 200 `{recommendation,quota}` (v1 and v2 below) |
| `GET /health` | None | 200 `{"ok":true}` if database readable; does not call/reveal model. Local unprefixed `/health` is also available. |

Username: case-insensitive ASCII, 3–32 chars, starts with `[A-Za-z0-9_]`, remaining `[A-Za-z0-9_.-]`, returned lowercase. Password: 8–128 printable Unicode characters and at most 256 UTF-8 bytes; no normalization. Passwords use PBKDF2-HMAC-SHA-256 (600,000 iterations, random 128-bit salt). 256-bit bearer values are hashed with SHA-256 at rest. Login uses dummy KDF for missing accounts. SQLite enforces per-name (8), per-IP (30) and global (240) login attempt caps in ten-minute windows; registration caps are 5/IP and 40/global. Caps include success and clear on expiry; there is no permanent account lockout.

```json
{"requestId":"a810597b-cbde-4a5b-a026-f95a815b636a","preference":"balanced","telemetry":{"cpuLoadPct":37.5,"current":{"FSM_TICK_S":2,"FSM_ALPHA":500}}}
```

`requestId` matches `[A-Za-z0-9_-]{8,64}`; generate a UUID for each new action and reuse the exact payload and ID for retries. Preference is `balanced`, `battery`, or `smooth`. Telemetry object is required and may be empty. Optional finite numeric fields: `cpuLoadPct` and `gpuLoadPct` 0–100, `temperatureC` −10–125, `batteryPct` 0–100, `frameSubmitHz` 0–480. Omit unknown readings, never fabricate them. Optional `current` contains any subset of the following three integer settings within the same ranges; omit actual values outside these ranges. `changes` contains 1–3 of these entries, differing from provided current values, and `summary` is plain short display text, never commands or execution instructions.

| Integer setting | Range | Meaning |
|---|---:|---|
| `FSM_ALPHA` | 0–1000 | higher biases toward saving |
| `FSM_TICK_S` | 1–10 | decision interval, seconds |
| `FSM_LEARN_RATE` | 10–500 | learning speed |

### Optional context (v2, same route)

Without `context` the request, provider payload and successful response remain v1: `{recommendation:{summary,changes},quota}` with only the three FSM keys above. When present, `context` must be a non-null object containing `device`, `config` and optionally `app`. All objects in the request are closed; unknown keys, duplicate JSON names, wrong types, and explicit `null` values are rejected. Integer fields require JSON integers (not booleans or `1.0`).

```json
{
  "requestId": "70c7a6e2-90da-48e8-90d5-a71df4deac2e",
  "preference": "battery",
  "goal": "主要阅读和聊天，优先减少发热，同时保持滑动响应。",
  "telemetry": {"cpuLoadPct": 27.5, "appCpuPct": 8.2, "gpuLoadPct": 18, "temperatureC": 38},
  "context": {
    "device": {"model":"Example Phone","soc":"SM8850","androidSdk":36,"ramMiB":8192,
      "cpu":[{"cores":2,"minKHz":600000,"maxKHz":3600000,"capKHz":3000000,"oppsKHz":[600000,3000000,3600000]},
             {"cores":6,"minKHz":400000,"maxKHz":2400000}],
      "gpu":{"kind":"kgsl","model":"Example GPU","maxMHz":1000,"capMHz":800,"oppsMHz":[200,800,1000]}},
    "config": {"strategy":"smart","cpuBigPct":85,"cpuLittlePct":80,"gpuPct":90,"fsmBounds":true},
    "app": {"package":"com.example.reader","category":"reading","manualMode":"default",
      "current":{"APP_CPU_BIG_PCT":0,"APP_CPU_OTHER_PCT":0,"APP_GPU_PCT":0}}
  }
}
```

- `device`: at least one of `model`, `soc` or `cpu` must be present. Model/SoC/GPU labels are approximate public names, 1–48 ASCII characters, starting with a letter or digit and otherwise allowing letters, digits, spaces, `. _ + -`, with no trailing space. No serial numbers, fingerprints, installation IDs, URLs or other free text. `androidSdk` is 23–50, `ramMiB` 1–131072; both optional. Optional `cpu` has 1–8 policy objects, each requiring `cores` 1–32, `minKHz`, `maxKHz`, with optional `capKHz` and `oppsKHz`. Frequencies are integers 1–8000000 kHz, with min ≤ max; cap and OPPs must be between them. Optional `gpu` requires `kind` (`kgsl`, `mali`, `mtk`); optional `maxMHz`, `capMHz`, `oppsMHz` contain integers 1–5000 MHz and cap/OPPs cannot exceed supplied max. Both OPP arrays must contain 1–12 strictly ascending entries.
- `config`: `strategy` is `smart` or `cap` for the **active** mode. Optional `cpuBigPct`, `cpuMid2Pct`, `cpuMidPct`, `cpuLittlePct`, `gpuPct` are integers 1–100; optional `fsmBounds`, `bigMin`, `appProfile` are booleans. In `cap`, `telemetry.current` must be absent or `{}`; fixed percentages use the `config` readback instead. In `smart`, the optional `telemetry.current` is the same FSM map as v1.
- `app`: one explicitly selected foreground package, never an inventory. `package` is a case-preserved Android application ID, at most 160 ASCII characters, with at least two dot-separated segments each matching `[A-Za-z][A-Za-z0-9_]*`. `category` is `game`, `video`, `social`, `reading`, `tool` or `other` (`game` always rejected). `manualMode` is `default` or `custom`; no manual override values or exempt modes are accepted. `current` has exactly `APP_CPU_BIG_PCT`, `APP_CPU_OTHER_PCT`, `APP_GPU_PCT`, each an integer 0–100 (`0` means unset). The app scope requires `telemetry.cpuLoadPct` measured as whole-device CPU load during the selected app's verified foreground window; `gpuLoadPct` is also whole-device, not per-app. Optional `telemetry.appCpuPct` (only with `context.app`) is a finite number 0–100: selected app main-process CPU time as a percentage of all device CPU time in the same window, not all app workers. The client must verify foreground and local exemptions (`game`, `full`, `keep`, etc.); the server cannot verify device state.

`goal` (optional, only with v2 `context`) is a user's tuning preference, not an instruction that can select a mode, app, or setting. The server first normalizes CRLF/CR to LF and trims surrounding whitespace, then accepts 1–160 Unicode code points and at most 480 UTF-8 bytes; other controls, invisible format codes and unpaired surrogates are rejected. If present it is forwarded in the JSON **user** message, never the system prompt, account record or application logs. Raw request bodies are not retained. The normalized goal affects the idempotency digest, so a changed prompt requires a fresh request ID. Input outside the goal contract yields `400 INVALID_TUNING_GOAL` before an AI attempt. Contexts too large for the existing prompt bound are compacted by sampling genuine hardware OPPs, or refused as `400 CONTEXT_TOO_LARGE` without reserving net tokens. Preset names and the custom preset library are stored on the phone and not submitted; an explicitly submitted goal can be seen by the model provider. Clients without `goal` keep the previous behavior.

Successful v2 responses (with the same outer `quota`):

- **Smart device**: `recommendation:{summary,changes,scope:"device",strategy:"smart"}`. Only the three v1 FSM keys are eligible, using measured context in the prompt.
- **Fixed-cap device**: `recommendation:{summary,changes,scope:"device",strategy:"cap"}`. CPU values 35–100: `CPU_PCT_BIG` needs at least one actual CPU policy; `CPU_PCT_LITTLE` needs 2 distinct `maxKHz` values, `CPU_PCT_MID` 3, and `CPU_PCT_MID2` 4. `GPU_PCT` 30–100 requires `gpu.maxMHz`. Any setting with a supplied current value must differ from it. At most three changes; no `target` in device responses.
- **Selected app**: `recommendation:{summary,changes,scope:"app",strategy:"smart"|"cap",target:"com.example.reader"}`. `APP_CPU_BIG_PCT` 35–100 needs at least one actual CPU policy, `APP_CPU_OTHER_PCT` 35–100 needs 2 distinct `maxKHz` values, and `APP_GPU_PCT` 30–100 requires `gpu.maxMHz`. One to three optional extra ceilings, never relaxing a nonzero existing extra ceiling. Client application must use the minimum of any app ceiling and the other controls, never rewrite overrides or game/keep/full lists. Preview and recheck mode, target, local exemptions and readback immediately before applying.

The upstream model returns only `summary` and `changes`. The backend binds `scope`, `strategy` and app `target` from the exact validated request, not from model output. Selected package is not sent upstream; only category, manual mode and the ceiling readback are sent for that app, plus the same normalized telemetry/preference and bounded device/config data. The backend keeps a SHA-256 digest of normalized preference, telemetry and full context (including the selected package); a different package, mode, hardware, config or telemetry using the same account and request ID conflicts. Raw samples are not stored; successful cached app recommendations retain their `target` for replay. `APP_TUNING_PROTECTED`, `APP_SAMPLE_REQUIRED`, `TUNING_HARDWARE_REQUIRED` (no eligible hardware key), and malformed context return 400 before any quota reservation or model call.

Quota example: `{"limit":3,"used":1,"remaining":2,"day":"2026-12-09","resetAt":"2026-12-10T00:00:00+08:00"}`. `remaining` counts unconsumed successful slots, including in-flight holds. Each account gets three committed valid suggestions per UTC+08:00 day; the commit day is charged, including requests crossing midnight. Reservation is atomic (120 s lease), no SQLite transaction during the network call. Model failures release the slot; stale leases are excluded automatically and may be replaced. Successful ids are retained for restart-safe replay across days; a replay returns the original recommendation with today's quota and never makes a second model call. Same ID plus altered payload is rejected; unsuccessful IDs are eligible for pruning after the next calendar day. Account+ID is the scope. New provider attempts are also capped at 12/account/minute independently of quota.

In addition to the three per-account suggestions, all Soc-Freqcap accounts share **1,000,000 input + output tokens per UTC+08:00 day**. The store reserves 4,746 before submitting a request (4,096 bounded prompt tokens including fixed chat-template headroom, plus 650 output) under `BEGIN IMMEDIATE`, then settles to validated `usage.total_tokens`. Setting `max_tokens` and disabling reasoning bound generation; the actual Go report is used rather than counting UTF-8 bytes after a successful call. A send with unknown usage, an expired lease or a pre-settlement crash keeps the conservative debit. A malformed suggestion with known usage still charges the site's actual tokens, but not the user's 3 suggestions. Idempotent replay doesn't call the provider or reserve tokens again. The token ledger charges the admission day; successful per-account suggestions charge the completion day. Near the end of the day's allowance, a new attempt can be declined if the remaining amount cannot cover the full reserve. This budget is solely for this SOC endpoint, not for other clients sharing the Go workspace. The number of per-account requests is keyed by account, not by an asserted unique person or device.

Errors have `{"error":{"code":"…","message":"…"}}`, optionally an outer `quota`. Use `error.code` and `Retry-After`, not message text, for UI behavior.

- 400: `INVALID_CREDENTIAL_FORMAT`, `INVALID_JSON`, `INVALID_TUNE_REQUEST`, `UNEXPECTED_BODY`, `INVALID_CONTENT_LENGTH`, `UNSUPPORTED_ENCODING`, `INVALID_CLIENT_IP`; 404 `NOT_FOUND`; 405 `METHOD_NOT_ALLOWED`; 411 `LENGTH_REQUIRED`; 413 `BODY_TOO_LARGE`; 415 `JSON_REQUIRED`; 417 `EXPECTATION_FAILED`; 408 `REQUEST_TIMEOUT`. HTTP-parser rejects can use `HTTP_ERROR`.
- 401 `INVALID_CREDENTIALS` / `UNAUTHORIZED`; 409 `USERNAME_TAKEN` / `REQUEST_ID_CONFLICT` / `REQUEST_IN_PROGRESS` / `RESERVATION_EXPIRED`.
- 429 `AUTH_RATE_LIMITED` / `AI_RATE_LIMITED` / `QUOTA_RESERVED` / `QUOTA_EXHAUSTED` (per account) / `AI_DAILY_BUDGET` (sitewide).
- 500 `INTERNAL_ERROR`; 502 `AI_UPSTREAM_FAILED` (HTTP, transport or timeout) / `AI_INVALID_RESPONSE` (invalid output or usage) / `AI_PROVIDER_BILLING` (no confirmed Go subscription); 503 `AI_UNAVAILABLE` / `AI_BUSY` / `AUTH_BUSY` / `SERVER_BUSY` / `STORAGE_UNAVAILABLE`.

## Self-hosted deployment

Use Python 3.11+ with SQLite in a dedicated service identity. Run `server.py --db /path/to/private/socfreq.sqlite3` outside the repository and web root. Binding is loopback-only on port 8338; keep the port private. Use `--trust-loopback-proxy` only when the local proxy **overwrites** `X-Real-IP` and is the only way clients reach the app. Configure that host separately before building the Android client (`-PsocApiBase=https://soc.example.org/socfreq/v1`).

Set `SOC_AI_CONFIG` to a private UTF-8 JSON file outside the source tree. On POSIX, use mode `0600`; on Windows, restrict the ACL to the dedicated service and administrators. Alternatively, pass `SOC_AI_BASE`, `SOC_AI_MODEL`, and `SOC_AI_KEY` together through the service's private launch environment. Without them, authentication still works and tuning returns `AI_UNAVAILABLE`. Example placeholders, not a credential:

```json
{"base":"https://opencode.ai/inference/go/openai/v1","model":"deepseek-v4.1-flash","key":"REPLACE_OUTSIDE_SOURCE"}
```

The [OpenCode Go model catalog](https://opencode.ai/inference/go/v1/models) publishes the canonical ID `deepseek-v4.1-flash`. Go requests use a backend-generated single-turn session UUID, product user agent, `thinking` disabled, and only accept the specified model and a recognized `billing_source=go`. The Soc token cap does not control provider billing beyond SOC. To prevent upstream pay-as-you-go fallback altogether, leave the workspace's Extra Usage off; rejecting a response locally cannot undo upstream spend. The provider must support nonstreaming `/chat/completions` with JSON object response format, `max_tokens`, and a single stopped choice. TLS uses the system trust defaults and redirects are never followed; the key is sent to the configured endpoint only. A 20 s HTTP deadline and 64 KiB response bound apply. Only the normalized tuning data described above leave the backend: not client credentials, bearer, username, IP, request ID, selected package or installation identity. For prompt size the provider-only CPU rows omit repeated keys and use `[cores,minKHz,maxKHz,capKHz,oppsKHz]` (null = unknown); the public request still uses objects. There is no generic prompt endpoint, fallback model, or handler that writes daemon settings. Android should preview, ask confirmation, and independently validate keys/ranges before applying any setting.

### HTTPS proxy example

Use a dedicated HTTPS vhost and its own certificate. The trailing slash on `location` is significant; do not strip the API path in `proxy_pass`. Do not log request headers, prompt bodies, or bearer tokens.

```nginx
location ^~ /socfreq/v1/ {
    client_max_body_size 4k;
    client_body_timeout 8s;
    proxy_request_buffering on;
    proxy_http_version 1.1;
    proxy_set_header Connection close;
    proxy_set_header X-Real-IP $remote_addr;
    proxy_set_header X-Forwarded-For "";
    proxy_set_header X-Forwarded-Proto https;
    proxy_pass http://127.0.0.1:8338;
    proxy_read_timeout 30s;
    access_log off;
}
location / { return 404; }
```

With a CDN or extra reverse proxy, only trust its authenticated source for client IP attribution. Use SQLite's backup API or take a consistent snapshot with the backend stopped; protect the backup like the original. The tests use isolated SQLite and loopback fake providers and do not require a real Go key.
